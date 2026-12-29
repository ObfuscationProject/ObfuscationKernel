#include "ok/fs/iso9660.hpp"

#include "media_detail.hpp"

namespace ok::fs
{
namespace
{
using Bytes = std::span<const std::byte>;
using Sector = std::array<std::byte, 2048>;

Status invalid()
{
    return Status::io_error("invalid ISO 9660 structure");
}

u32 byte(std::byte value)
{
    return std::to_integer<u32>(value);
}

bool both(const std::byte* p, u32& value, usize n = 4)
{
    value = 0;
    for (usize i = 0; i < n; ++i)
    {
        if (p[i] != p[2 * n - 1 - i])
        {
            return false;
        }
        value |= byte(p[i]) << (8 * i);
    }
    return true;
}

std::string_view text(Bytes data)
{
    return {reinterpret_cast<const char*>(data.data()), data.size()};
}

template <usize N>
Status identifier(Bytes data, bool joliet, bool label, FixedString<N>& name)
{
    if (joliet)
    {
        if (data.size() % 2 || data.size() > 254)
        {
            return invalid();
        }
        media::Units units;
        for (usize i = 0; i < data.size(); i += 2)
        {
            units.data[units.size++] = static_cast<u16>((byte(data[i]) << 8) | byte(data[i + 1]));
        }
        if (label)
        {
            while (units.size && (!units.data[units.size - 1] || units.data[units.size - 1] == ' '))
            {
                --units.size;
            }
        }
        if (auto st = media::encode(units, name); !st)
        {
            return st;
        }
    }
    else
    {
        auto value = text(data);
        if (label)
        {
            while (!value.empty() && (value.back() == ' ' || !value.back()))
            {
                value.remove_suffix(1);
            }
        }
        if (auto st = name.assign(value); !st)
        {
            return st;
        }
    }
    if (!label)
    {
        auto value = name.view();
        usize i = value.size();
        while (i && value[i - 1] >= '0' && value[i - 1] <= '9')
        {
            --i;
        }
        if (i && i < value.size() && value[i - 1] == ';')
        {
            while (name.size() >= i)
            {
                name.pop_back();
            }
        }
        if (!name.empty() && name.view().back() == '.')
        {
            name.pop_back();
        }
    }
    return {};
}

bool timestamp(Bytes b, EpochTimestamp& time)
{
    const auto zone = static_cast<int>(byte(b.back())) - (byte(b.back()) >= 128 ? 256 : 0);
    if (zone < -48 || zone > 52)
    {
        return false;
    }
    if (b.size() == 7)
    {
        return media::epoch(
            {1900 + byte(b[0]), byte(b[1]), byte(b[2]), byte(b[3]), byte(b[4]), byte(b[5])},
            zone,
            0,
            time
        );
    }
    for (usize i = 0; i < 16; ++i)
    {
        if (byte(b[i]) < '0' || byte(b[i]) > '9')
        {
            return false;
        }
    }
    const auto pair = [&](usize i) { return (byte(b[i]) - '0') * 10 + byte(b[i + 1]) - '0'; };
    return media::epoch({pair(0) * 100 + pair(2), pair(4), pair(6), pair(8), pair(10), pair(12)}, zone, pair(14), time);
}

bool has(Bytes data, const char* signature)
{
    return data.size() >= 2 && byte(data[0]) == static_cast<u8>(signature[0])
           && byte(data[1]) == static_cast<u8>(signature[1]);
}

bool component(std::string_view name)
{
    if (name.empty() || name == "." || name == "..")
    {
        return false;
    }
    for (char c : name)
    {
        if (c == '/' || !c)
        {
            return false;
        }
    }
    return true;
}
} // namespace

struct IsoFileSystem::Extensions
{
    FixedString<name_capacity> name{};
    FixedString<path_capacity> link{};
    FileAttributes times{};
    u32 mode{}, links{}, child{}, parent{};
    bool relocated{}, more_name{}, more_link{}, more_component{};
};

Status IsoFileSystem::read(u64 at, std::span<std::byte> out) const
{
    if (at > bytes_ || out.size() > bytes_ - at)
    {
        return invalid();
    }
    std::array<std::byte, 4096> block{};
    const auto size = device_->geometry().block_size;
    if (size < 512 || size > 4096 || (size & (size - 1)))
    {
        return invalid();
    }
    while (!out.empty())
    {
        const usize within = at % size;
        const usize n = out.size() < size - within ? out.size() : size - within;
        if (n == size)
        {
            if (auto st = device_->read_blocks(at / size, out.first(n)); !st)
            {
                return st;
            }
        }
        else
        {
            if (auto st = device_->read_blocks(at / size, std::span{block}.first(size)); !st)
            {
                return st;
            }
            bulk::copy(out.data(), block.data() + within, n);
        }
        at += n;
        out = out.subspan(n);
    }
    return {};
}

Status IsoFileSystem::record(Bytes b, Extent& extent) const
{
    if (b.size() < 34 || byte(b[0]) != b.size() || !byte(b[32]) || 33 + byte(b[32]) + (1 - byte(b[32]) % 2) > b.size()
        || byte(b[26]) || byte(b[27]) || (byte(b[25]) & 0x60))
    {
        return invalid();
    }
    u32 volume;
    if (!both(b.data() + 2, extent.block) || !both(b.data() + 10, extent.size) || !both(b.data() + 28, volume, 2)
        || volume != 1)
    {
        return invalid();
    }
    const u64 first = static_cast<u64>(extent.block) + byte(b[1]);
    if (first >= bytes_ / block_size_ || extent.size > bytes_ - first * block_size_)
    {
        return invalid();
    }
    extent.block = static_cast<u32>(first);
    return {};
}

Status IsoFileSystem::system_use(Bytes area, Extensions& info) const
{
    std::array<std::byte, 4096> continuation{};
    for (unsigned depth = 0; depth <= 8; ++depth)
    {
        u32 block = 0, offset = 0, length = 0;
        while (area.size() >= 4 && byte(area[0]))
        {
            const auto n = byte(area[2]);
            if (n < 4 || n > area.size() || byte(area[3]) != 1)
            {
                return invalid();
            }
            auto e = area.first(n);
            area = area.subspan(n);
            if (has(e, "ST"))
            {
                break;
            }
            if (has(e, "CE"))
            {
                if (n != 28 || length || !both(e.data() + 4, block) || !both(e.data() + 12, offset)
                    || !both(e.data() + 20, length) || !length || length > continuation.size() || offset >= block_size_)
                {
                    return invalid();
                }
            }
            else if (has(e, "NM"))
            {
                if (n < 5 || (!info.name.empty() && !info.more_name))
                {
                    return invalid();
                }
                const auto flags = byte(e[4]);
                if ((flags == 2 || flags == 4) && n == 5)
                {
                    continue;
                }
                if (flags > 1 || !info.name.append(text(e.subspan(5))))
                {
                    return invalid();
                }
                info.more_name = flags;
            }
            else if (has(e, "SL"))
            {
                if (n < 5 || (!info.link.empty() && !info.more_link) || byte(e[4]) > 1)
                {
                    return invalid();
                }
                info.more_link = byte(e[4]);
                auto rest = e.subspan(5);
                while (!rest.empty())
                {
                    if (rest.size() < 2 || byte(rest[1]) > rest.size() - 2)
                    {
                        return invalid();
                    }
                    const auto flags = byte(rest[0]), len = byte(rest[1]);
                    auto value = text(rest.subspan(2, len));
                    rest = rest.subspan(2 + len);
                    if (flags > 1 && (len || info.more_component))
                    {
                        return invalid();
                    }
                    if (flags == 8 && info.link.empty())
                    {
                        value = "/";
                    }
                    else if (flags == 2)
                    {
                        value = ".";
                    }
                    else if (flags == 4)
                    {
                        value = "..";
                    }
                    else if (flags > 1 || !len)
                    {
                        return invalid();
                    }
                    else
                    {
                        for (char c : value)
                        {
                            if (!c || c == '/')
                            {
                                return invalid();
                            }
                        }
                    }
                    if (!info.more_component && !info.link.empty() && info.link.view().back() != '/')
                    {
                        if (!info.link.append('/'))
                        {
                            return Status::name_too_long();
                        }
                    }
                    if (!info.link.append(value))
                    {
                        return Status::name_too_long();
                    }
                    info.more_component = flags == 1;
                }
            }
            else if (has(e, "PX"))
            {
                u32 ignored;
                if ((n != 36 && n != 44) || !both(e.data() + 4, info.mode) || !both(e.data() + 12, info.links)
                    || !both(e.data() + 20, ignored) || !both(e.data() + 28, ignored)
                    || (n == 44 && !both(e.data() + 36, ignored)))
                {
                    return invalid();
                }
            }
            else if (has(e, "CL") || has(e, "PL"))
            {
                auto& location = has(e, "CL") ? info.child : info.parent;
                if (n != 12 || location || !both(e.data() + 4, location) || !location
                    || location >= bytes_ / block_size_)
                {
                    return invalid();
                }
            }
            else if (has(e, "RE"))
            {
                if (n != 4)
                {
                    return invalid();
                }
                info.relocated = true;
            }
            else if (has(e, "TF"))
            {
                if (n < 5)
                {
                    return invalid();
                }
                const u32 flags = byte(e[4]), width = flags & 128 ? 17 : 7;
                auto times = e.subspan(5);
                for (u32 bit = 1; bit < 128; bit *= 2)
                {
                    if (!(flags & bit))
                    {
                        continue;
                    }
                    EpochTimestamp t;
                    if (times.size() < width)
                    {
                        return invalid();
                    }
                    const bool known = timestamp(times.first(width), t);
                    times = times.subspan(width);
                    if (!known)
                    {
                        continue; // Zero bytes mean "not specified" (ECMA-119 9.1.5).
                    }
                    if (bit == 2)
                    {
                        info.times.modification = t;
                        info.times.mark(Attribute::modification_time);
                    }
                    if (bit == 4)
                    {
                        info.times.access = t;
                        info.times.mark(Attribute::access_time);
                    }
                    if (bit == 8)
                    {
                        info.times.change = t;
                        info.times.mark(Attribute::change_time);
                    }
                }
                if (!times.empty())
                {
                    return invalid();
                }
            }
            else if (has(e, "SF") || has(e, "ZF"))
            {
                return Status::unsupported("encoded Rock Ridge file");
            }
        }
        if (!length)
        {
            return info.more_name || info.more_link || info.more_component ? invalid() : Status{};
        }
        if (depth == 8)
        {
            return invalid();
        }
        auto target = std::span{continuation}.first(length);
        if (auto st = read(static_cast<u64>(block) * block_size_ + offset, target); !st)
        {
            return st;
        }
        area = target;
    }
    return invalid();
}

void IsoFileSystem::initialize(IsoNode& node, u32 parent, NodeType type)
{
    node.fs_ = this;
    node.parent_ = parent;
    node.first_ = extent_count_;
    auto& m = node.metadata_;
    m.type = type;
    m.mode = mode_for(type, options_.permissions(type == NodeType::directory, true));
    m.uid = options_.uid;
    m.gid = options_.gid;
    m.block_size = block_size_;
}

Status IsoFileSystem::scan(IsoNode& directory)
{
    const auto extent = extents_[directory.first_];
    if (!extent.size || extent.size % block_size_)
    {
        return invalid();
    }
    IsoNode* pending = nullptr;
    FixedString<256> pending_id;
    u32 records = 0;
    for (u64 base = 0; base < extent.size; base += 2048)
    {
        if (!budget_)
        {
            return Status::overflow("ISO directory budget");
        }
        --budget_;
        Sector sector{};
        const auto left = extent.size - base;
        auto bytes = std::span{sector}.first(left < 2048 ? static_cast<usize>(left) : 2048);
        if (auto st = read(static_cast<u64>(extent.block) * block_size_ + base, bytes); !st)
        {
            return st;
        }
        for (usize i = 0; i < bytes.size() && byte(bytes[i]);)
        {
            const auto n = byte(bytes[i]);
            if (n > bytes.size() - i)
            {
                return invalid();
            }
            Bytes b = bytes.subspan(i, n);
            i += n;
            Extent part;
            if (auto st = record(b, part); !st)
            {
                return st;
            }
            const auto id = b.subspan(33, byte(b[32]));
            const auto flags = byte(b[25]);
            const bool multi = flags & 128;
            const bool special = id.size() == 1 && byte(id[0]) < 2;
            Extensions rr{};
            if (ridge_)
            {
                const usize start = 33 + id.size() + 1 - id.size() % 2;
                const usize skip = (!records && &directory == &nodes_[0]) ? 0 : skip_;
                if (b.size() > start)
                {
                    if (skip > b.size() - start)
                    {
                        return invalid();
                    }
                    if (auto st = system_use(b.subspan(start + skip), rr); !st)
                    {
                        return st;
                    }
                }
            }
            if (special != (records < 2) || (special && (byte(id[0]) != records || !(flags & 2) || multi)))
            {
                return invalid();
            }
            ++records;
            if (special && byte(id[0]) == 1)
            {
                const auto parent = extents_[nodes_[directory.parent_].first_].block;
                if ((rr.parent ? rr.parent : part.block) != parent)
                {
                    return invalid();
                }
                continue;
            }
            if (special && (part.block != extent.block || part.size != extent.size))
            {
                return invalid();
            }
            if (pending
                && (text(id) != pending_id.view() || (flags & 6) || rr.relocated || !rr.link.empty() || rr.child))
            {
                return invalid();
            }
            if (rr.relocated || (flags & 4))
            {
                if (multi || special)
                {
                    return invalid();
                }
                continue;
            }
            if (rr.child)
            {
                if (special || multi)
                {
                    return invalid();
                }
                std::array<std::byte, 255> dot{};
                if (auto st = read(static_cast<u64>(rr.child) * block_size_, dot); !st)
                {
                    return st;
                }
                if (auto st = record(std::span{dot}.first(byte(dot[0])), part); !st)
                {
                    return st;
                }
                if (part.block != rr.child || !(byte(dot[25]) & 2))
                {
                    return invalid();
                }
            }
            const auto type = (flags & 2) || rr.child ? NodeType::directory
                              : rr.link.empty()       ? NodeType::regular
                                                      : NodeType::symlink;
            if ((type == NodeType::directory && !rr.link.empty())
                || (multi && (type != NodeType::regular || !part.size || part.size % block_size_)))
            {
                return invalid();
            }
            IsoNode* node = pending;
            if (!pending)
            {
                if (special)
                {
                    node = &directory;
                }
                else
                {
                    if (used_ == max_nodes)
                    {
                        return Status::overflow("ISO node capacity");
                    }
                    node = &nodes_[used_];
                    initialize(*node, static_cast<u32>(&directory - nodes_.data()), type);
                    if (!rr.name.empty())
                    {
                        node->name_ = rr.name;
                    }
                    else if (auto st = identifier(id, joliet_, false, node->name_); !st)
                    {
                        return st;
                    }
                    if (!component(node->name()) || directory.lookup(node->name()))
                    {
                        return invalid();
                    }
                    if (type == NodeType::directory)
                    {
                        for (u32 j = 0; j < used_; ++j)
                        {
                            if (nodes_[j].metadata_.type == NodeType::directory
                                && extents_[nodes_[j].first_].block == part.block)
                            {
                                return invalid();
                            }
                        }
                    }
                    ++used_;
                }
                auto& m = node->metadata_;
                if (rr.mode && !rr.child)
                {
                    if ((rr.mode & 0170000) != node_type_mode(type))
                    {
                        return Status::unsupported("unsupported Rock Ridge type");
                    }
                    m.mode = mode_for(type, (rr.mode & 0555) & ~options_.mask);
                    if (rr.links)
                    {
                        m.link_count = rr.links;
                    }
                }
                m.attributes = rr.times;
                m.attributes.inode = static_cast<u64>(node - nodes_.data()) + 1;
                m.attributes.mark(Attribute::inode);
                m.attributes.mark(Attribute::blocks512);
                if (!m.attributes.has(Attribute::modification_time))
                {
                    if (timestamp(b.subspan(18, 7), m.attributes.modification))
                    {
                        m.attributes.mark(Attribute::modification_time);
                    }
                }
                if (special)
                {
                    continue;
                }
                if (type == NodeType::symlink)
                {
                    if (rr.link.size() > links_.size() - link_bytes_)
                    {
                        return Status::overflow("ISO link capacity");
                    }
                    node->link_offset_ = link_bytes_;
                    bulk::copy(links_.data() + link_bytes_, rr.link.view().data(), rr.link.size());
                    link_bytes_ += static_cast<u32>(rr.link.size());
                    node->size_ = m.size = rr.link.size();
                    continue;
                }
                if (multi)
                {
                    if (auto st = pending_id.assign(text(id)); !st)
                    {
                        return st;
                    }
                }
            }
            else if (!rr.name.empty() && rr.name.view() != pending->name())
            {
                return invalid();
            }
            if (extent_count_ == max_extents)
            {
                return Status::overflow("ISO extent capacity");
            }
            extents_[extent_count_++] = part;
            node->size_ += part.size;
            node->metadata_.size = media::native_size(node->size_);
            node->metadata_.blocks += (static_cast<u64>(part.size) + 511) / 512;
            ++node->count_;
            pending = multi ? node : nullptr;
        }
    }
    return pending || records < 2 ? invalid() : Status{};
}

Status IsoFileSystem::mount(driver::BlockDevice& device, MediaOptions options)
{
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard(gate_);
    if (!guard.status())
    {
        return guard.status();
    }
    if (device_)
    {
        return Status::busy();
    }
    const auto g = device.geometry();
    if ((options.mask & ~0777u) || g.block_size < 512 || g.block_size > 4096 || (g.block_size & (g.block_size - 1))
        || g.block_count > ~u64{} / g.block_size)
    {
        return Status::invalid_argument();
    }
    bytes_ = g.block_count * g.block_size;
    device_ = &device;
    options_ = options;
    if (!options_.memory)
    {
        options_.memory = storage_page_memory();
    }
    Sector primary{}, unicode{};
    bool terminated = false;
    for (u32 i = 16; i < 80; ++i)
    {
        Sector d{};
        if (auto st = read(i * 2048, d); !st)
        {
            return st;
        }
        if (text(Bytes{d}.subspan(1, 5)) != "CD001")
        {
            return invalid();
        }
        const auto kind = byte(d[0]);
        if (kind == 2 && byte(d[6]) == 2)
        {
            continue;
        }
        if (byte(d[6]) != 1)
        {
            return invalid();
        }
        if (kind == 255)
        {
            terminated = true;
            break;
        }
        if (kind == 1 && !byte(primary[0]))
        {
            primary = d;
        }
        if (kind == 2 && byte(d[88]) == '%' && byte(d[89]) == '/'
            && (byte(d[90]) == '@' || byte(d[90]) == 'C' || byte(d[90]) == 'E'))
        {
            unicode = d;
        }
    }
    if (!terminated || !byte(primary[0]))
    {
        return invalid();
    }
    Extent root;
    auto select = [&](const Sector& d) -> Status
    {
        u32 count, logical, volume, total;
        if (!both(d.data() + 80, count) || !both(d.data() + 120, total, 2) || total != 1
            || !both(d.data() + 124, volume, 2) || volume != 1 || !both(d.data() + 128, logical, 2)
            || (logical != 512 && logical != 1024 && logical != 2048) || count > bytes_ / logical || byte(d[156]) != 34
            || byte(d[181]) != 2 || byte(d[188]) != 1 || byte(d[189]))
        {
            return invalid();
        }
        bytes_ = static_cast<u64>(count) * logical;
        block_size_ = logical;
        return record(Bytes{d}.subspan(156, 34), root);
    };
    if (auto st = select(primary); !st)
    {
        return st;
    }
    std::array<std::byte, 255> dot{};
    if (auto st = read(static_cast<u64>(root.block) * block_size_, dot); !st)
    {
        return st;
    }
    if (byte(dot[0]) >= 41 && has(Bytes{dot}.subspan(34), "SP"))
    {
        if (byte(dot[36]) != 7 || byte(dot[37]) != 1 || byte(dot[38]) != 190 || byte(dot[39]) != 239)
        {
            return invalid();
        }
        skip_ = byte(dot[40]);
        ridge_ = true;
    }
    if (!ridge_ && byte(unicode[0]))
    {
        if (auto st = select(unicode); !st)
        {
            return st;
        }
        joliet_ = true;
    }
    if (auto st = identifier(Bytes{joliet_ ? unicode : primary}.subspan(40, 32), joliet_, true, label_); !st)
    {
        return st;
    }
    auto& top = nodes_[0];
    initialize(top, 0, NodeType::directory);
    static_cast<void>(top.name_.assign("/"));
    top.size_ = top.metadata_.size = root.size;
    top.metadata_.blocks = blocks_for_size(root.size);
    top.count_ = 1;
    extents_[extent_count_++] = root;
    used_ = 1;
    for (u32 i = 0; i < used_; ++i)
    {
        if (nodes_[i].metadata_.type == NodeType::directory)
        {
            if (auto st = scan(nodes_[i]); !st)
            {
                return st;
            }
        }
        if (nodes_[i].metadata_.type == NodeType::regular)
        {
            if (options_.memory)
            {
                if (auto st = caches_[i].bind(*options_.memory, pages_, &cache_busy_); !st)
                {
                    return st;
                }
            }
        }
    }
    mounted_ = true;
    return {};
}

Status IsoFileSystem::read(const IsoNode& node, u64 at, std::span<std::byte> out) const
{
    for (u32 i = 0; i < node.count_ && !out.empty(); ++i)
    {
        const auto& e = extents_[node.first_ + i];
        if (at >= e.size)
        {
            at -= e.size;
            continue;
        }
        const usize n = out.size() < e.size - at ? out.size() : static_cast<usize>(e.size - at);
        if (auto st = read(static_cast<u64>(e.block) * block_size_ + at, out.first(n)); !st)
        {
            return st;
        }
        out = out.subspan(n);
        at = 0;
    }
    return out.empty() ? Status{} : invalid();
}

Result<usize> IsoNode::read64(u64 offset, std::span<std::byte> out) const
{
    if (!fs_ || metadata_.type != NodeType::regular)
    {
        return Status::invalid_argument();
    }
    const smp::ServingGate<smp::LockRank::fs_provider>::Guard guard(fs_->gate_);
    if (!guard.status())
    {
        return guard.status();
    }
    // Mark under the reclaim lock: a plain store could overlap an eviction.
    auto* frames = fs_->options_.memory ? &fs_->options_.memory->frames() : nullptr;
    if (frames)
    {
        frames->set_cache_busy(fs_->cache_busy_, true);
    }
    auto result = media::read_cached(
        fs_->caches_[this - fs_->nodes_.data()],
        size_,
        offset,
        out,
        [&](u64 at, std::span<std::byte> data) { return fs_->read(*this, at, data); }
    );
    if (frames)
    {
        frames->set_cache_busy(fs_->cache_busy_, false);
    }
    return result;
}

Result<FileBuffer> IsoNode::read(usize offset, usize count) const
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

Result<usize> IsoNode::read_link(std::span<std::byte> out) const
{
    if (!fs_ || metadata_.type != NodeType::symlink)
    {
        return Status::invalid_argument();
    }
    const auto n = out.size() < size_ ? out.size() : static_cast<usize>(size_);
    bulk::copy(out.data(), fs_->links_.data() + link_offset_, n);
    return n;
}

Node* IsoNode::lookup(std::string_view name)
{
    if (!fs_ || metadata_.type != NodeType::directory)
    {
        return nullptr;
    }
    if (name == ".")
    {
        return this;
    }
    if (name == "..")
    {
        return &fs_->nodes_[parent_];
    }
    for (u32 i = 1; i < fs_->used_; ++i)
    {
        auto& child = fs_->nodes_[i];
        if (&fs_->nodes_[child.parent_] == this && name == child.name())
        {
            return &child;
        }
    }
    return nullptr;
}

Result<DirectoryListing> IsoNode::entries(usize start, bool paged) const
{
    if (!fs_ || metadata_.type != NodeType::directory)
    {
        return Status::not_directory();
    }
    Result<DirectoryListing> result{std::in_place};
    auto& list = result.value();
    for (u32 i = 1; i < fs_->used_; ++i)
    {
        const auto& child = fs_->nodes_[i];
        if (&fs_->nodes_[child.parent_] != this)
        {
            continue;
        }
        if (start)
        {
            --start;
            continue;
        }
        if (list.count == list.entries.size())
        {
            if (!paged)
            {
                return Status::overflow();
            }
            break;
        }
        list.entries[list.count++] = {child.name_, child.metadata_};
    }
    return result;
}

Result<DirectoryListing> IsoNode::list(DirectoryReadIntent) const
{
    return entries(0, false);
}

Result<DirectoryListing> IsoNode::list_from(usize start, DirectoryReadIntent) const
{
    return entries(start, true);
}

Result<PathString> IsoNode::directory_path(const Node& root) const
{
    if (!fs_ || metadata_.type != NodeType::directory)
    {
        return Status::not_directory();
    }
    PathString result;
    for (auto* current = this; current != &root; current = &fs_->nodes_[current->parent_])
    {
        if (current == &fs_->nodes_[0])
        {
            return Status::not_found();
        }
        if (auto st = result.prepend_component(current->name()); !st)
        {
            return st;
        }
    }
    return result;
}

Result<FilesystemStatistics> IsoNode::filesystem_statistics() const
{
    if (!fs_)
    {
        return Status::not_found();
    }
    return FilesystemStatistics{
        0x9660,
        fs_->block_size_,
        fs_->bytes_ / fs_->block_size_,
        0,
        0,
        fs_->used_,
        0,
        255,
        true
    };
}
} // namespace ok::fs
