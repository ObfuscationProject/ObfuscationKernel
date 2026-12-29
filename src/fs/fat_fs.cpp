#include "ok/fs/fat_fs.hpp"

#include "inotify.hpp"
#include "media_detail.hpp"
#include "ok/block/submission.hpp"
#include "ok/core/lowest_bit.hpp"
#include "path_metrics.hpp"

namespace ok::fs
{
namespace
{
Status write_runs(
    driver::BlockQueue& queue,
    std::span<const u64> sectors,
    const std::byte* data,
    usize sector_size,
    u32 blocks_per_sector
)
{
    const auto limit = queue.limits().bytes / sector_size;
    block::Batch batch;
    while (!sectors.empty())
    {
        batch.reset();
        for (usize i = 0; i < block::Batch::capacity && !sectors.empty(); ++i)
        {
            usize run = 1;
            while (run < sectors.size() && run < limit && sectors[run] == sectors[0] + run)
            {
                ++run;
            }
            if (auto status = batch.add(
                    {driver::BlockTransfer::Kind::write, sectors[0] * blocks_per_sector, {}, {data, run * sector_size}}
                );
                !status)
            {
                return status;
            }
            data += run * sector_size;
            sectors = sectors.subspan(run);
        }
        if (auto status = batch.drain(queue); !status)
        {
            return status;
        }
    }
    return {};
}

u16 r16(const std::byte* p)
{
    return std::to_integer<u16>(p[0]) | (std::to_integer<u16>(p[1]) << 8);
}

u32 r32(const std::byte* p)
{
    return r16(p) | (static_cast<u32>(r16(p + 2)) << 16);
}

u64 r64(const std::byte* p)
{
    return r32(p) | (static_cast<u64>(r32(p + 4)) << 32);
}

void w16(std::byte* p, u16 x)
{
    p[0] = std::byte(x);
    p[1] = std::byte(x >> 8);
}

void w32(std::byte* p, u32 x)
{
    w16(p, static_cast<u16>(x));
    w16(p + 2, static_cast<u16>(x >> 16));
}

void w64(std::byte* p, u64 x)
{
    w32(p, static_cast<u32>(x));
    w32(p + 4, static_cast<u32>(x >> 32));
}

Status corrupt()
{
    return Status::io_error("invalid or unsupported FAT directory/allocation structure");
}

char upper(char c)
{
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

u16 oem(u8 ch)
{
    constexpr char16_t high[] = u"ÇüéâäàåçêëèïîìÄÅÉæÆôöòûùÿÖÜ¢£¥₧ƒ"
                                u"áíóúñÑªº¿⌐¬½¼¡«»░▒▓│┤╡╢╖╕╣║╗╝╜╛┐"
                                u"└┴┬├─┼╞╟╚╔╩╦╠═╬╧╨╤╥╙╘╒╓╫╪┘┌█▄▌▐▀"
                                u"αßΓπΣσµτΦΘΩδ∞φε∩≡±≥≤⌠⌡÷≈°∙·√ⁿ²■ ";
    static_assert(sizeof(high) == 129 * sizeof(char16_t));
    return ch < 128 ? ch : high[ch - 128];
}

bool name_valid(std::string_view n)
{
    if (n.empty() || n.size() >= max_path_segment || n == "." || n == ".." || n.back() == '.' || n.back() == ' ')
    {
        return false;
    }
    for (unsigned char c : n)
    {
        if (c < 32 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>'
            || c == '|')
        {
            return false;
        }
    }
    media::Units units;
    return media::decode(n, units);
}

Result<FixedString<34>> short_name(const std::byte* entry)
{
    media::Units units;
    for (usize part = 0; part < 2; ++part)
    {
        const usize first = part ? 8 : 0, end = part ? 11 : 8;
        if (part && entry[first] != std::byte{' '})
        {
            units.data[units.size++] = '.';
        }
        bool padded = false;
        for (usize at = first; at < end; ++at)
        {
            auto ch = std::to_integer<u8>(entry[at]);
            if (!at && ch == 5)
            {
                ch = 0xe5;
            }
            if (ch == ' ')
            {
                padded = true;
                continue;
            }
            if (ch < 32 || padded)
            {
                return corrupt();
            }
            if ((std::to_integer<u8>(entry[12]) & (part ? 16 : 8)) && ch >= 'A' && ch <= 'Z')
            {
                ch += 32;
            }
            units.data[units.size++] = oem(ch);
        }
    }
    Result<FixedString<34>> result{std::in_place};
    if (auto st = media::encode(units, result.value()); !st)
    {
        return st;
    }
    return result;
}

u8 short_sum(const std::byte* p)
{
    u8 x = 0;
    for (usize i = 0; i < 11; ++i)
    {
        x = static_cast<u8>(((x & 1) ? 128 : 0) + (x >> 1) + std::to_integer<u8>(p[i]));
    }
    return x;
}

u16 set_sum(std::span<const std::byte> bytes)
{
    u16 sum = 0;
    for (usize i = 0; i < bytes.size(); ++i)
    {
        if (i != 2 && i != 3)
        {
            sum = static_cast<u16>(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + std::to_integer<u8>(bytes[i]));
        }
    }
    return sum;
}

constexpr TimestampChange current{TimestampChange::Kind::now};
constexpr std::array<usize, 13> lfn_offsets{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
} // namespace

// The volume's fs_provider gate (spec 4.13): one operation at a time; a
// re-entry on the owning CPU is busy, another CPU waits serving interrupts.
FatFileSystem::Guard::Guard(FatFileSystem& owner)
    : fs(owner)
    , status(owner.gate_.enter())
{
    if (status)
    {
        fs.set_cache_busy(true);
    }
    if (!status)
    {
        status = Status::busy("FAT operation already active");
    }
}

// Reclaim tests the mark and evicts under one lock. A plain store could
// overlap an eviction that had already seen the volume idle.
void FatFileSystem::set_cache_busy(bool busy)
{
    if (options_.memory)
    {
        options_.memory->frames().set_cache_busy(cache_busy_, busy);
    }
}

FatFileSystem::Guard::~Guard()
{
    if (status)
    {
        fs.set_cache_busy(false);
        fs.gate_.leave();
    }
}

bool FatFileSystem::same(std::string_view left, std::string_view right) const
{
    media::Units a, b;
    if (!media::decode(left, a) || !media::decode(right, b) || a.size != b.size)
    {
        return false;
    }
    for (usize i = 0; i < a.size; ++i)
    {
        if (upcase_table_[a.data[i]] != upcase_table_[b.data[i]])
        {
            return false;
        }
    }
    return true;
}

u16 FatFileSystem::name_hash(std::string_view name) const
{
    media::Units units;
    if (!media::decode(name, units))
    {
        return 0;
    }
    u16 sum = 0;
    for (usize i = 0; i < units.size; ++i)
    {
        const u16 ch = upcase_table_[units.data[i]];
        for (u32 shift : {0u, 8u})
        {
            sum = static_cast<u16>(((sum & 1) << 15) + (sum >> 1) + ((ch >> shift) & 255));
        }
    }
    return sum;
}

Status FatFileSystem::decode_times(FatNode& node)
{
    const bool ex = info_.variant == FatVariant::exfat;
    auto& attrs = node.attributes_;
    attrs = {};
    const auto* e = node.primary_.data();
    for (unsigned i = 0; i < 3; ++i)
    {
        const u32 raw = ex ? r32(e + 8 + 4 * i) : i == 2 ? static_cast<u32>(r16(e + 18)) << 16 : r32(e + (i ? 22 : 14));
        if (!raw)
        {
            continue;
        }
        const u8 zone = ex ? std::to_integer<u8>(e[22 + i]) : 0;
        const int quarters = zone & 128 ? int(zone & 127) - (zone & 64 ? 128 : 0) : options_.utc_quarters;
        const u32 hundredths = ex && i < 2 ? std::to_integer<u8>(e[20 + i])
                               : !ex && !i ? std::to_integer<u8>(e[13])
                                           : 0;
        EpochTimestamp time;
        if (!media::epoch(
                {1980 + (raw >> 25),
                 (raw >> 21) & 15,
                 (raw >> 16) & 31,
                 (raw >> 11) & 31,
                 (raw >> 5) & 63,
                 (raw & 31) * 2},
                quarters,
                hundredths,
                time
            ))
        {
            continue; // An unusable date is unknown. The file is still good.
        }
        if (!i)
        {
            node.created_ = time;
        }
        if (i == 1)
        {
            attrs.modification = time;
            attrs.mark(Attribute::modification_time);
        }
        if (i == 2)
        {
            attrs.access = time;
            attrs.mark(Attribute::access_time);
        }
    }
    return {};
}

Status FatFileSystem::stamp(FatNode& node, TimestampChange access, TimestampChange modification, bool create)
{
    const bool ex = info_.variant == FatVariant::exfat;
    auto primary = node.primary_;
    auto* e = primary.data();
    EpochTimestamp now;
    const bool clock = (access.kind == TimestampChange::Kind::now || modification.kind == TimestampChange::Kind::now)
                       && options_.clock && options_.clock(now);
    for (unsigned i = create ? 0 : 1; i < 3; ++i)
    {
        auto change = i == 2 ? access : modification;
        if (change.kind == TimestampChange::Kind::omit)
        {
            continue;
        }
        if (change.kind == TimestampChange::Kind::now)
        {
            if (!clock && !create)
            {
                continue;
            }
            // A clock outside the format's years must not refuse the write itself.
            const i64 first = 315532800 - options_.utc_quarters * 900, last = first + 4039286399LL;
            change.seconds = !clock || now.seconds < first ? first : now.seconds > last ? last : now.seconds;
            change.nanoseconds = clock && change.seconds == now.seconds ? now.nanoseconds : 0;
        }
        if (change.nanoseconds >= 1000000000 || change.seconds < 0 || change.seconds > 4400000000LL)
        {
            return Status::invalid_argument("invalid FAT timestamp");
        }
        const i64 local = change.seconds + options_.utc_quarters * 900 - 315532800;
        if (local < 0)
        {
            return Status::overflow("date before 1980");
        }
        u32 day = static_cast<u32>(local / 86400), t = static_cast<u32>(local % 86400);
        u32 year = 1980, month = 1;
        while (day >= 337 + media::days(year, 2))
        {
            day -= 337 + media::days(year, 2);
            ++year;
        }
        if (year > 2107)
        {
            return Status::overflow("date after 2107");
        }
        while (day >= media::days(year, month))
        {
            day -= media::days(year, month);
            ++month;
        }
        const u32 value = ((year - 1980) << 25) | (month << 21) | ((day + 1) << 16) | ((t / 3600) << 11)
                          | ((t / 60 % 60) << 5) | (t % 60 / 2);
        const auto fraction = std::byte((t % 2) * 100 + change.nanoseconds / 10000000);
        if (ex)
        {
            w32(e + 8 + i * 4, value);
            if (i < 2)
            {
                e[20 + i] = fraction;
            }
            e[22 + i] = std::byte(128 | (options_.utc_quarters & 127));
        }
        else if (i == 2)
        {
            w16(e + 18, static_cast<u16>(value >> 16));
        }
        else
        {
            w32(e + (i ? 22 : 14), value);
            if (!i)
            {
                e[13] = fraction;
            }
        }
    }
    node.primary_ = primary;
    return decode_times(node);
}

Status FatFileSystem::read_label(const Entry& e, u32 slot)
{
    if (label_slot_ != 0xffffffff)
    {
        return corrupt();
    }
    label_slot_ = slot;
    media::Units units;
    if (info_.variant == FatVariant::exfat)
    {
        units.size = std::to_integer<u8>(e[1]);
        if (units.size > 11)
        {
            return corrupt();
        }
        for (usize i = 0; i < units.size; ++i)
        {
            units.data[i] = r16(e.data() + 2 + 2 * i);
        }
    }
    else
    {
        if (r16(e.data() + 20) || r16(e.data() + 26) || r32(e.data() + 28))
        {
            return corrupt();
        }
        units.size = 11;
        for (usize i = 0; i < 11; ++i)
        {
            units.data[i] = oem(std::to_integer<u8>(e[i]));
        }
        while (units.size && units.data[units.size - 1] == ' ')
        {
            --units.size;
        }
    }
    return media::encode(units, info_.volume_label);
}

Status FatFileSystem::set_label(std::string_view label)
{
    Guard guard(*this);
    if (!guard.status)
    {
        return guard.status;
    }
    media::Units units;
    if (!media::decode(label, units) || units.size > 11 || (!label.empty() && !name_valid(label)))
    {
        return Status::invalid_argument();
    }
    const bool ex = info_.variant == FatVariant::exfat;
    Entry e{};
    if (ex)
    {
        e[0] = std::byte{0x83};
        e[1] = std::byte(units.size);
        for (usize i = 0; i < units.size; ++i)
        {
            w16(e.data() + 2 + 2 * i, units.data[i]);
        }
    }
    else
    {
        for (usize i = 0; i < 11; ++i)
        {
            u16 ch = i < units.size ? units.data[i] : ' ';
            if (ch == '+' || ch == ',' || ch == ';' || ch == '=' || ch == '[' || ch == ']')
            {
                return Status::invalid_argument();
            }
            u32 b = 0;
            while (b < 256 && oem(static_cast<u8>(b)) != ch)
            {
                ++b;
            }
            if (b == 256 || (!i && (b == 0xe5 || b == ' ')))
            {
                return Status::invalid_argument();
            }
            e[i] = std::byte(b);
        }
        e[11] = std::byte{8};
    }
    if (auto st = start_write(); !st)
    {
        return st;
    }
    const auto before = write_sequence_;
    const auto update = [&]() -> Status
    {
        if (label_slot_ == 0xffffffff)
        {
            auto slot = free_slots(nodes_[0], 1);
            if (!slot)
            {
                return slot.status();
            }
            label_slot_ = slot.value();
        }
        if (!ex && label.empty())
        {
            e[0] = std::byte{0xe5};
        }
        if (auto st = put_entry(nodes_[0], label_slot_, e); !st)
        {
            return st;
        }
        if (!ex)
        {
            if (label.empty())
            {
                label_slot_ = 0xffffffff;
            }
            for (const u32 s : {u32{0}, static_cast<u32>(backup_boot_)})
            {
                if (s == 0xffff)
                {
                    continue;
                }
                Sector boot{};
                if (auto st = read_sector(s, boot); !st)
                {
                    return st;
                }
                if (r16(boot.data() + 510) != 0xaa55 || r16(boot.data() + 11) != sector_size_)
                {
                    return corrupt();
                }
                if (label.empty())
                {
                    __builtin_memcpy(boot.data() + 71, "NO NAME    ", 11);
                }
                else
                {
                    bulk::copy(boot.data() + 71, e.data(), 11);
                }
                if (auto st = write_sector(s, boot); !st)
                {
                    return st;
                }
            }
        }
        return info_.volume_label.assign(label);
    };
    auto st = update();
    if (!st && write_sequence_ != before)
    {
        failed_ = true;
    }
    return st;
}

Status FatFileSystem::read_sector(u64 s, Sector& out) const
{
    if (!device_ || s >= info_.total_sectors)
    {
        return corrupt();
    }
    return device_->read_blocks(s * blocks_per_sector_, std::span{out}.first(sector_size_));
}

Status FatFileSystem::write_sector(u64 s, std::span<const std::byte> in)
{
    cached_node_ = nullptr;
    if (!writable_ || failed_)
    {
        return Status::denied("FAT writes disabled");
    }
    if (!device_ || s >= info_.total_sectors || in.size() < sector_size_)
    {
        return corrupt();
    }
    ++write_sequence_;
    auto result = device_->write_blocks(s * blocks_per_sector_, in.first(sector_size_));
    if (!result)
    {
        failed_ = true;
    }
    return result;
}

Result<u64> FatFileSystem::cluster_sector(u32 c) const
{
    if (c < 2 || c - 2 >= info_.cluster_count)
    {
        return corrupt();
    }
    return static_cast<u64>(info_.cluster_heap_offset) + static_cast<u64>(c - 2) * info_.sectors_per_cluster;
}

Result<u32> FatFileSystem::fat(u32 c) const
{
    if (c >= info_.cluster_count + 2)
    {
        return corrupt();
    }
    Sector s{};
    const u64 at = static_cast<u64>(c) * 4;
    auto status = read_sector(info_.fat_offset + at / sector_size_, s);
    if (!status)
    {
        return status;
    }
    u32 value = r32(s.data() + at % sector_size_);
    if (info_.variant == FatVariant::fat32)
    {
        value &= 0x0fffffff;
    }
    for (u32 copy = 1; copy < info_.fat_count; ++copy)
    {
        Sector other{};
        status =
            read_sector(info_.fat_offset + static_cast<u64>(copy) * info_.sectors_per_fat + at / sector_size_, other);
        if (!status)
        {
            return status;
        }
        if ((r32(other.data() + at % sector_size_) & 0x0fffffff) != value)
        {
            return corrupt();
        }
    }
    return value;
}

Status FatFileSystem::set_fat(u32 c, u32 value)
{
    if (c >= info_.cluster_count + 2)
    {
        return corrupt();
    }
    const u64 at = static_cast<u64>(c) * 4;
    for (u32 copy = 0; copy < info_.fat_count; ++copy)
    {
        Sector s{};
        const u64 sector = info_.fat_offset + static_cast<u64>(copy) * info_.sectors_per_fat + at / sector_size_;
        if (auto status = read_sector(sector, s); !status)
        {
            return status;
        }
        if (info_.variant == FatVariant::fat32)
        {
            value = (r32(s.data() + at % sector_size_) & 0xf0000000) | (value & 0x0fffffff);
        }
        w32(s.data() + at % sector_size_, value);
        if (auto status = write_sector(sector, s); !status)
        {
            return status;
        }
    }
    return {};
}

Status FatFileSystem::record(FatChain& chain, u32 first, u32 count)
{
    if (!count || first < 2 || first - 2 >= info_.cluster_count || count > info_.cluster_count - (first - 2))
    {
        return corrupt();
    }
    u32 free = 0;
    for (u32 i = 1; i <= run_count_; ++i)
    {
        const auto& r = runs_[i];
        if (!r.count)
        {
            free = i;
        }
        else if (first < r.first + r.count && r.first < first + count)
        {
            return corrupt();
        }
    }
    if (chain.tail && runs_[chain.tail].first + runs_[chain.tail].count == first)
    {
        runs_[chain.tail].count += count;
    }
    else
    {
        if (!free)
        {
            if (run_count_ == max_runs)
            {
                return Status::overflow("FAT extent pool exhausted");
            }
            free = ++run_count_;
        }
        runs_[free] = {first, count, 0};
        if (chain.tail)
        {
            runs_[chain.tail].next = free;
        }
        else
        {
            chain.head = free;
        }
        chain.tail = free;
    }
    chain.count += count;
    return {};
}

Status FatFileSystem::load(FatChain& chain, u32 first, bool contiguous, u64 size)
{
    if (size > cluster_bytes() * info_.cluster_count)
    {
        return corrupt();
    }
    const u32 needed = static_cast<u32>((size + cluster_bytes() - 1) / cluster_bytes());
    if (!first)
    {
        return needed || contiguous ? corrupt() : Status{};
    }
    if (contiguous)
    {
        return record(chain, first, needed);
    }

    // Record maximal runs. A repeated run overlaps a previous claim.
    u32 start = first;
    Sector s{}, mirror{};
    u64 cached = ~u64{};
    for (u32 c = first;;)
    {
        if (c < 2 || c - 2 >= info_.cluster_count || !walk_budget_)
        {
            return corrupt();
        }
        --walk_budget_;
        const u64 at = static_cast<u64>(c) * 4;
        const u64 sector = info_.fat_offset + at / sector_size_;
        if (cached != sector)
        {
            if (auto st = read_sector(sector, s); !st)
            {
                return st;
            }
            if (info_.fat_count == 2)
            {
                if (auto st = read_sector(sector + info_.sectors_per_fat, mirror); !st)
                {
                    return st;
                }
            }
            cached = sector;
        }
        const u32 mask = info_.variant == FatVariant::fat32 ? 0x0fffffff : 0xffffffff;
        const u32 next = r32(s.data() + at % sector_size_) & mask;
        if (info_.fat_count == 2 && next != (r32(mirror.data() + at % sector_size_) & mask))
        {
            return corrupt();
        }
        if (next != c + 1)
        {
            if (auto st = record(chain, start, c - start + 1); !st)
            {
                return st;
            }
            if (next == mask || (mask == 0x0fffffff && next >= 0x0ffffff8))
            {
                break;
            }
            start = next;
        }
        c = next;
    }
    if (chain.count < needed
        || (needed && info_.variant == FatVariant::exfat && !interrupted_ && chain.count != needed))
    {
        return corrupt();
    }
    return {};
}

Result<u32> FatFileSystem::cluster(const FatChain& chain, u64 index) const
{
    if (index >= chain.count)
    {
        return Status::not_found("cluster outside chain");
    }
    for (auto id = chain.head; id; id = runs_[id].next)
    {
        const auto& r = runs_[id];
        if (index < r.count)
        {
            return r.first + static_cast<u32>(index);
        }
        index -= r.count;
    }
    return corrupt();
}

Result<u64> FatFileSystem::sector_of(const FatChain& chain, u64 offset) const
{
    auto c = cluster(chain, offset / cluster_bytes());
    if (!c)
    {
        return c.status();
    }
    auto base = cluster_sector(c.value());
    if (!base)
    {
        return base.status();
    }
    return base.value() + (offset % cluster_bytes()) / sector_size_;
}

Status FatFileSystem::check_bitmap(const FatChain& chain) const
{
    if (info_.variant != FatVariant::exfat)
    {
        return {};
    }
    Sector data{};
    u64 cached = ~u64{};
    for (auto id = chain.head; id; id = runs_[id].next)
    {
        const auto& run = runs_[id];
        u32 bit = run.first - 2;
        for (u32 left = run.count; left;)
        {
            const u32 at = bit / 8;
            if (at >= bitmap_bytes_)
            {
                return corrupt();
            }
            if (cached != at / sector_size_)
            {
                auto sector = sector_of(map_, at);
                if (!sector)
                {
                    return corrupt();
                }
                if (auto st = read_sector(sector.value(), data); !st)
                {
                    return st;
                }
                cached = at / sector_size_;
            }
            const u32 n = left < 8 - bit % 8 ? left : 8 - bit % 8;
            const u32 mask = ((1u << n) - 1) << (bit % 8);
            if ((std::to_integer<u32>(data[at % sector_size_]) & mask) != mask)
            {
                return corrupt();
            }
            bit += n;
            left -= n;
        }
    }
    return {};
}

Result<u32> FatFileSystem::find_free()
{
    if (!free_count_)
    {
        return Status::no_space();
    }
    Sector data{};
    u64 cached = ~u64{};
    const bool ex = info_.variant == FatVariant::exfat;
    for (u32 i = 0; i < info_.cluster_count; ++i)
    {
        const u32 c = next_free_;
        if (++next_free_ == info_.cluster_count + 2)
        {
            next_free_ = 2;
        }
        const u64 at = ex ? (c - 2) / 8 : static_cast<u64>(c) * 4;
        if (cached != at / sector_size_)
        {
            auto sector = ex ? sector_of(map_, at) : Result<u64>{info_.fat_offset + at / sector_size_};
            if (!sector)
            {
                return sector.status();
            }
            if (auto st = read_sector(sector.value(), data); !st)
            {
                return st;
            }
            cached = at / sector_size_;
        }
        if (ex)
        {
            if (!(std::to_integer<u8>(data[at % sector_size_]) & (1u << ((c - 2) % 8))))
            {
                return c;
            }
        }
        else if (!(r32(data.data() + at % sector_size_) & 0x0fffffff))
        {
            auto checked = fat(c);
            if (!checked || checked.value())
            {
                return corrupt();
            }
            return c;
        }
    }
    return Status::no_space("FAT volume full");
}

Status FatFileSystem::set_allocated(u32 c, bool used)
{
    if (info_.variant == FatVariant::fat32)
    {
        return {};
    }
    if (c < 2 || c - 2 >= info_.cluster_count)
    {
        return corrupt();
    }
    const auto at = (c - 2) / 8;
    auto sector = sector_of(map_, at);
    if (!sector || at >= bitmap_bytes_)
    {
        return corrupt();
    }
    Sector s{};
    if (auto st = read_sector(sector.value(), s); !st)
    {
        return st;
    }
    auto& byte = s[at % sector_size_];
    const auto mask = std::byte(1u << ((c - 2) % 8));
    byte = used ? byte | mask : byte & ~mask;
    return write_sector(sector.value(), s);
}

Result<u32> FatFileSystem::allocate_cluster(FatChain& chain, bool clear)
{
    auto found = find_free();
    if (!found)
    {
        return found.status();
    }
    const u32 c = found.value();
    if (auto st = record(chain, c, 1); !st)
    {
        return st;
    }
    if (clear)
    {
        auto base = cluster_sector(c);
        if (!base)
        {
            return base.status();
        }
        Sector zero{};
        for (u32 j = 0; j < info_.sectors_per_cluster; ++j)
        {
            if (auto st = write_sector(base.value() + j, zero); !st)
            {
                return st;
            }
        }
    }
    if (auto st = set_fat(c, 0xffffffff); !st)
    {
        failed_ = true;
        return st;
    }
    if (auto st = set_allocated(c, true); !st)
    {
        return st;
    }
    if (free_count_ != 0xffffffff && free_count_)
    {
        --free_count_;
    }
    return c;
}

Status FatFileSystem::barrier()
{
    if (info_.variant != FatVariant::exfat)
    {
        return {};
    }
    auto st = device_->flush();
    if (!st)
    {
        failed_ = true;
    }
    return st;
}

Status FatFileSystem::shrink(FatNode& node, u32 keep)
{
    auto& chain = node.chain_;
    if (keep >= chain.count)
    {
        return {};
    }
    // Validate the whole chain before the first destructive write.
    if (!node.contiguous_)
    {
        for (u32 id = chain.head; id; id = runs_[id].next)
        {
            const auto& r = runs_[id];
            for (u32 c = r.first; c < r.first + r.count; ++c)
            {
                auto v = fat(c);
                if (!v)
                {
                    return v.status();
                }
                const auto next = c + 1 < r.first + r.count ? c + 1 : runs_[r.next].first;
                if (next ? v.value() != next
                         : v.value() < (info_.variant == FatVariant::fat32 ? 0x0ffffff8 : 0xffffffff))
                {
                    return corrupt();
                }
            }
        }
    }
    if (auto st = barrier(); !st)
    {
        return st;
    }
    if (keep && !node.contiguous_)
    {
        auto last = cluster(chain, keep - 1);
        if (!last)
        {
            return last.status();
        }
        if (auto st = set_fat(last.value(), 0xffffffff); !st)
        {
            return st;
        }
        if (auto st = barrier(); !st)
        {
            return st;
        }
    }
    u32 left = keep;
    for (auto id = chain.head; id;)
    {
        auto& r = runs_[id];
        const auto next = r.next;
        const auto kept = left < r.count ? left : r.count;
        for (u32 c = r.first + kept; c < r.first + r.count; ++c)
        {
            if (auto st = set_fat(c, 0); !st)
            {
                return st;
            }
            if (auto st = set_allocated(c, false); !st)
            {
                return st;
            }
            if (free_count_ != 0xffffffff)
            {
                ++free_count_;
            }
            if (c < next_free_)
            {
                next_free_ = c;
            }
        }
        left -= kept;
        if (kept)
        {
            r.count = kept;
            if (!left)
            {
                r.next = 0;
                chain.tail = id;
            }
        }
        else
        {
            r = {};
        }
        id = next;
    }
    if (!node.contiguous_)
    {
        walk_budget_ += chain.count - keep;
    }
    chain.count = keep;
    if (!keep)
    {
        chain = {};
        node.first_ = 0;
        node.contiguous_ = false;
    }
    return barrier();
}

Status FatFileSystem::entry(const FatNode& directory, u32 slot, Entry& out) const
{
    const u64 at = static_cast<u64>(slot) * 32;
    auto sector = sector_of(directory.chain_, at);
    if (!sector)
    {
        return sector.status();
    }
    Sector s{};
    if (auto st = read_sector(sector.value(), s); !st)
    {
        return st;
    }
    bulk::copy(out.data(), s.data() + at % sector_size_, 32);
    return {};
}

Status FatFileSystem::put_entry(const FatNode& directory, u32 slot, const Entry& in)
{
    const u64 at = static_cast<u64>(slot) * 32;
    auto sector = sector_of(directory.chain_, at);
    if (!sector)
    {
        return sector.status();
    }
    Sector s{};
    if (auto st = read_sector(sector.value(), s); !st)
    {
        return st;
    }
    bulk::copy(s.data() + at % sector_size_, in.data(), 32);
    return write_sector(sector.value(), s);
}

Result<u32> FatFileSystem::lookup(const FatNode& directory, std::string_view name, const Node* expected) const
{
    if (!directory.live_ || !directory.directory_)
    {
        return Status::not_directory();
    }
    if (name.size() >= max_path_segment)
    {
        return Status::name_too_long("FAT name exceeds 255 bytes");
    }
    const u32 parent = static_cast<u32>(&directory - nodes_.data());
    if (name == ".")
    {
        return parent;
    }
    if (name == "..")
    {
        return directory.parent_;
    }
    const auto matches = [&](u32 i)
    {
        return nodes_[i].live_ && nodes_[i].parent_ == parent
               && (same(name, nodes_[i].name_.view())
                   || (!nodes_[i].alias_.empty() && same(name, nodes_[i].alias_.view())));
    };
    if (expected)
    {
        const auto index = (reinterpret_cast<uptr>(expected) - reinterpret_cast<uptr>(nodes_.data())) / sizeof(FatNode);
        if (index && index < used_ && &nodes_[index] == expected && matches(index))
        {
            return static_cast<u32>(index);
        }
    }
    OK_PATH_COUNT(fat_searches);
    for (u32 i = 1; i < used_; ++i)
    {
        if (matches(i))
        {
            return i;
        }
    }
    return Status::not_found();
}

Result<u32> FatFileSystem::add(
    FatNode& directory,
    std::string_view name,
    u32 slot,
    u32 slots,
    u32 first,
    u64 size,
    u64 valid,
    bool is_directory,
    bool contiguous,
    bool readonly
)
{
    if (!name_valid(name) || valid > size || used_ == max_nodes || lookup(directory, name))
    {
        return corrupt();
    }
    const bool ex = info_.variant == FatVariant::exfat;
    if ((is_directory && !first)
        || (ex && ((!size && first) || (is_directory && (valid != size || size % cluster_bytes())))))
    {
        return corrupt();
    }
    auto& node = nodes_[used_];
    if (auto st = load(node.chain_, first, contiguous, size); !st)
    {
        return st;
    }
    if (auto st = check_bitmap(node.chain_); !st)
    {
        return st;
    }
    node.fs_ = this;
    node.parent_ = static_cast<u32>(&directory - nodes_.data());
    node.slot_ = slot;
    node.slots_ = slots;
    node.first_ = first;
    node.size_ = size;
    node.valid_ = valid;
    node.directory_ = is_directory;
    node.contiguous_ = contiguous;
    node.readonly_ = readonly;
    node.live_ = true;
    if (auto st = node.name_.assign(name); !st)
    {
        return st;
    }
    return static_cast<u32>(used_++);
}

Status FatFileSystem::scan_fat(FatNode& dir)
{
    media::Units units;
    u32 count = 0, expected = 0;
    u8 checksum = 0;
    for (u32 slot = 0; slot < 65536; ++slot)
    {
        Entry e{};
        auto st = entry(dir, slot, e);
        if (&dir != &nodes_[0] && slot < 2 && (e[0] != std::byte{'.'} || (slot && e[1] != std::byte{'.'})))
        {
            return corrupt();
        }
        if (st.code() == StatusCode::not_found || (st && e[0] == std::byte{}))
        {
            return count ? corrupt() : Status{};
        }
        if (!st)
        {
            return st;
        }
        const u8 first = std::to_integer<u8>(e[0]), attr = std::to_integer<u8>(e[11]);
        if (first == 0xe5)
        {
            // Tools without long names delete only the short entry.
            count = expected = 0;
            continue;
        }
        if (attr == 0x0f)
        {
            const u32 order = first & 31;
            if (first & 0x40)
            {
                if (count || !order || order > 20)
                {
                    return corrupt();
                }
                count = expected = order;
                checksum = std::to_integer<u8>(e[13]);
            }
            if ((first & 0xa0) || !expected || order != expected || std::to_integer<u8>(e[13]) != checksum
                || e[12] != std::byte{} || r16(e.data() + 26))
            {
                return corrupt();
            }
            for (usize i = 0; i < 13; ++i)
            {
                units.data[(order - 1) * 13 + i] = r16(e.data() + lfn_offsets[i]);
            }
            --expected;
            continue;
        }
        if (attr & 0xc0)
        {
            return corrupt();
        }
        if (attr & 8)
        {
            if (count || (attr & 16) || &dir != &nodes_[0])
            {
                return corrupt();
            }
            if (auto s = read_label(e, slot); !s)
            {
                return s;
            }
            continue;
        }
        auto alias = short_name(e.data());
        if (!alias)
        {
            return alias.status();
        }
        const auto short_view = alias.value().view();
        const u32 first_cluster = (static_cast<u32>(r16(e.data() + 20)) << 16) | r16(e.data() + 26);
        const u32 size = r32(e.data() + 28);
        if ((attr & 16) && size)
        {
            return corrupt();
        }
        if (short_view == "." || short_view == "..")
        {
            const bool self = short_view == ".";
            const u32 target = self ? dir.first_ : dir.parent_ ? nodes_[dir.parent_].first_ : 0;
            if (count || &dir == &nodes_[0] || !(attr & 16) || slot != (self ? 0u : 1u) || first_cluster != target)
            {
                return corrupt();
            }
            continue;
        }
        if ((&dir != &nodes_[0] && slot < 2) || !name_valid(short_view) || lookup(dir, short_view))
        {
            return corrupt();
        }
        FixedString<name_capacity> name;
        if (count)
        {
            if (expected || checksum != short_sum(e.data()))
            {
                return corrupt();
            }
            units.size = 0;
            while (units.size < count * 13 && units.data[units.size])
            {
                ++units.size;
            }
            if (units.size > 255 || units.size <= (count - 1) * 13)
            {
                return corrupt();
            }
            for (usize i = units.size + 1; i < count * 13; ++i)
            {
                if (units.data[i] != 0xffff)
                {
                    return corrupt();
                }
            }
            if (auto s = media::encode(units, name); !s)
            {
                return s;
            }
        }
        auto added =
            add(dir,
                count ? name.view() : short_view,
                slot - count,
                count + 1,
                first_cluster,
                size,
                size,
                attr & 16,
                false,
                attr & 1);
        if (!added)
        {
            return added.status();
        }
        auto& node = nodes_[added.value()];
        node.alias_ = alias.value();
        node.primary_ = e;
        if (auto s = decode_times(node); !s)
        {
            return s;
        }
        count = expected = 0;
    }
    return Status::overflow("FAT directory entry limit");
}

Status FatFileSystem::scan_exfat(FatNode& dir)
{
    for (u32 slot = 0; slot < 65536; ++slot)
    {
        Entry primary{};
        auto st = entry(dir, slot, primary);
        if (st.code() == StatusCode::not_found)
        {
            return {};
        }
        if (!st)
        {
            return st;
        }
        const u8 type = std::to_integer<u8>(primary[0]);
        if (!type)
        {
            return {};
        }
        if (!(type & 0x80))
        {
            continue;
        }
        if (interrupted_ && (type == 0xc0 || type == 0xc1))
        {
            continue;
        }
        if (type != 0x85)
        {
            if (type == 0x83 && &dir == &nodes_[0])
            {
                if (auto s = read_label(primary, slot); !s)
                {
                    return s;
                }
            }
            if ((type == 0x81 || type == 0x82 || type == 0x83) && &dir == &nodes_[0])
            {
                continue;
            }
            return Status::unsupported("unknown active exFAT directory entry");
        }
        const u8 secondaries = std::to_integer<u8>(primary[1]);
        if (secondaries < 2 || secondaries > 18)
        {
            return corrupt();
        }
        std::array<std::byte, 608> set{};
        for (usize i = 0; i < 32; ++i)
        {
            set[i] = primary[i];
        }
        for (u32 i = 1; i <= secondaries; ++i)
        {
            Entry e{};
            if (auto s = entry(dir, slot + i, e); !s)
            {
                return s;
            }
            for (usize j = 0; j < 32; ++j)
            {
                set[i * 32 + j] = e[j];
            }
        }
        if (r16(set.data() + 2) != set_sum(std::span<const std::byte>{set}.first((secondaries + 1) * 32))
            || set[32] != std::byte{0xc0})
        {
            return corrupt();
        }
        const auto* stream = set.data() + 32;
        const u8 flags = std::to_integer<u8>(stream[1]), len = std::to_integer<u8>(stream[3]);
        if ((flags & ~3u) || !(flags & 1) || !len || secondaries != 1 + (len + 14) / 15)
        {
            return Status::unsupported("exFAT stream or name exceeds supported profile");
        }
        media::Units units;
        units.size = len;
        for (u32 i = 0; i < len; ++i)
        {
            const u32 offset = 64 + (i / 15) * 32;
            if (set[offset] != std::byte{0xc1})
            {
                return corrupt();
            }
            const auto ch = r16(set.data() + offset + 2 + (i % 15) * 2);
            units.data[i] = ch;
        }
        FixedString<name_capacity> name;
        if (auto s = media::encode(units, name); !s)
        {
            return s;
        }
        const auto n = name.view();
        if (r16(stream + 4) != name_hash(n))
        {
            return corrupt();
        }
        const u16 attr = r16(set.data() + 4);
        if (attr & ~0x37u)
        {
            return corrupt();
        }
        auto added =
            add(dir,
                n,
                slot,
                secondaries + 1,
                r32(stream + 20),
                r64(stream + 24),
                r64(stream + 8),
                attr & 16,
                flags & 2,
                attr & 1);
        if (!added)
        {
            return added.status();
        }
        auto& node = nodes_[added.value()];
        node.primary_ = primary;
        if (auto s = decode_times(node); !s)
        {
            return s;
        }
        slot += secondaries;
    }
    return Status::overflow("exFAT directory entry limit");
}

Status FatFileSystem::scan(FatNode& dir)
{
    return info_.variant == FatVariant::fat32 ? scan_fat(dir) : scan_exfat(dir);
}

Status FatFileSystem::initialize_exfat()
{
    for (u32 slot = 0; slot < 65536; ++slot)
    {
        Entry e{};
        auto st = entry(nodes_[0], slot, e);
        if (st.code() == StatusCode::not_found)
        {
            break;
        }
        if (!st)
        {
            return st;
        }
        if (e[0] == std::byte{})
        {
            break;
        }
        if (e[0] == std::byte{0x81})
        {
            if (bitmap_ || e[1] != std::byte{} || !r32(e.data() + 20))
            {
                return corrupt();
            }
            bitmap_ = r32(e.data() + 20);
            const u64 bytes = r64(e.data() + 24);
            if (bytes != (info_.cluster_count + 7u) / 8u)
            {
                return corrupt();
            }
            bitmap_bytes_ = static_cast<u32>(bytes);
        }
        if (e[0] == std::byte{0x82})
        {
            if (upcase_ || !r32(e.data() + 20))
            {
                return corrupt();
            }
            upcase_ = r32(e.data() + 20);
            const u64 bytes = r64(e.data() + 24);
            if (!bytes || bytes > 131072 || bytes % 2)
            {
                return corrupt();
            }
            upcase_bytes_ = static_cast<u32>(bytes);
            upcase_checksum_ = r32(e.data() + 4);
        }
    }
    if (!bitmap_ || !upcase_)
    {
        return corrupt();
    }
    if (auto st = load(map_, bitmap_, false, bitmap_bytes_); !st)
    {
        return st;
    }
    if (auto st = load(table_, upcase_, false, upcase_bytes_); !st)
    {
        return st;
    }
    if (auto st = check_bitmap(map_); !st)
    {
        return st;
    }
    if (auto st = check_bitmap(table_); !st)
    {
        return st;
    }
    u32 checksum = 0, index = 0;
    bool skip = false;
    for (u32 at = 0; at < upcase_bytes_; at += sector_size_)
    {
        auto sector = sector_of(table_, at);
        if (!sector)
        {
            return corrupt();
        }
        Sector bytes{};
        if (auto st = read_sector(sector.value(), bytes); !st)
        {
            return st;
        }
        const usize n = upcase_bytes_ - at < sector_size_ ? upcase_bytes_ - at : sector_size_;
        for (usize i = 0; i < n; ++i)
        {
            checksum = ((checksum & 1) << 31) + (checksum >> 1) + std::to_integer<u8>(bytes[i]);
        }
        for (usize i = 0; i < n; i += 2)
        {
            const u16 value = r16(bytes.data() + i);
            if (index >= 65536)
            {
                return corrupt();
            }
            if (skip)
            {
                if (!value || value > 65536 - index)
                {
                    return corrupt();
                }
                for (u32 j = 0; j < value; ++j, ++index)
                {
                    upcase_table_[index] = static_cast<u16>(index);
                }
                skip = false;
            }
            else if (value == 0xffff && index != 65535)
            {
                skip = true;
            }
            else
            {
                upcase_table_[index++] = value;
            }
        }
    }
    if (skip || index != 65536 || checksum != upcase_checksum_)
    {
        return corrupt();
    }
    for (u32 i = 0; i < 128; ++i)
    {
        if (upcase_table_[i] != static_cast<u16>(upper(static_cast<char>(i))))
        {
            return corrupt();
        }
    }
    return {};
}

Status FatFileSystem::mount(driver::BlockDevice& device, bool writable, MediaOptions options)
{
    Guard guard(*this);
    if (!guard.status)
    {
        return guard.status;
    }
    if (mounted_ || device_)
    {
        return Status::busy("FAT provider cannot be rebound");
    }
    auto st = volume_.mount(device);
    if (!st)
    {
        return st;
    }
    auto info = volume_.info();
    if (!info)
    {
        return info.status();
    }
    info_ = info.value();
    if ((options.mask & ~0777u) || options.utc_quarters < -64 || options.utc_quarters > 63)
    {
        return Status::invalid_argument();
    }
    options_ = options;
    sector_size_ = info_.bytes_per_sector;
    const auto geometry = device.geometry();
    if (!geometry.block_size || sector_size_ % geometry.block_size)
    {
        return corrupt();
    }
    blocks_per_sector_ = sector_size_ / geometry.block_size;
    if (info_.total_sectors > geometry.block_count / blocks_per_sector_)
    {
        return corrupt();
    }
    if (info_.variant == FatVariant::fat32 && info_.cluster_count < 65525)
    {
        return Status::unsupported("not FAT32");
    }
    if (writable && !device.geometry().writable)
    {
        return Status::denied("read-only FAT device");
    }
    device_ = &device;
    writable_ = writable;
    Sector boot{};
    if (auto s = read_sector(0, boot); !s)
    {
        return s;
    }
    if (info_.variant == FatVariant::fat32)
    {
        if (r16(boot.data() + 40) & 0x80)
        {
            return Status::unsupported("nonmirrored FAT32 table selection");
        }
        fsinfo_ = r16(boot.data() + 48);
        backup_boot_ = r16(boot.data() + 50);
        if (!fsinfo_)
        {
            fsinfo_ = 0xffff;
        }
        if (!backup_boot_)
        {
            backup_boot_ = 0xffff;
        }
        if (fsinfo_ != 0xffff && backup_boot_ == fsinfo_)
        {
            return corrupt();
        }
        if ((fsinfo_ != 0xffff && fsinfo_ >= info_.reserved_sector_count)
            || (backup_boot_ != 0xffff && backup_boot_ >= info_.reserved_sector_count))
        {
            return corrupt();
        }
        auto flags = fat(1);
        if (!flags)
        {
            return flags.status();
        }
        if (!(flags.value() & 0x08000000) || !(flags.value() & 0x04000000))
        {
            return Status::denied("FAT32 requires clean media");
        }
        if (auto status = count_free(); !status)
        {
            return status;
        }
        for (u32 c = 0; c < 65536; ++c)
        {
            const bool lower = (c >= 97 && c <= 122) || (c >= 224 && c <= 246) || (c >= 248 && c <= 254)
                               || (c >= 0x3b1 && c <= 0x3cb && c != 0x3c2) || (c >= 0x430 && c <= 0x44f);
            upcase_table_[c] = static_cast<u16>(lower ? c - 32 : c);
        }
    }
    else
    {
        if (info_.fat_count != 1 || r16(boot.data() + 104) != 0x100 || (r16(boot.data() + 106) & ~2u))
        {
            return Status::unsupported("exFAT version, dirty state or FAT selection unsupported");
        }
        auto reserved = fat(0), end = fat(1);
        if (!reserved || !end || reserved.value() != 0xfffffff8 || end.value() != 0xffffffff)
        {
            return corrupt();
        }
        interrupted_ = (r16(boot.data() + 106) & 2) != 0;
        flag_sectors_[0] = boot;
        if (interrupted_)
        {
            writable_ = false;
        }
        for (usize i = 11; i < 64; ++i)
        {
            if (boot[i] != std::byte{})
            {
                return corrupt();
            }
        }
        // The dirty and percent-in-use bytes are excluded by the exFAT checksum.
        for (u64 first : {u64{0}, u64{12}})
        {
            u32 checksum = 0;
            for (u64 sector = 0; sector < 11; ++sector)
            {
                Sector bytes{};
                if (auto status = read_sector(first + sector, bytes); !status)
                {
                    return status;
                }
                if (sector >= 1 && sector <= 8 && r32(bytes.data() + sector_size_ - 4) != 0xaa550000)
                {
                    return corrupt();
                }
                if (!sector)
                {
                    for (usize at = 64; at < 113; ++at)
                    {
                        if (at != 106 && at != 107 && at != 112 && bytes[at] != boot[at])
                        {
                            return corrupt();
                        }
                    }
                }
                for (usize at = 0; at < sector_size_; ++at)
                {
                    if (!sector && (at == 106 || at == 107 || at == 112))
                    {
                        continue;
                    }
                    checksum = ((checksum & 1) ? 0x80000000u : 0) + (checksum >> 1) + std::to_integer<u8>(bytes[at]);
                }
            }
            Sector sums{};
            if (auto status = read_sector(first + 11, sums); !status)
            {
                return status;
            }
            for (usize at = 0; at < sector_size_; at += 4)
            {
                if (r32(sums.data() + at) != checksum)
                {
                    return corrupt();
                }
            }
        }
    }
    auto& root = nodes_[0];
    root.fs_ = this;
    root.first_ = info_.root_cluster;
    root.directory_ = root.live_ = true;
    static_cast<void>(root.name_.assign("/"));
    if (auto s = load(root.chain_, root.first_); !s)
    {
        return s;
    }
    if (info_.variant == FatVariant::exfat)
    {
        if (auto s = initialize_exfat(); !s)
        {
            return s;
        }
    }
    if (auto s = check_bitmap(root.chain_); !s)
    {
        return s;
    }
    for (usize i = 0; i < used_; ++i)
    {
        if (nodes_[i].directory_)
        {
            if (auto s = scan(nodes_[i]); !s)
            {
                return s;
            }
        }
    }
    if (!options_.memory)
    {
        options_.memory = storage_page_memory();
    }
    if (options_.memory)
    {
        // The mount's guard was taken before this memory was known.
        set_cache_busy(true);
        for (auto& cache : caches_)
        {
            if (auto s = cache.bind(*options_.memory, pages_, &cache_busy_); !s)
            {
                return s;
            }
        }
    }
    mounted_ = true;
    return {};
}

Status FatFileSystem::set_dirty(bool value)
{
    if (info_.variant == FatVariant::fat32)
    {
        // Allocation can change this sector only while the volume is dirty.
        if (!value)
        {
            for (u32 i = 0; i < info_.fat_count; ++i)
            {
                const u64 sector = info_.fat_offset + static_cast<u64>(i) * info_.sectors_per_fat;
                if (auto st = read_sector(sector, flag_sectors_[i]); !st)
                {
                    return st;
                }
            }
            if (info_.fat_count == 2
                && ((r32(flag_sectors_[0].data() + 4) ^ r32(flag_sectors_[1].data() + 4)) & 0x0fffffff))
            {
                return corrupt();
            }
        }
        for (u32 i = 0; i < info_.fat_count; ++i)
        {
            auto& flags = flag_sectors_[i];
            auto* entry = flags.data() + 4;
            w32(entry, value ? r32(entry) & ~0x08000000u : r32(entry) | 0x08000000u);
            const u64 sector = info_.fat_offset + static_cast<u64>(i) * info_.sectors_per_fat;
            if (auto st = write_sector(sector, flags); !st)
            {
                return st;
            }
        }
        return {};
    }
    auto& boot = flag_sectors_[0];
    w16(boot.data() + 106, value ? 2 : 0);
    boot[112] = std::byte{0xff};
    return write_sector(0, boot);
}

Status FatFileSystem::start_write()
{
    cached_node_ = nullptr;
    if (!mounted_ || !writable_ || failed_)
    {
        return Status::denied("FAT mutation unavailable");
    }
    if (dirty_)
    {
        return {};
    }
    const auto before = write_sequence_;
    if (auto st = set_dirty(true); !st)
    {
        return st;
    }
    dirty_ = true;
    auto st = device_->flush();
    if (!st)
    {
        failed_ = true;
        return st;
    }
    // The mark alone is no partial mutation.
    write_sequence_ = before;
    return st;
}

Status FatFileSystem::count_free()
{
    const bool ex = info_.variant == FatVariant::exfat;
    u32 free = 0, next = 2;
    const u32 end = info_.cluster_count + 2;
    Sector s{}, other{};
    const u32 per = ex ? sector_size_ * 8 : sector_size_ / 4;
    for (u32 first = ex ? 2 : 0; first < end;)
    {
        if (ex)
        {
            auto sector = sector_of(map_, (first - 2) / 8);
            if (!sector)
            {
                return corrupt();
            }
            if (auto st = read_sector(sector.value(), s); !st)
            {
                return st;
            }
        }
        else
        {
            const u64 sector = info_.fat_offset + first / per;
            if (auto st = read_sector(sector, s); !st)
            {
                return st;
            }
            if (info_.fat_count == 2)
            {
                if (auto st = read_sector(sector + info_.sectors_per_fat, other); !st)
                {
                    return st;
                }
            }
            if (!first)
            {
                flag_sectors_[0] = s;
                flag_sectors_[1] = other;
            }
        }
        const auto n = end - first < per ? end - first : per;
        for (u32 i = 0; i < n; ++i)
        {
            const u32 value = ex ? std::to_integer<u8>(s[i / 8]) & (1u << (i % 8)) : r32(s.data() + 4 * i) & 0x0fffffff;
            if (!ex && info_.fat_count == 2 && value != (r32(other.data() + 4 * i) & 0x0fffffff))
            {
                return corrupt();
            }
            if (first + i >= 2 && !value)
            {
                if (!free)
                {
                    next = first + i;
                }
                ++free;
            }
        }
        first += n;
    }
    free_count_ = free;
    next_free_ = next;
    return {};
}

Status FatFileSystem::persist_fat_hints()
{
    if (info_.variant != FatVariant::fat32 || fsinfo_ == 0xffff)
    {
        return {};
    }
    for (u32 s : {static_cast<u32>(fsinfo_), static_cast<u32>(backup_boot_) + fsinfo_})
    {
        if (s >= info_.reserved_sector_count)
        {
            continue;
        }
        Sector b{};
        if (auto st = read_sector(s, b); !st)
        {
            return st;
        }
        if (r32(b.data()) != 0x41615252 || r32(b.data() + 484) != 0x61417272 || r32(b.data() + 508) != 0xaa550000)
        {
            continue; // Never write a hint to an unrelated reserved sector.
        }
        w32(b.data() + 488, free_count_);
        w32(b.data() + 492, free_count_ ? next_free_ : 0xffffffff);
        if (auto st = write_sector(s, b); !st)
        {
            return st;
        }
    }
    return {};
}

Status FatFileSystem::unlink_node(FatNode& node)
{
    node.live_ = false;
    // An empty retained file can grow after unlink.
    const auto index = &node - nodes_.data();
    orphans_[index / 32] |= 1u << (index % 32);
    return node.references_ ? Status{} : reclaim_orphan(node);
}

Status FatFileSystem::reclaim_orphan(FatNode& node)
{
    if (node.references_)
    {
        return Status::busy("FAT retained unlinked data prevents clean publication");
    }
    if (auto status = start_write(); !status)
    {
        return status;
    }
    const auto before = write_sequence_;
    auto status = shrink(node, 0);
    if (status)
    {
        const auto index = &node - nodes_.data();
        orphans_[index / 32] &= ~(1u << (index % 32));
    }
    else if (write_sequence_ != before)
    {
        // A partially freed chain cannot be walked again.
        failed_ = true;
    }
    return status;
}

Status FatFileSystem::sync()
{
    Guard guard(*this);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!mounted_ || failed_)
    {
        return Status::io_error("FAT sync unavailable");
    }
    if (!writable_)
    {
        return {};
    }
    if (!dirty_)
    {
        auto st = device_->flush();
        if (!st)
        {
            cached_node_ = nullptr;
        }
        return st;
    }
    cached_node_ = nullptr;
    // Check every retained chain before the first reclamation write.
    for (bool reclaim : {false, true})
    {
        for (usize word = 0; word < orphans_.size(); ++word)
        {
            for (auto bits = orphans_[word]; bits; bits &= bits - 1)
            {
                OK_PATH_COUNT(orphan_checks);
                auto& node = nodes_[word * 32 + lowest_bit(bits)];
                if (!node.first_)
                {
                    continue;
                }
                if (node.references_)
                {
                    return Status::busy("FAT retained unlinked data prevents clean publication");
                }
                if (reclaim)
                {
                    if (auto status = reclaim_orphan(node); !status)
                    {
                        return status;
                    }
                }
            }
        }
    }
    if (auto st = persist_fat_hints(); !st)
    {
        failed_ = true;
        return st;
    }
    if (auto st = device_->flush(); !st)
    {
        failed_ = true;
        return st;
    }
    if (auto st = set_dirty(false); !st)
    {
        return st;
    }
    if (auto st = device_->flush(); !st)
    {
        failed_ = true;
        return st;
    }
    dirty_ = false;
    return {};
}

Status FatFileSystem::extend(FatNode& node, u32 wanted)
{
    auto& chain = node.chain_;
    if (wanted <= chain.count)
    {
        return {};
    }
    const u32 held = chain.count;
    if (wanted > info_.cluster_count || (free_count_ != 0xffffffff && wanted - held > free_count_))
    {
        return Status::no_space();
    }
    const u32 extra = node.contiguous_ ? wanted : wanted - chain.count;
    if (extra > walk_budget_)
    {
        return Status::overflow("FAT chain admission budget");
    }
    const auto before = write_sequence_;
    const bool contiguous = node.contiguous_;
    if (contiguous)
    {
        for (u32 i = 0; i < chain.count; ++i)
        {
            if (auto st = set_fat(node.first_ + i, i + 1 == chain.count ? 0xffffffff : node.first_ + i + 1); !st)
            {
                return st;
            }
        }
        node.contiguous_ = false;
    }
    u32 last = chain.tail ? runs_[chain.tail].first + runs_[chain.tail].count - 1 : 0;
    while (chain.count < wanted)
    {
        auto next = allocate_cluster(chain, node.directory_);
        if (!next)
        {
            const auto status = next.status();
            if (status.code() == StatusCode::no_space || status.code() == StatusCode::overflow)
            {
                // Refused for want of clusters or run slots: give back what was taken.
                walk_budget_ -= chain.count - held; // shrink returns it
                if (auto undone = shrink(node, held); !undone)
                {
                    return undone;
                }
                node.contiguous_ = contiguous;
                write_sequence_ = before;
            }
            return status;
        }
        if (last)
        {
            // A visible chain must never lead into an unallocated cluster.
            if (auto st = barrier(); !st)
            {
                return st;
            }
            if (auto st = set_fat(last, next.value()); !st)
            {
                return st;
            }
        }
        else
        {
            node.first_ = next.value();
        }
        last = next.value();
    }
    walk_budget_ -= extra;
    return {};
}

Status FatFileSystem::publish(FatNode& node)
{
    return !node.live_ || &node == &nodes_[0] ? Status{} : write_set(node, false);
}

Status FatFileSystem::write_set(FatNode& node, bool fresh)
{
    const auto name = node.name();
    auto& parent = nodes_[node.parent_];
    auto& primary = node.primary_;
    media::Units units;
    if (!media::decode(name, units))
    {
        return corrupt();
    }
    const auto slots = node.slots_;
    if (info_.variant == FatVariant::fat32)
    {
        if (fresh)
        {
            bool unique = false;
            for (u32 serial = 1; serial <= max_nodes + 2; ++serial)
            {
                primary[0] = std::byte{'F'};
                auto number = serial;
                for (usize i = 8; i > 1; --i)
                {
                    primary[i - 1] = std::byte('0' + number % 10);
                    number /= 10;
                }
                primary[8] = std::byte{'D'};
                primary[9] = std::byte{'A'};
                primary[10] = std::byte{'T'};
                primary[12] = std::byte{};
                auto alias = short_name(primary.data());
                if (!alias)
                {
                    return alias.status();
                }
                if (same(name, alias.value().view()) || lookup(parent, alias.value().view()))
                {
                    continue;
                }
                node.alias_ = alias.value();
                unique = true;
                break;
            }
            if (!unique)
            {
                return Status::overflow("FAT aliases exhausted");
            }
            for (u32 i = 0; i < slots - 1; ++i)
            {
                const u32 sequence = slots - 1 - i;
                Entry e{};
                e[0] = std::byte(sequence | (i ? 0 : 0x40));
                e[11] = std::byte{0x0f};
                e[13] = std::byte(short_sum(primary.data()));
                for (usize j = 0; j < 13; ++j)
                {
                    const auto index = (sequence - 1) * 13 + j;
                    w16(e.data() + lfn_offsets[j],
                        index < units.size    ? units.data[index]
                        : index == units.size ? 0
                                              : 0xffff);
                }
                if (auto st = put_entry(parent, node.slot_ + i, e); !st)
                {
                    return st;
                }
            }
        }
        w16(primary.data() + 20, static_cast<u16>(node.first_ >> 16));
        w16(primary.data() + 26, static_cast<u16>(node.first_));
        w32(primary.data() + 28, node.directory_ ? 0 : static_cast<u32>(node.size_));
        return put_entry(parent, node.slot_ + slots - 1, primary);
    }
    if (slots < 3 || slots > 19 || slots != 2 + (units.size + 14) / 15)
    {
        return corrupt();
    }
    std::array<std::byte, 608> set{};
    if (!fresh)
    {
        // The checksum includes reserved bytes and name padding from the writer.
        for (u32 i = 1; i < slots; ++i)
        {
            Entry existing{};
            if (auto st = entry(parent, node.slot_ + i, existing); !st)
            {
                return st;
            }
            bulk::copy(set.data() + 32 * i, existing.data(), 32);
        }
    }
    primary[0] = std::byte{0x85};
    primary[1] = std::byte(slots - 1);
    bulk::copy(set.data(), primary.data(), 32);
    set[32] = std::byte{0xc0};
    set[33] = std::byte(node.contiguous_ && node.size_ ? 3 : 1);
    set[35] = std::byte(units.size);
    w16(set.data() + 36, name_hash(name));
    w64(set.data() + 40, node.valid_);
    w32(set.data() + 52, node.first_);
    w64(set.data() + 56, node.size_);
    for (u32 i = 2; i < slots; ++i)
    {
        set[i * 32] = std::byte{0xc1};
    }
    for (usize i = 0; i < units.size; ++i)
    {
        w16(set.data() + 66 + (i / 15) * 32 + (i % 15) * 2, units.data[i]);
    }
    w16(set.data() + 2, set_sum(std::span{set}.first(slots * 32)));
    bulk::copy(primary.data(), set.data(), 32);
    if (auto st = barrier(); !st)
    {
        return st;
    }
    if (fresh)
    {
        for (u32 i = slots - 1; i > 1; --i)
        {
            Entry e{};
            bulk::copy(e.data(), set.data() + i * 32, 32);
            if (auto st = put_entry(parent, node.slot_ + i, e); !st)
            {
                return st;
            }
            if (auto st = barrier(); !st)
            {
                return st;
            }
        }
    }
    const u64 at = static_cast<u64>(node.slot_) * 32;
    // Publish the checksum and stream in one device block whenever possible.
    const auto block_size = sector_size_ / blocks_per_sector_;
    if (at % block_size <= block_size - 64)
    {
        auto sector = sector_of(parent.chain_, at);
        if (!sector)
        {
            return sector.status();
        }
        Sector s{};
        if (auto st = read_sector(sector.value(), s); !st)
        {
            return st;
        }
        bulk::copy(s.data() + at % sector_size_, set.data(), 64);
        if (auto st = write_sector(sector.value(), s); !st)
        {
            return st;
        }
    }
    else
    {
        if (!fresh)
        {
            Entry hidden = primary;
            hidden[0] = std::byte{5};
            if (auto st = put_entry(parent, node.slot_, hidden); !st)
            {
                return st;
            }
            if (auto st = barrier(); !st)
            {
                return st;
            }
        }
        Entry stream{};
        bulk::copy(stream.data(), set.data() + 32, 32);
        if (auto st = put_entry(parent, node.slot_ + 1, stream); !st)
        {
            return st;
        }
        if (auto st = barrier(); !st)
        {
            return st;
        }
        if (auto st = put_entry(parent, node.slot_, primary); !st)
        {
            return st;
        }
    }
    return barrier();
}

Result<u32> FatFileSystem::free_slots(FatNode& directory, u32 count)
{
    u32 run = 0;
    bool end = false;
    for (u32 slot = 0; slot < 65536; ++slot)
    {
        Entry e{};
        auto st = entry(directory, slot, e);
        if (st.code() == StatusCode::not_found)
        {
            // All missing slots at once, so that a refusal leaves the directory as it was.
            const u32 missing = count - run, per = static_cast<u32>(cluster_bytes() / 32);
            if (slot + missing > 65535)
            {
                return Status::overflow("directory needs an end marker");
            }
            if (auto s = extend(directory, directory.chain_.count + (missing + per - 1) / per); !s)
            {
                return s;
            }
            if (info_.variant == FatVariant::exfat && &directory != &nodes_[0])
            {
                directory.size_ = directory.valid_ = directory.chain_.count * cluster_bytes();
                if (auto s = publish(directory); !s)
                {
                    return s;
                }
            }
        }
        else if (!st)
        {
            return st;
        }
        const auto type = std::to_integer<u8>(e[0]);
        end |= !type;
        const bool free = end || (info_.variant == FatVariant::fat32 ? type == 0xe5 : !(type & 128));
        run = free ? run + 1 : 0;
        if (run == count)
        {
            if (slot == 65535)
            {
                return Status::overflow("directory needs an end marker");
            }
            if (end && (slot + 1) * 32ull < directory.chain_.count * cluster_bytes())
            {
                // Bytes beyond the old end marker may contain stale entries.
                if (auto s = put_entry(directory, slot + 1, {}); !s)
                {
                    return s;
                }
                if (auto s = barrier(); !s)
                {
                    return s;
                }
            }
            return slot + 1 - count;
        }
    }
    return Status::overflow("FAT directory full");
}

Status FatFileSystem::zero(FatNode& node, u64 begin, u64 end)
{
    Sector s{};
    while (begin < end)
    {
        auto sector = sector_of(node.chain_, begin);
        if (!sector)
        {
            return sector.status();
        }
        const usize within = begin % sector_size_;
        const usize n = end - begin < sector_size_ - within ? static_cast<usize>(end - begin) : sector_size_ - within;
        if (within || n != sector_size_)
        {
            if (auto st = read_sector(sector.value(), s); !st)
            {
                return st;
            }
        }
        bulk::fill(s.data() + within, 0, n);
        if (auto st = write_sector(sector.value(), s); !st)
        {
            return st;
        }
        begin += n;
    }
    return {};
}

Status FatFileSystem::resize(FatNode& node, u64 size)
{
    cached_node_ = nullptr;
    if ((!node.live_ && !node.references_) || node.directory_ || node.readonly_)
    {
        return Status::denied();
    }
    if (size > limit())
    {
        return Status::overflow();
    }
    if (!writable_ || failed_)
    {
        return Status::denied();
    }
    if (node.size_ == size)
    {
        return {};
    }
    if (auto st = caches_[&node - nodes_.data()].clear(); !st)
    {
        return st;
    }
    if (auto st = start_write(); !st)
    {
        return st;
    }
    const u32 wanted = static_cast<u32>((size + cluster_bytes() - 1) / cluster_bytes());
    if (size > node.size_)
    {
        if (auto st = extend(node, wanted); !st)
        {
            return st;
        }
        if (info_.variant == FatVariant::fat32)
        {
            if (auto st = zero(node, node.valid_, size); !st)
            {
                return st;
            }
            node.valid_ = size;
        }
    }
    if (!wanted)
    {
        node.first_ = 0;
    }
    node.size_ = size;
    if (node.valid_ > size)
    {
        node.valid_ = size;
    }
    if (auto st = stamp(node, {}, current); !st)
    {
        return st;
    }
    if (auto st = publish(node); !st)
    {
        return st;
    }
    return shrink(node, wanted);
}

bool FatFileSystem::contains(const FatNode& node, u64 offset, usize length) const
{
    return cached_node_ == &node && offset >= cached_offset_ && offset - cached_offset_ <= cached_.size
           && length <= cached_.size - (offset - cached_offset_);
}

void FatFileSystem::cache_range(const FatNode& node)
{
    if (options_.clock && writable_ && node.live_ && !node.readonly_)
    {
        const auto& parent = nodes_[node.parent_];
        const bool ex = info_.variant == FatVariant::exfat;
        const u32 slot = ex ? node.slot_ : node.slot_ + node.slots_ - 1;
        const u64 at = static_cast<u64>(slot) * sizeof(Entry);
        auto sector = sector_of(parent.chain_, at);
        Sector image{};
        if (!sector || !read_sector(sector.value(), image))
        {
            return;
        }
        cached_.primary_sector = sector.value();
        cached_.primary_offset = at % sector_size_;
        bulk::copy(cached_.directory.data(), image.data(), sector_size_);
        // An exFAT set can cross a sector or cluster boundary.
        const usize end = cached_.primary_offset + node.slots_ * sizeof(Entry);
        for (usize offset = sector_size_; ex && offset < end; offset += sector_size_)
        {
            auto next = sector_of(parent.chain_, at - cached_.primary_offset + offset);
            if (!next || !read_sector(next.value(), image))
            {
                return;
            }
            const usize length = end - offset < sector_size_ ? end - offset : sector_size_;
            bulk::copy(cached_.directory.data() + offset, image.data(), length);
        }
    }
    cached_node_ = &node;
}

Status FatFileSystem::publish_time(FatNode& node)
{
    auto* primary = cached_.directory.data() + cached_.primary_offset;
    bulk::copy(primary, node.primary_.data(), sizeof(Entry));
    if (info_.variant == FatVariant::exfat)
    {
        w16(primary + 2, set_sum({primary, node.slots_ * sizeof(Entry)}));
        bulk::copy(node.primary_.data(), primary, sizeof(Entry));
    }
    if (auto st = barrier(); !st)
    {
        return st;
    }
    if (auto st = write_sector(cached_.primary_sector, cached_.directory); !st)
    {
        return st;
    }
    return barrier();
}

Result<usize> FatFileSystem::read_range(const FatNode& node, u64 offset, std::span<std::byte> out)
{
    if (offset >= node.size_ || out.empty())
    {
        return usize{0};
    }
    if (out.size() > node.size_ - offset)
    {
        out = out.first(static_cast<usize>(node.size_ - offset));
    }
    if (contains(node, offset, out.size()))
    {
        const usize start = cached_offset_ % sector_size_ + (offset - cached_offset_);
        bulk::copy(out.data(), cached_.data.data() + start, out.size());
        OK_PATH_COUNT(fat_hits);
        return out.size();
    }
    cached_node_ = nullptr;
    if (offset >= node.valid_)
    {
        bulk::fill(out.data(), 0, out.size());
        return out.size();
    }
    auto fill = [&](u64 at, std::span<std::byte> bytes)
    {
        return media::read_cached(
            caches_[&node - nodes_.data()],
            node.size_,
            at,
            bytes,
            [&](u64 pos, std::span<std::byte> part) { return read(node, pos, part); }
        );
    };
    if (out.size() > positioned_bytes)
    {
        return fill(offset, out);
    }
    const usize prefix = offset % sector_size_;
    const usize length = (prefix + out.size() + sector_size_ - 1) / sector_size_ * sector_size_;
    auto filled = fill(offset - prefix, std::span{cached_.data}.first(length));
    if (!filled)
    {
        return filled.status();
    }
    bulk::fill(cached_.data.data() + filled.value(), 0, length - filled.value());
    // A clean page hit need not have visited the allocation chain.
    cached_.sectors.fill(0);
    cached_offset_ = offset;
    cached_.size = out.size();
    cache_range(node);
    bulk::copy(out.data(), cached_.data.data() + prefix, out.size());
    return out.size();
}

Status FatFileSystem::read(const FatNode& node, u64 offset, std::span<std::byte> out) const
{
    Sector s{};
    while (!out.empty() && offset < node.valid_)
    {
        auto sector = sector_of(node.chain_, offset);
        if (!sector)
        {
            return sector.status();
        }
        if (auto st = read_sector(sector.value(), s); !st)
        {
            return st;
        }
        const usize within = offset % sector_size_;
        usize n = sector_size_ - within;
        if (n > out.size())
        {
            n = out.size();
        }
        if (n > node.valid_ - offset)
        {
            n = static_cast<usize>(node.valid_ - offset);
        }
        bulk::copy(out.data(), s.data() + within, n);
        out = out.subspan(n);
        offset += n;
    }
    if (!out.empty())
    {
        bulk::fill(out.data(), 0, out.size());
    }
    return {};
}

Status FatFileSystem::overwrite(const FatNode& node, u64 offset, std::span<const std::byte> bytes)
{
    const u64 base = cached_offset_ - cached_offset_ % sector_size_;
    const auto start = static_cast<usize>(offset - base);
    const usize first = start / sector_size_, last = (start + bytes.size() - 1) / sector_size_;
    for (usize i = first; i <= last; ++i)
    {
        if (!cached_.sectors[i])
        {
            auto sector = sector_of(node.chain_, base + i * sector_size_);
            if (!sector)
            {
                return sector.status();
            }
            cached_.sectors[i] = sector.value();
        }
    }
    bulk::copy(cached_.data.data() + start, bytes.data(), bytes.size());
    auto* queue = device_->block_queue();
    if (queue && queue->limits().depth && queue->limits().bytes >= sector_size_)
    {
        ++write_sequence_;
        return write_runs(
            *queue,
            {cached_.sectors.data() + first, last - first + 1},
            cached_.data.data() + first * sector_size_,
            sector_size_,
            blocks_per_sector_
        );
    }
    for (usize i = first; i <= last; ++i)
    {
        if (auto st = write_sector(cached_.sectors[i], {cached_.data.data() + i * sector_size_, sector_size_}); !st)
        {
            return st;
        }
    }
    return {};
}

Status FatFileSystem::write_data(FatNode& node, u64 offset, std::span<const std::byte> bytes)
{
    const u64 end = offset + bytes.size();
    if (end > node.size_)
    {
        if (auto st = extend(node, static_cast<u32>((end + cluster_bytes() - 1) / cluster_bytes())); !st)
        {
            return st;
        }
    }
    if (auto st = zero(node, node.valid_, offset); !st)
    {
        return st;
    }
    const bool cache = bytes.size() <= positioned_bytes;
    cached_offset_ = offset;
    cached_.size = bytes.size();
    usize index = 0;
    Sector s;
    while (!bytes.empty())
    {
        auto sector = sector_of(node.chain_, offset);
        if (!sector)
        {
            return sector.status();
        }
        const usize within = offset % sector_size_;
        const usize n = bytes.size() < sector_size_ - within ? bytes.size() : sector_size_ - within;
        if (n != sector_size_)
        {
            if (auto st = read_sector(sector.value(), s); !st)
            {
                return st;
            }
        }
        bulk::copy(s.data() + within, bytes.data(), n);
        if (auto st = write_sector(sector.value(), s); !st)
        {
            return st;
        }
        if (cache)
        {
            cached_.sectors[index] = sector.value();
            bulk::copy(cached_.data.data() + index * sector_size_, s.data(), sector_size_);
            ++index;
        }
        offset += n;
        bytes = bytes.subspan(n);
    }
    return {};
}

Status FatFileSystem::write(FatNode& node, u64 offset, std::span<const std::byte> bytes)
{
    const bool hit = contains(node, offset, bytes.size());
    cached_node_ = nullptr;
    if ((!node.live_ && !node.references_) || node.directory_ || node.readonly_ || !writable_ || failed_)
    {
        return Status::denied();
    }
    if (bytes.empty())
    {
        return {};
    }
    if (offset > limit() || bytes.size() > limit() - offset)
    {
        return Status::overflow();
    }
    if (auto st = caches_[&node - nodes_.data()].clear(); !st)
    {
        return st;
    }
    if (auto st = start_write(); !st)
    {
        return st;
    }
    const u64 end = offset + bytes.size();
    const bool grows = end > node.valid_;
    const bool cached = hit && !grows;
    if (cached)
    {
        if (auto st = overwrite(node, offset, bytes); !st)
        {
            return st;
        }
        OK_PATH_COUNT(fat_hits);
    }
    else if (auto st = write_data(node, offset, bytes); !st)
    {
        return st;
    }
    if (grows)
    {
        node.valid_ = end;
    }
    if (end > node.size_)
    {
        node.size_ = end;
    }
    const auto previous = node.primary_;
    if (auto st = stamp(node, {}, current); !st)
    {
        return st;
    }
    if (node.live_ && (grows || previous != node.primary_))
    {
        if (auto st = cached ? publish_time(node) : publish(node); !st)
        {
            return st;
        }
    }
    if (cached)
    {
        cached_node_ = &node;
    }
    else if (bytes.size() <= positioned_bytes)
    {
        cache_range(node);
    }
    return {};
}

Result<Node*> FatFileSystem::create(FatNode& parent, std::string_view name, const InitialNodeAttributes& attributes)
{
    if (!parent.live_ || !parent.directory_)
    {
        return Status::not_directory();
    }
    if (parent.readonly_)
    {
        return Status::denied();
    }
    const bool directory = attributes.type == NodeType::directory;
    if ((!directory && attributes.type != NodeType::regular) || attributes.uid != options_.uid
        || attributes.gid != options_.gid || attributes.mode != options_.permissions(directory, false))
    {
        return Status::unsupported("FAT mount permissions are fixed");
    }
    if (name.size() >= max_path_segment)
    {
        return Status::name_too_long();
    }
    media::Units units;
    if (!name_valid(name) || !media::decode(name, units))
    {
        return Status::invalid_argument();
    }
    if (lookup(parent, name))
    {
        return Status::already_exists();
    }
    usize index = 1;
    while (index < used_
           && (nodes_[index].live_ || nodes_[index].references_ || nodes_[index].first_ || nodes_[index].exposed_))
    {
        ++index;
    }
    if (index == max_nodes)
    {
        return Status::no_memory("FAT identity capacity");
    }
    if (auto st = caches_[index].clear(); !st)
    {
        return st;
    }
    auto& node = nodes_[index];
    node = FatNode{};
    node.fs_ = this;
    node.parent_ = static_cast<u32>(&parent - nodes_.data());
    node.directory_ = directory;
    if (auto st = node.name_.assign(name); !st)
    {
        return st;
    }
    const bool ex = info_.variant == FatVariant::exfat;
    node.primary_[ex ? 4 : 11] = std::byte(directory ? 16 : 32);
    if (auto st = stamp(node, current, current, true); !st)
    {
        return st;
    }
    if (auto st = start_write(); !st)
    {
        return st;
    }
    const auto before = write_sequence_;
    node.slots_ = static_cast<u32>(ex ? 2 + (units.size + 14) / 15 : 1 + (units.size + 12) / 13);
    if (directory)
    {
        if (auto st = extend(node, 1); !st)
        {
            return st;
        }
        if (ex)
        {
            node.size_ = node.valid_ = cluster_bytes();
        }
        else
        {
            for (u32 i = 0; i < 2; ++i)
            {
                Entry dot = node.primary_;
                for (usize j = 0; j < 11; ++j)
                {
                    dot[j] = std::byte{' '};
                }
                dot[0] = std::byte{'.'};
                if (i)
                {
                    dot[1] = std::byte{'.'};
                }
                const auto c = i ? (node.parent_ ? parent.first_ : 0) : node.first_;
                w16(dot.data() + 20, static_cast<u16>(c >> 16));
                w16(dot.data() + 26, static_cast<u16>(c));
                if (auto st = put_entry(node, i, dot); !st)
                {
                    return st;
                }
            }
        }
    }
    const auto prepared = write_sequence_;
    auto free = free_slots(parent, node.slots_);
    if (!free)
    {
        // Nothing names the new cluster yet.
        if (directory && write_sequence_ == prepared)
        {
            if (auto st = shrink(node, 0); !st)
            {
                return st;
            }
            write_sequence_ = before;
        }
        return free.status();
    }
    node.slot_ = free.value();
    if (auto st = write_set(node, true); !st)
    {
        return st;
    }
    node.live_ = true;
    if (index == used_)
    {
        ++used_;
    }
    return static_cast<Node*>(&node);
}

Status FatFileSystem::retire(const FatNode& node)
{
    const bool ex = info_.variant == FatVariant::exfat;
    auto& parent = nodes_[node.parent_];
    for (u32 i = 0; i < node.slots_; ++i)
    {
        const u32 slot = node.slot_ + (ex ? i : node.slots_ - 1 - i);
        Entry e{};
        if (auto st = entry(parent, slot, e); !st)
        {
            return st;
        }
        e[0] = ex ? e[0] & std::byte{127} : std::byte{0xe5};
        if (auto st = put_entry(parent, slot, e); !st)
        {
            return st;
        }
        if (!i)
        {
            if (auto st = barrier(); !st)
            {
                return st;
            }
        }
    }
    return barrier();
}

Status FatFileSystem::remove(
    FatNode& parent,
    std::string_view name,
    bool directory,
    RemovalCheck* check,
    notify::Change& change
)
{
    if (name == "." || name == "..")
    {
        return Status::invalid_argument();
    }
    auto found = lookup(parent, name, check ? &check->victim : nullptr);
    if (!found)
    {
        return found.status();
    }
    auto& node = nodes_[found.value()];
    if (check && &check->victim != &node)
    {
        return check->conflict();
    }
    if (node.directory_ != directory)
    {
        return Status::invalid_argument();
    }
    if (node.readonly_ || parent.readonly_)
    {
        return Status::denied();
    }
    if (directory)
    {
        for (usize i = 1; i < used_; ++i)
        {
            if (nodes_[i].live_ && nodes_[i].parent_ == found.value())
            {
                return Status::not_empty();
            }
        }
    }
    if (auto st = start_write(); !st)
    {
        return st;
    }
    if (auto st = retire(node); !st)
    {
        return st;
    }
    change.kind = notify::deleted;
    change.name = node.name();
    change.parent = notify::identify(parent, parent.metadata_active());
    change.victim = notify::identify(node, node.metadata_active());
    change.directory = directory;
    change.dead = !node.references_;
    change.nameless = true;
    return unlink_node(node);
}

Status FatFileSystem::move(FatNode& node, FatNode& parent, std::string_view name, FatNode* victim)
{
    if (node.readonly_ || parent.readonly_ || nodes_[node.parent_].readonly_ || (victim && victim->readonly_))
    {
        return Status::denied();
    }
    const auto destination = static_cast<u32>(&parent - nodes_.data());
    for (u32 i = destination; i; i = nodes_[i].parent_)
    {
        if (&node == &nodes_[i])
        {
            return Status::invalid_argument("directory move cycle");
        }
    }
    if (victim)
    {
        if (node.directory_ != victim->directory_)
        {
            return victim->directory_ ? Status::is_directory() : Status::not_directory();
        }
        if (victim->directory_)
        {
            for (usize i = 1; i < used_; ++i)
            {
                if (nodes_[i].live_ && &nodes_[nodes_[i].parent_] == victim)
                {
                    return Status::not_empty();
                }
            }
        }
    }
    media::Units units;
    if (!media::decode(name, units))
    {
        return Status::invalid_argument();
    }
    const bool ex = info_.variant == FatVariant::exfat;
    const u32 slots = static_cast<u32>(ex ? 2 + (units.size + 14) / 15 : 1 + (units.size + 12) / 13);
    if (auto st = start_write(); !st)
    {
        return st;
    }
    auto free = free_slots(parent, slots);
    if (!free)
    {
        return free.status();
    }
    if (victim)
    {
        if (auto st = retire(*victim); !st)
        {
            return st;
        }
        if (auto st = unlink_node(*victim); !st)
        {
            return st;
        }
    }
    // Withdraw the source before another name can reference its allocation.
    if (auto st = retire(node); !st)
    {
        return st;
    }
    if (!ex && node.directory_ && node.parent_ != destination)
    {
        Entry dot{};
        if (auto st = entry(node, 1, dot); !st)
        {
            return st;
        }
        const u32 c = destination ? parent.first_ : 0;
        w16(dot.data() + 20, static_cast<u16>(c >> 16));
        w16(dot.data() + 26, static_cast<u16>(c));
        if (auto st = put_entry(node, 1, dot); !st)
        {
            return st;
        }
    }
    node.parent_ = destination;
    node.slot_ = free.value();
    node.slots_ = slots;
    if (auto st = node.name_.assign(name); !st)
    {
        return st;
    }
    return write_set(node, true);
}

Metadata FatNode::metadata() const
{
    auto result = query_metadata();
    return result ? result.value() : Metadata{};
}

Metadata FatNode::metadata_active() const
{
    Metadata m;
    m.type = directory_ ? NodeType::directory : NodeType::regular;
    m.provider = {ProviderType::vfat, fs_ && !fs_->writable_};
    m.mode = mode_for(m.type, fs_->options_.permissions(directory_, readonly_ || !fs_->writable_ || fs_->failed_));
    m.uid = fs_->options_.uid;
    m.gid = fs_->options_.gid;
    m.size = media::native_size(size_);
    m.block_size = static_cast<u32>(fs_->cluster_bytes());
    m.blocks = static_cast<u64>(chain_.count) * (m.block_size / 512);
    m.attributes = attributes_;
    m.attributes.inode = static_cast<u64>(this - fs_->nodes_.data()) + 1;
    m.attributes.mark(Attribute::inode);
    m.attributes.mark(Attribute::blocks512);
    m.link_count = live_ ? 1 : 0;
    return m;
}

Result<Metadata> FatNode::query_metadata() const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    return live_ || references_ ? Result<Metadata>{metadata_active()} : Result<Metadata>{Status::not_found()};
}

Result<EpochTimestamp> FatNode::creation_time() const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if ((!live_ && !references_) || created_.source == TimestampSource::unavailable)
    {
        return Status::not_found();
    }
    return created_;
}

Result<u64> FatNode::size64() const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!live_ && !references_)
    {
        return Status::not_found();
    }
    return size_;
}

Result<FileBuffer> FatNode::read(usize offset, usize count) const
{
    Result<FileBuffer> result{std::in_place};
    auto& buffer = result.value();
    auto n = read64(offset, std::span{buffer.data}.first(count < buffer.data.size() ? count : buffer.data.size()));
    if (!n)
    {
        return n.status();
    }
    buffer.size = n.value();
    return result;
}

Result<usize> FatNode::read64(u64 offset, std::span<std::byte> out) const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!live_ && !references_)
    {
        return Status::not_found();
    }
    if (directory_)
    {
        return Status::is_directory();
    }
    if (fs_->failed_)
    {
        return Status::io_error();
    }
    return fs_->read_range(*this, offset, out);
}

Status FatNode::write(usize offset, std::span<const std::byte> bytes)
{
    return write64(offset, bytes);
}

Status FatNode::write64(u64 offset, std::span<const std::byte> bytes)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    const auto before = fs_->write_sequence_;
    auto st = fs_->write(*this, offset, bytes);
    if (!st && before != fs_->write_sequence_)
    {
        fs_->failed_ = true;
    }
    return st;
}

Result<usize> FatNode::append(std::span<const std::byte> bytes)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (size_ > ~usize{} || bytes.size() > ~usize{} - size_)
    {
        fs_->cached_node_ = nullptr;
        return Status::overflow();
    }
    const auto at = static_cast<usize>(size_);
    const auto before = fs_->write_sequence_;
    auto st = fs_->write(*this, at, bytes);
    if (!st && before != fs_->write_sequence_)
    {
        fs_->failed_ = true;
    }
    if (!st)
    {
        return st;
    }
    return at;
}

Status FatNode::truncate(usize size)
{
    return truncate64(size);
}

Status FatNode::truncate64(u64 size)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    const auto before = fs_->write_sequence_;
    auto st = fs_->resize(*this, size);
    if (!st && before != fs_->write_sequence_)
    {
        fs_->failed_ = true;
    }
    return st;
}

Status FatNode::set_times(TimestampChange access, TimestampChange modification)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (this == &fs_->nodes_[0] || readonly_ || !fs_->writable_ || fs_->failed_ || (!live_ && !references_))
    {
        return Status::denied();
    }
    if (access.kind == TimestampChange::Kind::now || modification.kind == TimestampChange::Kind::now)
    {
        EpochTimestamp now;
        if (!fs_->options_.clock || !fs_->options_.clock(now))
        {
            return Status::unsupported("FAT clock unavailable");
        }
        for (auto* field : {&access, &modification})
        {
            if (field->kind == TimestampChange::Kind::now)
            {
                *field = {TimestampChange::Kind::value, now.seconds, now.nanoseconds};
            }
        }
    }
    if (auto st = fs_->stamp(*this, access, modification); !st)
    {
        return st;
    }
    auto st = fs_->start_write();
    if (st)
    {
        st = fs_->publish(*this);
    }
    if (!st)
    {
        fs_->failed_ = true;
    }
    return st;
}

Result<FilesystemStatistics> FatNode::filesystem_statistics() const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (fs_->free_count_ == 0xffffffff)
    {
        if (auto st = fs_->count_free(); !st)
        {
            return st;
        }
    }
    return FilesystemStatistics{
        fs_->info_.variant == FatVariant::fat32 ? 0x4d44u : 0x2011bab0u,
        fs_->cluster_bytes(),
        fs_->info_.cluster_count,
        fs_->free_count_,
        fs_->free_count_,
        0,
        0,
        255,
        !fs_->writable_ || fs_->failed_
    };
}

Status FatNode::rename(std::string_view old_name, Node& destination, std::string_view new_name)
{
    auto result = move(old_name, destination, new_name, nullptr);
    return result ? Status{} : result.status();
}

Result<bool> FatNode::rename_checked(
    std::string_view old_name,
    Node& destination,
    std::string_view new_name,
    const RenameCheck& check
)
{
    return move(old_name, destination, new_name, &check);
}

Result<bool> FatNode::move(
    std::string_view old_name,
    Node& destination,
    std::string_view new_name,
    const RenameCheck* check
)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy();
    }
    if (new_name.size() >= max_path_segment)
    {
        return Status::name_too_long();
    }
    if (!name_valid(new_name) || old_name == "." || old_name == "..")
    {
        return Status::invalid_argument();
    }
    FixedString<name_capacity> original, replacement(new_name);
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    fs_->cached_node_ = nullptr;
    FatNode* parent = nullptr;
    for (usize i = 0; i < fs_->used_; ++i)
    {
        if (&fs_->nodes_[i] == &destination)
        {
            parent = &fs_->nodes_[i];
        }
    }
    if (!parent)
    {
        return Status::cross_device();
    }
    if (!parent->directory_ || !parent->live_)
    {
        return Status::not_directory();
    }
    auto src = fs_->lookup(*this, old_name, check ? &check->source : nullptr);
    auto dst = fs_->lookup(*parent, new_name, check ? check->target : nullptr);
    auto* target = dst ? &fs_->nodes_[dst.value()] : nullptr;
    if (check && (!src || &fs_->nodes_[src.value()] != &check->source || target != check->target))
    {
        return false;
    }
    if (!src)
    {
        return src.status();
    }
    auto& node = fs_->nodes_[src.value()];
    if (check)
    {
        if (auto st = entry_access(check->from, metadata_active()); !st)
        {
            return st;
        }
        if (auto st = entry_access(check->to, parent->metadata_active()); !st)
        {
            return st;
        }
    }
    if (target == &node)
    {
        if (node.name() == new_name || !fs_->same(node.name(), new_name))
        {
            return true;
        }
        target = nullptr;
    }
    original = node.name_;
    const auto before = fs_->write_sequence_;
    if (auto st = fs_->move(node, *parent, replacement.view(), target); !st)
    {
        if (before != fs_->write_sequence_)
        {
            fs_->failed_ = true;
        }
        return st;
    }
    change.kind = notify::moved_from;
    change.parent = notify::identify(*this, metadata_active());
    change.source = notify::identify(node, node.metadata_active());
    change.destination = notify::identify(*parent, parent->metadata_active());
    change.name = original.view();
    change.replacement = replacement.view();
    change.directory = node.directory_;
    change.nameless = true;
    if (target)
    {
        change.victim = notify::identify(*target, target->metadata_active());
        change.dead = !target->references_;
    }
    change.commit();
    return true;
}

Status FatNode::sync()
{
    return fs_ ? fs_->sync() : Status::not_found();
}

Status FatNode::retain()
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if ((!live_ && !references_) || references_ == ~u32{0})
    {
        return Status::busy();
    }
    ++references_;
    return {};
}

Status FatNode::release()
{
    std::optional<notify::Batch> batch;
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!references_)
    {
        return Status::invalid_argument();
    }
    --references_;
    if (!references_ && !live_ && notify::watches.load(std::memory_order_acquire))
    {
        const notify::Lock::Guard hold(notify::lock);
        batch.emplace().emit(notify::identify(*this, metadata_active()), notify::delete_self);
    }
    if (!references_ && !live_)
    {
        if (first_)
        {
            return fs_->reclaim_orphan(*this);
        }
        const auto index = this - fs_->nodes_.data();
        fs_->orphans_[index / 32] &= ~(1u << (index % 32));
    }
    return {};
}

Status FatNode::expose_borrowed_identity()
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!live_ && !references_)
    {
        return Status::not_found();
    }
    exposed_ = true;
    return {};
}

Result<Node*> FatNode::lookup_child(std::string_view name)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    auto found = fs_->lookup(*this, name);
    if (!found)
    {
        return found.status();
    }
    auto& node = fs_->nodes_[found.value()];
    node.exposed_ = true;
    return static_cast<Node*>(&node);
}

Result<Node*> FatNode::lookup_child_retained(std::string_view name)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    auto found = fs_->lookup(*this, name);
    if (!found)
    {
        return found.status();
    }
    auto& node = fs_->nodes_[found.value()];
    if (node.references_ == ~u32{0})
    {
        return Status::overflow("FAT reference count exhausted");
    }
    ++node.references_;
    return static_cast<Node*>(&node);
}

Node* FatNode::lookup(std::string_view name)
{
    auto node = lookup_child(name);
    return node ? node.value() : nullptr;
}

Result<Node*> FatNode::create_child(std::string_view name, const InitialNodeAttributes& attributes)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("FAT operation already active");
    }
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    const auto before = fs_->write_sequence_;
    auto result = fs_->create(*this, name, attributes);
    if (!result && fs_->write_sequence_ != before)
    {
        fs_->failed_ = true;
    }
    if (result)
    {
        static_cast<FatNode*>(result.value())->exposed_ = true;
        change.kind = notify::created;
        change.name = name;
        change.parent = notify::identify(*this, metadata_active());
        change.directory = attributes.type == NodeType::directory;
        change.commit();
    }
    return result;
}

Result<Node*> FatNode::create_child_retained(std::string_view name, const InitialNodeAttributes& attributes)
{
    return create_child_checked(name, attributes, {});
}

Result<Node*> FatNode::create_child_checked(
    std::string_view name,
    const InitialNodeAttributes& attributes,
    const ResolveContext& context
)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("FAT operation already active");
    }
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    const auto before = fs_->write_sequence_;
    if (auto st = entry_access(context, metadata_active()); !st)
    {
        return st;
    }
    auto result = fs_->create(*this, name, attributes);
    if (!result && fs_->write_sequence_ != before)
    {
        fs_->failed_ = true;
    }
    if (result)
    {
        ++static_cast<FatNode*>(result.value())->references_;
        if (context.alias)
        {
            context.alias->self =
                notify::identify(*result.value(), static_cast<FatNode*>(result.value())->metadata_active());
            change.opener = context.alias;
        }
        change.kind = notify::created;
        change.name = name;
        change.parent = notify::identify(*this, metadata_active());
        change.directory = attributes.type == NodeType::directory;
        change.commit();
    }
    return result;
}

Status FatNode::create(std::string_view name, NodeType type)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    const auto& o = fs_->options_;
    auto made = create_child_retained(name, {type, o.permissions(type == NodeType::directory, false), o.uid, o.gid});
    return made ? made.value()->release() : made.status();
}

Status FatNode::remove(std::string_view name, bool directory)
{
    return remove_checked(name, directory, {});
}

Status FatNode::remove_checked(
    std::string_view name,
    bool directory,
    const ResolveContext& context,
    RemovalCheck* check
)
{
    if (!fs_)
    {
        return Status::not_found();
    }
    if (fs_->gate_.owned_by_current_cpu())
    {
        return Status::busy("FAT operation already active");
    }
    notify::Change change;
    const NameCommit commit;
    if (!commit.status)
    {
        return commit.status;
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    fs_->cached_node_ = nullptr;
    const auto before = fs_->write_sequence_;
    if (auto st = entry_access(context, metadata_active()); !st)
    {
        return st;
    }
    auto result = fs_->remove(*this, name, directory, check, change);
    if (result && !(check && check->changed))
    {
        change.commit();
    }
    if (!result && fs_->write_sequence_ != before)
    {
        fs_->failed_ = true;
    }
    return result;
}

Result<DirectoryListing> FatNode::list(DirectoryReadIntent) const
{
    return list_entries(0, false);
}

Result<DirectoryListing> FatNode::list_from(usize start, DirectoryReadIntent) const
{
    return list_entries(start, true);
}

Result<DirectoryListing> FatNode::list_entries(usize start, bool paged) const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    if (!live_ || !directory_)
    {
        return Status::not_directory();
    }
    Result<DirectoryListing> checked{std::in_place};
    auto& out = checked.value();
    const u32 parent = static_cast<u32>(this - fs_->nodes_.data());
    for (usize i = 1; i < fs_->used_; ++i)
    {
        const auto& child = fs_->nodes_[i];
        if (!child.live_ || child.parent_ != parent)
        {
            continue;
        }
        if (start)
        {
            --start;
            continue;
        }
        if (out.count == out.entries.size())
        {
            if (paged)
            {
                return checked;
            }
            return Status::overflow("FAT directory listing capacity");
        }
        auto& e = out.entries[out.count++];
        static_cast<void>(e.name.assign(child.name_.view()));
        e.metadata = child.metadata_active();
    }
    return checked;
}

Result<PathString> FatNode::directory_path(const Node& root) const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    FatFileSystem::Guard guard(*fs_);
    if (!guard.status)
    {
        return guard.status;
    }
    usize top = 0;
    while (top < fs_->used_ && &root != &fs_->nodes_[top])
    {
        ++top;
    }
    if (top == fs_->used_ || !live_ || !directory_)
    {
        return Status::invalid_argument();
    }
    PathString out;
    auto index = static_cast<usize>(this - fs_->nodes_.data());
    for (usize depth = 0; index != top; ++depth)
    {
        if (!index)
        {
            return Status::not_found("directory is outside this root");
        }
        if (depth == FatFileSystem::max_nodes)
        {
            return corrupt();
        }
        if (auto status = out.prepend_component(fs_->nodes_[index].name_.view()); !status)
        {
            return status;
        }
        index = fs_->nodes_[index].parent_;
    }
    return out;
}
} // namespace ok::fs
