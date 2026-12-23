#pragma once

// Durable ext4 power-cut matrix shared by the debug-kernel test point (QEMU,
// ten profiles) and its hosted reference (scripts/make_ext4_durable_fixture.py,
// scripts/test_ext4_durable.py). Freestanding: no heap, callers supply every
// buffer. The workload runs once on a logging RAM disk; then every flush
// boundary and every write is a cut point, the surviving image is mounted
// (replaying the journal) on a copy-on-write view, and the recovered tree must
// hash to the state at a step boundary. The final image, journal excluded,
// must hash to the value the hosted run recorded (and e2fsck checked).

#include "ext4_durable_fixture.hpp"
#include "ok/fs/ext4/layout.hpp"

#include <new>
#ifdef OK_DURABLE_TRACE
#include <cstdio>
#endif
#include <span>

namespace ok::testing::ext4_durable
{

inline constexpr usize sector = 512;
inline constexpr usize block = 1024;
inline constexpr usize names = 40;

inline Status decode(std::span<std::byte> out)
{
    if (out.size() != fixture_bytes)
    {
        return Status::invalid_argument("durable fixture buffer size");
    }
    usize in = 0, at = 0;
    const auto word = [&]()
    {
        const u32 value = u32{fixture_rle[in]} | (u32{fixture_rle[in + 1]} << 8) | (u32{fixture_rle[in + 2]} << 16)
                          | (u32{fixture_rle[in + 3]} << 24);
        in += 4;
        return value;
    };
    while (in + 8 <= sizeof(fixture_rle))
    {
        const u32 zeros = word(), literals = word();
        if (zeros > out.size() - at || literals > out.size() - at - zeros || literals > sizeof(fixture_rle) - in)
        {
            return Status::io_error("durable fixture encoding");
        }
        for (u32 i = 0; i < zeros; ++i)
        {
            out[at++] = std::byte{0};
        }
        for (u32 i = 0; i < literals; ++i)
        {
            out[at++] = std::byte{fixture_rle[in++]};
        }
    }
    return at == out.size() && in == sizeof(fixture_rle) ? Status::success()
                                                         : Status::io_error("durable fixture length");
}

[[nodiscard]] inline u64 fnv(u64 hash, std::span<const std::byte> bytes)
{
    for (const auto b : bytes)
    {
        hash = (hash ^ std::to_integer<u8>(b)) * 1099511628211ull;
    }
    return hash;
}

[[nodiscard]] inline u64 fnv(u64 hash, std::string_view text)
{
    return fnv(hash, {reinterpret_cast<const std::byte*>(text.data()), text.size()});
}

[[nodiscard]] inline u64 fnv_u64(u64 hash, u64 value)
{
    std::byte bytes[8];
    for (usize i = 0; i < 8; ++i)
    {
        bytes[i] = std::byte(value >> (i * 8));
    }
    return fnv(hash, bytes);
}

// Everything but the journal (whose commit blocks carry wall-clock stamps).
[[nodiscard]] inline u64 image_hash(std::span<const std::byte> image)
{
    u64 hash = 1469598103934665603ull;
    for (usize b = 0; b < image.size() / block; ++b)
    {
        if (b < journal_first || b >= journal_first + journal_blocks)
        {
            hash = fnv(hash, image.subspan(b * block, block));
        }
    }
    return hash;
}

// A RAM disk recording each write (into `arena`) and flush.
class LogDevice final : public driver::BlockDevice
{
public:
    struct Entry
    {
        u32 sector{}, bytes{}, offset{}; // bytes == 0: a flush
    };

    LogDevice(std::span<std::byte> image, std::span<Entry> entries, std::span<std::byte> arena)
        : image_(image)
        , entries_(entries)
        , arena_(arena)
    {
    }

    driver::BlockGeometry geometry() const override
    {
        return {image_.size() / sector, sector, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        if (out.size() % sector || first * sector + out.size() > image_.size())
        {
            return Status::fault("log device read");
        }
        for (usize i = 0; i < out.size(); ++i)
        {
            out[i] = image_[first * sector + i];
        }
        return Status::success();
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        if (in.size() % sector || first * sector + in.size() > image_.size() || count_ == entries_.size()
            || in.size() > arena_.size() - used_)
        {
            return Status::fault("log device write");
        }
        for (usize i = 0; i < in.size(); ++i)
        {
            image_[first * sector + i] = in[i];
            arena_[used_ + i] = in[i];
        }
        entries_[count_++] = {static_cast<u32>(first), static_cast<u32>(in.size()), static_cast<u32>(used_)};
        used_ += in.size();
        return Status::success();
    }

    Status flush() override
    {
        if (count_ == entries_.size())
        {
            return Status::fault("log device flush");
        }
        entries_[count_++] = {};
        return Status::success();
    }

    [[nodiscard]] usize count() const
    {
        return count_;
    }

    [[nodiscard]] const Entry& entry(usize index) const
    {
        return entries_[index];
    }

    [[nodiscard]] std::span<const std::byte> payload(const Entry& entry) const
    {
        return arena_.subspan(entry.offset, entry.bytes);
    }

private:
    std::span<std::byte> image_;
    std::span<Entry> entries_;
    std::span<std::byte> arena_;
    usize count_{}, used_{};
};

// Reads a base image through a sector overlay; writes land in the overlay.
class OverlayDevice final : public driver::BlockDevice
{
public:
    OverlayDevice(std::span<const std::byte> base, std::span<u32> sectors, std::span<std::byte> data)
        : base_(base)
        , sectors_(sectors)
        , data_(data)
    {
    }

    driver::BlockGeometry geometry() const override
    {
        return {base_.size() / sector, sector, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        if (out.size() % sector || first * sector + out.size() > base_.size())
        {
            return Status::fault("overlay read");
        }
        for (usize s = 0; s < out.size() / sector; ++s)
        {
            const auto slot = find(static_cast<u32>(first + s));
            const std::byte* source =
                slot < count_ ? data_.data() + slot * sector : base_.data() + (first + s) * sector;
            for (usize i = 0; i < sector; ++i)
            {
                out[s * sector + i] = source[i];
            }
        }
        return Status::success();
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        if (in.size() % sector || first * sector + in.size() > base_.size())
        {
            return Status::fault("overlay write");
        }
        for (usize s = 0; s < in.size() / sector; ++s)
        {
            auto slot = find(static_cast<u32>(first + s));
            if (slot == count_)
            {
                if (count_ == sectors_.size())
                {
                    return Status::fault("overlay capacity");
                }
                sectors_[count_++] = static_cast<u32>(first + s);
            }
            for (usize i = 0; i < sector; ++i)
            {
                data_[slot * sector + i] = in[s * sector + i];
            }
        }
        return Status::success();
    }

    Status flush() override
    {
        return Status::success();
    }

private:
    [[nodiscard]] usize find(u32 number) const
    {
        for (usize i = 0; i < count_; ++i)
        {
            if (sectors_[i] == number)
            {
                return i;
            }
        }
        return count_;
    }

    std::span<const std::byte> base_;
    std::span<u32> sectors_;
    std::span<std::byte> data_;
    usize count_{};
};

inline FixedString<fs::max_path_segment> name_of(usize index)
{
    FixedString<fs::max_path_segment> name;
    static_cast<void>(name.assign("name-"));
    const char digits[] = {static_cast<char>('0' + index / 10), static_cast<char>('0' + index % 10), 0};
    static_cast<void>(name.append(std::string_view(digits, 2)));
    // Varying lengths spread records across the leaves.
    for (usize i = 0; i < index % 13; ++i)
    {
        static_cast<void>(name.append(static_cast<char>('a' + (index + i) % 26)));
    }
    return name;
}

inline std::span<const std::byte> text(std::string_view value)
{
    return {reinterpret_cast<const std::byte*>(value.data()), value.size()};
}

// Retained handles so the bounded node cache never pins names.
struct Held
{
    fs::Node* node{};
    Held() = default;

    explicit Held(fs::Node* value)
        : node(value)
    {
    }

    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;

    ~Held()
    {
        reset();
    }

    void reset()
    {
        if (node)
        {
            static_cast<void>(node->release());
        }
        node = nullptr;
    }

    void take(Held& other)
    {
        reset();
        node = other.node;
        other.node = nullptr;
    }
};

inline Status find(fs::Node& parent, std::string_view name, Held& out)
{
    auto result = parent.lookup_child_retained(name);
    if (!result)
    {
        return result.status();
    }
    out.reset();
    out.node = result.value();
    return Status::success();
}

inline Status make(fs::Node& parent, std::string_view name, fs::NodeType type, Held& out)
{
    auto result = parent.create_child_retained(name, {type, type == fs::NodeType::directory ? 0755u : 0644u, 0, 0});
    if (!result)
    {
        return result.status();
    }
    out.reset();
    out.node = result.value();
    return Status::success();
}

inline constexpr usize step_count = 1 + names + 13 + 6 + (names + 2) / 3 + 3;

// One VFS operation (one transaction) per step.
inline Status run_step(fs::Ext4FileSystem& filesystem, usize step, Held& open)
{
    auto& root = *filesystem.root();
    Held d, a, scratch;
    if (step == 0)
    {
        return make(root, "d", fs::NodeType::directory, d);
    }
    if (auto status = find(root, "d", d); !status)
    {
        return status;
    }
    if (step <= names)
    {
        return make(*d.node, name_of(step - 1).view(), fs::NodeType::regular, scratch);
    }
    step -= names + 1;
    std::array<std::byte, 2 * block> payload{};
    for (usize i = 0; i < payload.size(); ++i)
    {
        payload[i] = std::byte(static_cast<u8>('A' + i % 23));
    }
    switch (step)
    {
        case 0:
            return make(root, "a", fs::NodeType::regular, a);
        case 1:
            if (auto status = find(root, "a", a); !status)
            {
                return status;
            }
            return a.node->write(0, payload);
        case 2:
            if (auto status = find(root, "a", a); !status)
            {
                return status;
            }
            return d.node->link("a-link", *a.node);
        case 3:
            return d.node->create_symlink("fast", "a-link", 0, 0);
        case 4:
        {
            std::array<char, 100> target{};
            for (auto& c : target)
            {
                c = 's';
            }
            return d.node->create_symlink("slow", std::string_view(target.data(), target.size()), 0, 0);
        }
        case 5:
            return root.rename("a", *d.node, "a-moved");
        case 6:
            if (auto status = make(root, "o", fs::NodeType::regular, scratch); !status)
            {
                return status;
            }
            open.take(scratch);
            return Status::success();
        case 7:
            return open.node->write(0, payload);
        case 8:
            return root.remove("o", false);
        case 9:
            return make(root, "e", fs::NodeType::directory, scratch);
        case 10:
            return root.remove("e", true);
        case 11:
            if (auto status = find(*d.node, "a-moved", a); !status)
            {
                return status;
            }
            return a.node->truncate(block + 7);
        case 12:
            if (auto status = find(*d.node, "a-moved", a); !status)
            {
                return status;
            }
            return a.node->write(40 * block, text("far"));
        default:
            break;
    }
    step -= 13;
    if (step < 6)
    {
        if (auto status = find(*d.node, "a-moved", a); !status)
        {
            return status;
        }
        return a.node->write((3 + step * 2) * block, text("sparse"));
    }
    step -= 6;
    if (step < (names + 2) / 3)
    {
        return d.node->remove(name_of(step * 3).view(), false);
    }
    step -= (names + 2) / 3;
    if (step == 0)
    {
        return root.create_symlink("top", "d/a-moved", 0, 0);
    }
    if (step == 1)
    {
        open.reset(); // Closing the unlinked file reclaims it.
        return Status::success();
    }
    if (step == 2)
    {
        return filesystem.sync();
    }
    return Status::invalid_argument("durable workload step");
}

// Order-independent hash of the logical tree: names, types, sizes, links,
// contents. Recursion is bounded by the workload's two directory levels.
inline Status hash_directory(fs::Node& directory, u64& total, usize depth)
{
    if (depth > 3)
    {
        return Status::overflow("durable tree depth");
    }
    for (usize start = 0;;)
    {
        auto page = directory.list_from(start, fs::DirectoryReadIntent::inspection);
        if (!page)
        {
            return page.status();
        }
        for (usize i = 0; i < page.value().count; ++i)
        {
            const auto& entry = page.value().entries[i];
            u64 line = fnv(1469598103934665603ull, entry.name.view());
            line = fnv_u64(line, static_cast<u64>(entry.metadata.type));
            line = fnv_u64(line, entry.metadata.link_count);
            Held child;
            if (auto status = find(directory, entry.name.view(), child); !status)
            {
                return status;
            }
            if (entry.metadata.type == fs::NodeType::directory)
            {
                u64 inner = 0;
                if (auto status = hash_directory(*child.node, inner, depth + 1); !status)
                {
                    return status;
                }
                line = fnv_u64(line, inner);
            }
            else
            {
                const auto size = child.node->metadata().size;
                line = fnv_u64(line, size);
                for (usize at = 0; at < size;)
                {
                    auto chunk = child.node->read(at, fs::max_file_data);
                    if (!chunk || !chunk.value().size)
                    {
                        return chunk ? Status::io_error("durable short read") : chunk.status();
                    }
                    line = fnv(line, std::span<const std::byte>(chunk.value().data.data(), chunk.value().size));
                    at += chunk.value().size;
                }
            }
            total += line * 0x9e3779b97f4a7c15ull + (line >> 29);
        }
        if (page.value().count < page.value().entries.size())
        {
            return Status::success();
        }
        start += page.value().count;
    }
}

inline Result<u64> tree_hash(fs::Ext4FileSystem& filesystem)
{
    u64 total = 0;
    if (auto status = hash_directory(*filesystem.root(), total, 0); !status)
    {
        return status;
    }
    return total;
}

struct Buffers
{
    std::span<std::byte> base;       // fixture_bytes
    std::span<std::byte> working;    // fixture_bytes
    std::span<std::byte> persistent; // fixture_bytes
    std::span<LogDevice::Entry> entries;
    std::span<std::byte> arena;
    std::span<u32> overlay_sectors;
    std::span<std::byte> overlay_data; // overlay_sectors.size() * sector
    std::span<std::byte> filesystem;   // sizeof(fs::Ext4FileSystem), aligned
    memory::MemoryManager* memory{};   // Page-cache write-back; null: written through.
};

// Batches of eight operations, no age trigger (deterministic everywhere).
inline fs::Ext4MountOptions mount_options(const Buffers& buffers)
{
    fs::Ext4MountOptions options{true, fs::Ext4TimestampPolicy::unqualified};
    options.page_memory = buffers.memory;
    options.cache_pages = 64;
    options.batch_operations = 8;
    options.batch_seconds = 0;
    return options;
}

struct Report
{
    usize operations{}, steps{}, recoveries{}, replayed{};
    u64 final_image{}, final_tree{};
    // Where a failure happened: the cut, its policy (0 flushed, 1 issued)
    // and the step range the recovered tree had to match.
    usize cut{}, policy{}, lo{}, hi{};
    u64 commits{}, written_back{};
    bool write_back{};
    usize matched{}; // On a mismatch: the step whose state the recovery equals, else steps + 1.
};

// Placement-constructs the (large) filesystem object in caller storage.
class Scoped
{
public:
    explicit Scoped(std::span<std::byte> storage)
        : fs_(::new (storage.data()) fs::Ext4FileSystem)
    {
    }

    Scoped(const Scoped&) = delete;
    Scoped& operator=(const Scoped&) = delete;

    ~Scoped()
    {
        fs_->~Ext4FileSystem();
    }

    fs::Ext4FileSystem& operator*()
    {
        return *fs_;
    }

    fs::Ext4FileSystem* operator->()
    {
        return fs_;
    }

private:
    fs::Ext4FileSystem* fs_;
};

// `issued_stride` > 1 samples the all-issued cuts (QEMU budgets); every
// flushed cut is always checked.
inline Status run_matrix(const Buffers& buffers, Report& report, usize issued_stride = 1)
{
    if (buffers.filesystem.size() < sizeof(fs::Ext4FileSystem)
        || reinterpret_cast<uptr>(buffers.filesystem.data()) % alignof(fs::Ext4FileSystem))
    {
        return Status::invalid_argument("durable filesystem storage");
    }
    if (auto status = decode(buffers.base); !status)
    {
        return status;
    }
    for (usize i = 0; i < buffers.base.size(); ++i)
    {
        buffers.working[i] = buffers.persistent[i] = buffers.base[i];
    }
    report = {};
    std::array<u64, step_count + 1> states{};
    std::array<usize, step_count + 1> completed{};
    std::array<bool, step_count + 1> settled{}; // Nothing staged or dirty after the step.
    LogDevice log(buffers.working, buffers.entries, buffers.arena);
    {
        Scoped filesystem(buffers.filesystem);
        if (auto status = filesystem->mount(log, mount_options(buffers)); !status)
        {
            return status;
        }
        if (filesystem->durable_report().profile != fs::Ext4WriterProfile::durable)
        {
            return Status::fault("durable fixture did not select the journalled writer");
        }
        Held open;
        for (usize step = 0; step <= step_count; ++step)
        {
            if (step)
            {
                if (auto status = run_step(*filesystem, step - 1, open); !status)
                {
                    return status;
                }
            }
            auto hash = tree_hash(*filesystem);
            if (!hash)
            {
                return hash.status();
            }
            states[step] = hash.value();
            completed[step] = log.count();
            const auto durable = filesystem->durable_report();
            settled[step] = !durable.staged_blocks && !durable.dirty_pages;
#ifdef OK_DURABLE_TRACE
            std::printf(
                "step %zu staged=%u dirty=%u commits=%llu log=%zu hash=%016llx\n",
                step,
                durable.staged_blocks,
                durable.dirty_pages,
                static_cast<unsigned long long>(durable.commits),
                log.count(),
                static_cast<unsigned long long>(states[step])
            );
#endif
        }
        report.final_tree = states[step_count];
        const auto durable = filesystem->durable_report();
        report.commits = durable.commits;
        report.written_back = durable.written_back_pages;
        report.write_back = durable.write_back;
    }
    report.operations = log.count();
    report.steps = step_count;
    report.final_image = image_hash(buffers.working);
    // Cuts: after every flush (nothing volatile survives) and after every
    // write (every issued write survives).
    usize applied = 0; // log entries folded into `persistent`
    usize last_flush = 0;
    for (usize cut = 0; cut <= log.count(); ++cut)
    {
        if (cut && !log.entry(cut - 1).bytes)
        {
            last_flush = cut;
        }
        while (applied < last_flush)
        {
            const auto& e = log.entry(applied++);
            const auto data = log.payload(e);
            for (usize i = 0; i < data.size(); ++i)
            {
                buffers.persistent[e.sector * sector + i] = data[i];
            }
        }
        const bool flushed_cut = last_flush == cut;
        for (int policy = 0; policy < 2; ++policy)
        {
            // policy 0: only flushed writes; 1: everything issued.
            if (policy == 0 && !flushed_cut)
            {
                continue;
            }
            if (policy == 1 && (flushed_cut || cut % issued_stride))
            {
                continue;
            }
            OverlayDevice view(buffers.persistent, buffers.overlay_sectors, buffers.overlay_data);
            if (policy == 1)
            {
                for (usize i = last_flush; i < cut; ++i)
                {
                    if (const auto& e = log.entry(i); e.bytes)
                    {
                        if (auto status = view.write_blocks(e.sector, log.payload(e)); !status)
                        {
                            return status;
                        }
                    }
                }
            }
            usize lo = 0, hi = 0;
            for (usize s = 0; s <= step_count; ++s)
            {
                if (completed[s] <= last_flush && settled[s])
                {
                    lo = s;
                }
                if (s == 0 || completed[s - 1] < cut)
                {
                    hi = s;
                }
            }
            report.cut = cut;
            report.policy = static_cast<usize>(policy);
            report.lo = lo;
            report.hi = hi;
            Scoped filesystem(buffers.filesystem);
            if (auto status = filesystem->mount(view, mount_options(buffers)); !status)
            {
                return status;
            }
            report.replayed += filesystem->durable_report().replayed_transactions;
            auto hash = tree_hash(*filesystem);
            if (!hash)
            {
                return hash.status();
            }
            bool matched = false;
            for (usize s = lo; s <= hi && !matched; ++s)
            {
                matched = states[s] == hash.value();
            }
            if (!matched)
            {
                report.matched = step_count + 1;
                for (usize s = 0; s <= step_count; ++s)
                {
                    if (states[s] == hash.value())
                    {
                        report.matched = s;
                    }
                }
                return Status::fault("durable recovery matched no step boundary");
            }
            ++report.recoveries;
        }
    }
    return Status::success();
}

} // namespace ok::testing::ext4_durable
