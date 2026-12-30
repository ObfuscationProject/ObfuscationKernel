// Hosted tests for the durable (journalled) ext4 profile: Linux-made images,
// the JBD2 ordered-mode writer, recovery, extent tree growth, htree
// directories, symlinks and metadata_csum. scripts/test_ext4_durable.py runs
// the modes below against mke2fs images and checks every result with e2fsck
// and debugfs. These are model tests on the host: no guest, no hardware.
//
//   ext4-durable-test IMAGE write         mutate, sync, keep the image
//   ext4-durable-test IMAGE verify        read back everything `write` made
//   ext4-durable-test IMAGE profile       print the mount's durable report
//   ext4-durable-test IMAGE replay        mount (replaying), sync, report
//   ext4-durable-test IMAGE reject        mount must fail without writing
//   ext4-durable-test IMAGE crash OUTDIR  power-cut matrix with e2fsck
//   ext4-durable-test IMAGE automatic     compare batch traces and inject faults

#include "../../src/fs/mapped_file.hpp"
#include "../../src/fs/path_metrics.hpp"
#include "../../src/fs/split_sync.hpp"
#include "ext4_realtime_model.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/memory/physical_map.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                                          \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)
#define CHECK_OK(expr)                                                                                                 \
    do                                                                                                                 \
    {                                                                                                                  \
        auto status_ = (expr);                                                                                         \
        if (!status_)                                                                                                  \
        {                                                                                                              \
            auto message_ = status_.message();                                                                         \
            std::fprintf(                                                                                              \
                stderr,                                                                                                \
                "FAIL %s:%d: %s: %.*s\n",                                                                              \
                __FILE__,                                                                                              \
                __LINE__,                                                                                              \
                #expr,                                                                                                 \
                int(message_.size()),                                                                                  \
                message_.data()                                                                                        \
            );                                                                                                         \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

using namespace ok;

namespace
{

// OK_EXT4_MODE selects the durable writer's commit and data policy:
//   batched   (default) batches of 32 operations, file data through the page cache
//   nocache   batches of 32 operations, file data written through
//   per-op    one transaction per operation, written through (the WT2.4 baseline)
std::string mode_name()
{
    const char* value = std::getenv("OK_EXT4_MODE");
    return value ? value : "batched";
}

// Host-backed RAM in the boot form, so cached frames are writable bytes.
memory::MemoryManager& host_memory()
{
    alignas(4096) static std::array<std::byte, 3072 * 4096> ram{};
    static memory::MemoryManager manager;
    static bool ready = false;
    if (!ready)
    {
        memory::PhysicalMemoryMap map;
        CHECK(map.add(
                     {reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable},
                     memory::MapSource::fdt
        )
                  .ok());
        CHECK(map.normalize(4096).ok());
        CHECK(manager.initialize(map, 4096) && manager.initialize_objects());
        ready = true;
    }
    return manager;
}

fs::Ext4MountOptions options(bool writable)
{
    fs::Ext4MountOptions result{writable, fs::Ext4TimestampPolicy::unqualified};
    const auto mode = mode_name();
    CHECK(mode == "batched" || mode == "nocache" || mode == "per-op");
    result.batch_operations = mode == "per-op" ? 1 : 32;
    if (mode == "batched")
    {
        result.page_memory = &host_memory();
        result.cache_pages = 256;
    }
    return result;
}

std::vector<std::byte> load(const char* path)
{
    std::FILE* file = std::fopen(path, "rb");
    CHECK(file);
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    std::vector<std::byte> bytes(static_cast<usize>(size));
    CHECK(std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size());
    std::fclose(file);
    return bytes;
}

void save(const char* path, const std::vector<std::byte>& bytes)
{
    std::FILE* file = std::fopen(path, "wb");
    CHECK(file);
    CHECK(std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
    std::fclose(file);
}

// A memory disk that records every write and flush, so a run can be cut at
// any device operation and the surviving image reconstructed.
class RecordingDevice : public driver::BlockDevice
{
public:
    struct Operation
    {
        bool flush{};
        u64 sector{};
        std::vector<std::byte> data{};
    };

    explicit RecordingDevice(std::vector<std::byte> image, bool record = false)
        : image_(std::move(image))
        , record_(record)
    {
    }

    driver::BlockGeometry geometry() const override
    {
        return {image_.size() / 512, 512, writable_};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        if (fail_reads_ || out.size() % 512 || first * 512 + out.size() > image_.size())
        {
            return Status::fault("read");
        }
        ++reads_;
        std::memcpy(out.data(), image_.data() + first * 512, out.size());
        return Status::success();
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        if (writes_ == fail_at_ || !writable_ || in.size() % 512 || first * 512 + in.size() > image_.size())
        {
            return Status::fault("write");
        }
        std::memcpy(image_.data() + first * 512, in.data(), in.size());
        ++writes_;
        if (record_)
        {
            log_.push_back({false, first, std::vector<std::byte>(in.begin(), in.end())});
        }
        return Status::success();
    }

    Status flush() override
    {
        ++flushes_;
        if (record_)
        {
            log_.push_back({true, 0, {}});
        }
        return Status::success();
    }

    std::vector<std::byte>& image()
    {
        return image_;
    }

    const std::vector<Operation>& log() const
    {
        return log_;
    }

    usize reads() const
    {
        return reads_;
    }

    usize writes() const
    {
        return writes_;
    }

    usize flushes() const
    {
        return flushes_;
    }

    void fail_write_after(usize successful)
    {
        fail_at_ = writes_ + successful;
    }

    void set_writable(bool value)
    {
        writable_ = value;
    }

private:
    std::vector<std::byte> image_;
    std::vector<Operation> log_;
    bool record_{};
    bool writable_{true};
    bool fail_reads_{};
    usize reads_{}, writes_{}, flushes_{};
    usize fail_at_{~usize{0}};
};

class DelayedDisk final
    : public RecordingDevice
    , public driver::BlockSubmission
{
public:
    using RecordingDevice::RecordingDevice;
    std::vector<u64> trace;
    usize fault{}, submitted{};
    bool pending{}, delay{};
    std::span<const driver::BlockWrite> batch{};

    driver::BlockDevice& device() override
    {
        return *this;
    }

    bool record(u64 op)
    {
        CHECK(!pending);
        trace.push_back(op);
        return trace.size() == fault;
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        return record(first) ? Status::io_error("read fault") : RecordingDevice::read_blocks(first, out);
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        return record(first | (u64{1} << 63)) ? Status::io_error("write fault")
                                              : RecordingDevice::write_blocks(first, in);
    }

    Status flush() override
    {
        return record(~u64{0}) ? Status::io_error("flush fault") : RecordingDevice::flush();
    }

    Status submit_writes(std::span<const driver::BlockWrite> writes) override
    {
        CHECK(!pending);
        batch = writes;
        pending = delay = true;
        submitted += writes.empty() ? 1 : writes.size();
        return {};
    }

    Status submit_flush() override
    {
        return submit_writes({});
    }

    Result<bool> poll() override
    {
        CHECK(pending);
        if (std::exchange(delay, false))
        {
            return false;
        }
        pending = false;
        auto writes = std::exchange(batch, {});
        if (writes.empty())
        {
            if (auto status = flush(); !status)
            {
                return status;
            }
        }
        for (const auto& write : writes)
        {
            if (auto status = write_blocks(write.first_block, write.bytes); !status)
            {
                return status;
            }
        }
        return true;
    }
};

std::span<const std::byte> bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

std::string pattern(usize size, u32 seed)
{
    std::string out(size, '\0');
    u32 x = seed * 2654435761u + 1;
    for (auto& c : out)
    {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        c = static_cast<char>('a' + x % 26);
    }
    return out;
}

// Node lookups are retained and released so the bounded node cache never
// pins thousands of names.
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

    Held(Held&& other) noexcept
        : node(other.node)
    {
        other.node = nullptr;
    }

    Held& operator=(Held&& other) noexcept
    {
        std::swap(node, other.node);
        return *this;
    }

    ~Held()
    {
        if (node)
        {
            static_cast<void>(node->release());
        }
    }

    fs::Node* operator->() const
    {
        return node;
    }

    explicit operator bool() const
    {
        return node != nullptr;
    }
};

Held find(fs::Node& parent, std::string_view name)
{
    auto result = parent.lookup_child_retained(name);
    return Held(result ? result.value() : nullptr);
}

Held make(fs::Node& parent, std::string_view name, fs::NodeType type = fs::NodeType::regular)
{
    auto result =
        parent.create_child_retained(name, {type, type == fs::NodeType::directory ? 0755u : 0644u, 1000, 1000});
    if (!result)
    {
        auto message = result.status().message();
        std::fprintf(stderr, "create %.*s: %.*s\n", int(name.size()), name.data(), int(message.size()), message.data());
    }
    CHECK(result);
    return Held(result.value());
}

Status captured_write(fs::Node& node, usize offset, std::string_view input, usize& waits)
{
    fs::SyncTicket ticket{};
    {
        const fs::SyncScope scope(&node, ticket);
        const auto result = node.write_some(offset, bytes(input), false);
        if (!ticket.mount)
        {
            CHECK(!result || result.value() == input.size());
            return result.status();
        }
        CHECK(!result && result.status().code() == StatusCode::would_block && ticket.accepted == input.size());
    }
    while (ticket.mount)
    {
        CHECK(ticket.waiting && ++waits < 512);
        const auto status = ticket.poll();
        if (!ticket.mount)
        {
            return status;
        }
        CHECK(status.code() == StatusCode::would_block);
    }
    return Status::fault();
}

void recovery_reads(const std::vector<std::byte>& image)
{
    DelayedDisk reference(image);
    {
        fs::Ext4FileSystem volume;
        CHECK_OK(volume.mount(reference, options(true)));
        CHECK(volume.durable_report().replayed_transactions == 2);
    }
    // The superblock is also a payload. Only the final write clears recovery.
    const u64 super_write = (u64{1} << 63) | 2;
    CHECK(std::count(reference.trace.begin(), reference.trace.end(), super_write) == 2);
    const auto end = std::find(reference.trace.rbegin(), reference.trace.rend(), super_write).base();
    std::vector<usize> faults;
    for (usize i = 0; i < usize(end - reference.trace.begin()); ++i)
    {
        const auto op = reference.trace[i];
        if (!(op >> 63))
        {
            faults.push_back(i + 1);
        }
    }
    CHECK(faults.size() > 10);
    std::shuffle(faults.begin(), faults.end(), std::mt19937(0x47306));
    for (auto fault : faults)
    {
        DelayedDisk disk(image);
        disk.fault = fault;
        {
            fs::Ext4FileSystem failed;
            CHECK(!failed.mount(disk, options(true)));
            CHECK(disk.trace.size() == fault);
            CHECK((std::to_integer<u8>(disk.image()[1024 + 96]) & 4) != 0);
        }
        fs::Ext4FileSystem retry;
        CHECK_OK(retry.mount(disk, options(true)));
        CHECK(retry.durable_report().replayed_transactions == 2);
        CHECK(disk.image() == reference.image());
    }
}

void reuse(const std::vector<std::byte>& image)
{
    RecordingDevice disk(image);
    fs::Ext4FileSystem volume;
    CHECK_OK(volume.mount(disk, options(true)));
    auto& root = *volume.root();
    std::mt19937 rng(0x746f6d62);
    for (usize round = 0; round < 16; ++round)
    {
        auto old = make(root, "reuse");
        const auto ino = old->metadata().attributes.inode;
        auto* borrowed = root.lookup("reuse");
        CHECK(borrowed == old.node);
        CHECK_OK(root.remove("reuse", false));
        old = {};
        auto live = make(root, "reuse");
        CHECK(live.node != borrowed && live->metadata().attributes.inode == ino);
        const auto data = pattern(4096, rng());
        CHECK_OK(live->write(0, bytes(data)));
        CHECK_OK(live->sync());
        const usize keep = round ? rng() % 4096 : 0;
        if (rng() & 1)
        {
            CHECK_OK(root.remove("reuse", false));
        }
        CHECK_OK(live->truncate(keep));
        CHECK_OK(live->truncate(4096));
        auto chunk = live->read(keep, 1);
        CHECK(chunk && chunk.value().size == 1 && chunk.value().data[0] == std::byte{});
        if (live->metadata().link_count)
        {
            CHECK_OK(root.remove("reuse", false));
        }
    }
}

void short_mapping(const std::vector<std::byte>& image, bool fits)
{
    RecordingDevice disk(image);
    fs::Ext4FileSystem volume;
    CHECK_OK(volume.mount(disk, options(true)));
    auto file = find(*volume.root(), "mapped");
    CHECK(file && bool(file->page_cache()) == fits);
    CHECK(volume.durable_report().write_back == fits);
    if (fits)
    {
        CHECK_OK(fs::mapped::provider->check_write(*file.node, 0, 4096));
    }
    CHECK_OK(file->write(0, bytes("X")));
    CHECK_OK(file->sync());
    auto data = file->read(0, 1);
    CHECK(data && data.value().data[0] == std::byte{'X'});
}

void prefix_faults(const std::vector<std::byte>& image, bool pressure)
{
    RecordingDevice setup(image);
    {
        fs::Ext4FileSystem volume;
        CHECK_OK(volume.mount(setup, options(true)));
        auto file = make(*volume.root(), "prefix");
        CHECK_OK(file->write(0, bytes(pattern(8192, 12))));
        CHECK_OK(file->sync());
    }
    const auto run = [&](usize fault, bool split)
    {
        DelayedDisk disk(setup.image());
        fs::Ext4FileSystem volume;
        auto config = options(true);
        // With a short ring the second reservation forces the same boundary.
        config.cache_pages = pressure ? 256 : 1;
        config.batch_operations = 1;
        config.submission = split ? &disk : nullptr;
        CHECK_OK(volume.mount(disk, config));
        auto file = find(*volume.root(), "prefix");
        CHECK(file);
        disk.trace.clear();
        disk.fault = fault;
        const auto before = volume.durable_report().commits;
        usize offset = 4095;
        fs::SyncTicket ticket{};
        auto count = [&]
        {
            const fs::SyncScope scope(file.node, ticket);
            return file->write_some(offset, bytes("XY"), false);
        }();
        if (ticket.mount)
        {
            CHECK(count.status().code() == StatusCode::would_block);
            CHECK_OK(ticket.poll(true));
            count = ticket.accepted;
        }
        if (fault)
        {
            CHECK(volume.durable_report().commits == before + 1);
            CHECK(count && count.value() == 1);
            CHECK(!file->sync());
        }
        else
        {
            CHECK(count && count.value() == 2 && volume.durable_report().commits == before + 2);
        }
        return disk.trace;
    };
    for (bool split : {false, true})
    {
        const auto trace = run(0, split);
        usize flushes = 0;
        for (usize k = 0; k < trace.size(); ++k)
        {
            // The first read after the first home barrier fills the second page.
            if (flushes == 4 && !(trace[k] >> 63))
            {
                run(k + 1, split);
                break;
            }
            flushes += trace[k] == ~u64{0};
        }
        CHECK(flushes == 4 && trace.back() == ~u64{0});
        run(trace.size(), split);
    }
}

void late_mutation(const std::vector<std::byte>& image)
{
    std::mt19937 rng(0x7469636b);
    for (usize i = 0; i < 8; ++i)
    {
        DelayedDisk disk(image);
        fs::Ext4FileSystem volume;
        auto config = options(true);
        config.submission = &disk;
        config.batch_operations = 1;
        CHECK_OK(volume.mount(disk, config));
        auto file = make(*volume.root(), "late");
        CHECK_OK(file->write(0, bytes(pattern(4096, 45))));
        fs::SyncTicket owner{}, peer{};
        const auto size = i ? rng() % 4096 : 0;
        {
            const fs::SyncScope scope(file.node, owner);
            CHECK(file->truncate(size).code() == StatusCode::would_block);
        }
        {
            const fs::SyncScope scope(file.node, peer);
            CHECK(file->sync().code() == StatusCode::would_block);
        }
        CHECK(peer.retry && !owner.retry && owner.serial == peer.serial);
        auto joiner = peer;
        for (auto polls = rng() % 3; polls; --polls)
        {
            CHECK(peer.poll().code() == StatusCode::would_block);
        }
        CHECK_OK(peer.poll(true));
        CHECK(file->metadata().size == size);
        disk.fail_write_after(0);
        CHECK(file->chmod(0600).code() == StatusCode::io_error);
        CHECK_OK(owner.poll(rng() & 1));
        CHECK(joiner.poll().code() == StatusCode::io_error);
        CHECK(!file->sync());
    }
}

void bounded(const char* path)
{
    for (bool stat : {true, false})
    {
        RecordingDevice disk(load(path));
        fs::Ext4FileSystem volume;
        CHECK_OK(volume.mount(disk, options(true)));
        auto file = find(*volume.root(), "dense");
        CHECK(file && file->metadata().size == 100 * 1024 * 1024);
        CHECK(file->metadata().blocks == 100 * 2048);
        const auto before = volume.durable_report().commits;
        fs::SyncTicket owner{};
        {
            const fs::SyncScope scope(file.node, owner);
            CHECK(file->truncate(0).code() == StatusCode::would_block);
        }
        CHECK(owner.mount && !owner.waiting && volume.durable_report().commits == before + 1);
        if (stat)
        {
            // A plain caller drains the generation but has nowhere to yield.
            CHECK(volume.root()->query_metadata());
            const auto helped = volume.durable_report().commits - before - 1;
            std::printf("100 MiB truncate: commits in stat = %llu\n", static_cast<unsigned long long>(helped));
            CHECK(helped <= 1);
            CHECK_OK(owner.poll());
        }
        else
        {
            // Each 4096-block walk ends at a home barrier, even on a synchronous disk.
            for (usize step = 2; step <= 7; ++step)
            {
                CHECK(owner.mount && !owner.waiting);
                CHECK(owner.poll().code() == (step == 7 ? StatusCode::ok : StatusCode::would_block));
                CHECK(volume.durable_report().commits == before + step);
            }
        }
        CHECK(!owner.mount && !file->metadata().blocks && !file->metadata().size);
        CHECK_OK(volume.sync());
        if (!stat)
        {
            save(path, disk.image());
        }
    }
}

void handoff(const std::vector<std::byte>& image)
{
    DelayedDisk disk(image);
    fs::Ext4FileSystem volume;
    auto config = options(true);
    config.batch_operations = 1;
    config.submission = &disk;
    CHECK_OK(volume.mount(disk, config));
    auto file = make(*volume.root(), "handoff");
    fs::SyncTicket owner{}, waiter{};
    {
        const fs::SyncScope scope(file.node, owner);
        usize offset{};
        CHECK(file->write_some(offset, bytes("X"), false).status().code() == StatusCode::would_block);
    }
    // A parked checkpoint owns its writes, but clean pages can fund an allocation.
    auto& frames = host_memory().frames();
    memory::ChargeAccount account;
    auto reclaimed = frames.allocate(account, frames.free_frames());
    CHECK(reclaimed && frames.release(reclaimed.value(), account));
    static usize leaves{};
    waiter.joins = fs::SyncTicket::join_limit;
    smp::detail::hosted_gate_leaving = [](smp::LockRank rank) { leaves += rank == smp::LockRank::fs_provider; };
    {
        const fs::SyncScope scope(file.node, waiter);
        CHECK(file->query_metadata());
    }
    smp::detail::hosted_gate_leaving = nullptr;
    CHECK(leaves == 1 && !waiter.mount && !disk.pending);
    CHECK_OK(owner.poll());
}

void automatic(const std::vector<std::byte>& image)
{
    const auto run = [](DelayedDisk& disk, bool submit, usize fault, usize pages)
    {
        fs::Ext4FileSystem volume;
        auto config = options(true);
        config.batch_operations = static_cast<u32>(pages);
        config.submission = submit ? &disk : nullptr;
        CHECK_OK(volume.mount(disk, config));
        auto file = make(*volume.root(), "growth");
        CHECK_OK(file->sync());
        const auto before = volume.durable_report();
        disk.trace.clear();
        disk.fault = fault;
        usize waits{};
        Status status{};
        for (usize i = 0; i < pages && status; ++i)
        {
            status = captured_write(*file.node, i * 4096, pattern(4096, u32(i)), waits);
        }
        CHECK(!disk.pending && disk.batch.empty());
        const auto after = volume.durable_report();
        if (fault)
        {
            CHECK(status.code() == StatusCode::io_error && after.commits == before.commits);
            CHECK(!file->sync() && !volume.freeze_clean() && disk.trace.size() == fault);
            return;
        }
        CHECK_OK(status);
        CHECK(after.commits == before.commits + 1 && after.batched_operations == before.batched_operations + pages);
        CHECK(!after.dirty_pages && after.written_back_pages == before.written_back_pages + pages);
        // One ordered write per page, one home batch of four blocks and two barriers.
        CHECK(submit ? waits == pages + 3 && disk.submitted == pages + 6 : !waits && !disk.submitted);
        CHECK(after.cached_pages > pages); // Parking must preserve the clean metadata cache.
        // The home bitmap survives every wait in this single group.
        const auto first = std::find_if(disk.trace.begin(), disk.trace.end(), [](u64 op) { return op >> 63; });
        CHECK(usize(disk.trace.end() - first) >= pages);
        CHECK(std::all_of(first, first + pages, [](u64 op) { return op != ~u64{0} && (op >> 63); }));
    };
    DelayedDisk baseline(image), split(image), single(image);
    run(baseline, false, 0, 32);
    run(split, true, 0, 32);
    CHECK(baseline.trace == split.trace && baseline.image() == split.image());
    run(single, true, 0, 1);
    for (usize i = 1; i <= single.trace.size(); ++i)
    {
        DelayedDisk failed(image);
        run(failed, true, i, 1);
    }
    {
        // A cold overwrite must fill the page before it can close a batch.
        DelayedDisk cold(split.image());
        fs::Ext4FileSystem volume;
        auto config = options(true);
        config.batch_operations = 1;
        config.submission = &cold;
        CHECK_OK(volume.mount(cold, config));
        auto file = find(*volume.root(), "growth");
        CHECK(file && file->query_metadata());
        cold.trace.clear();
        cold.fault = 1; // With a warm inode the first read fills the file page.
        usize waits{};
        CHECK(captured_write(*file.node, 0, "x", waits).code() == StatusCode::io_error);
        CHECK(cold.trace.size() == 1 && !waits && !cold.submitted && !file->sync());
        CHECK(!std::memcmp(cold.image().data() + cold.trace.front() * 512, pattern(4096, 0).data(), 4096));
        cold.fault = 0;
        const auto retry = file->read(0, 4096);
        CHECK(!retry && retry.status().code() == StatusCode::io_error);
        CHECK(cold.trace.size() == 1 && !volume.durable_report().cached_pages);
    }
    std::printf(
        "PASS automatic commit, %zu submitted operations, %zu fault positions\n",
        split.submitted,
        single.trace.size()
    );
}

void write_all(fs::Node& node, usize offset, std::string_view text)
{
    for (usize done = 0; done < text.size();)
    {
        const usize chunk = std::min<usize>(text.size() - done, 4096);
        CHECK_OK(node.write(offset + done, bytes(text.substr(done, chunk))));
        done += chunk;
    }
}

std::string read_all(fs::Node& node)
{
    std::string out;
    const auto size = node.metadata().size;
    while (out.size() < size)
    {
        auto chunk = node.read(out.size(), fs::max_file_data);
        CHECK(chunk && chunk.value().size);
        out.append(reinterpret_cast<const char*>(chunk.value().data.data()), chunk.value().size);
    }
    return out;
}

#include "ext4_queued_io.hpp"

std::vector<std::string> names(fs::Node& directory)
{
    std::vector<std::string> out;
    for (usize start = 0;;)
    {
        auto page = directory.list_from(start, fs::DirectoryReadIntent::inspection);
        CHECK(page);
        for (usize i = 0; i < page.value().count; ++i)
        {
            out.emplace_back(page.value().entries[i].name.view());
        }
        if (page.value().count < page.value().entries.size())
        {
            break;
        }
        start += page.value().count;
    }
    std::sort(out.begin(), out.end());
    return out;
}

#ifdef OK_HOST_PATH_METRICS
#include "ext4_storage_work.hpp"
#endif

u64 fnv(std::string_view text)
{
    u64 hash = 1469598103934665603ull;
    for (const char c : text)
    {
        hash = (hash ^ static_cast<u8>(c)) * 1099511628211ull;
    }
    return hash;
}

// The logical tree: one line per node with type, size, links and contents.
void snapshot(fs::Node& directory, const std::string& path, std::vector<std::string>& out)
{
    for (const auto& name : names(directory))
    {
        auto child = find(directory, name);
        CHECK(child);
        const auto metadata = child->metadata();
        char line[1024];
        if (metadata.type == fs::NodeType::directory)
        {
            std::snprintf(line, sizeof(line), "d %s/%s links=%u", path.c_str(), name.c_str(), metadata.link_count);
            out.emplace_back(line);
            snapshot(*child.node, path + "/" + name, out);
            continue;
        }
        const auto contents = metadata.type == fs::NodeType::socket ? std::string() : read_all(*child.node);
        const char kind = metadata.type == fs::NodeType::symlink  ? 'l'
                          : metadata.type == fs::NodeType::socket ? 's'
                                                                  : 'f';
        std::snprintf(
            line,
            sizeof(line),
            "%c %s/%s size=%llu links=%u hash=%016llx",
            kind,
            path.c_str(),
            name.c_str(),
            static_cast<unsigned long long>(metadata.size),
            metadata.link_count,
            static_cast<unsigned long long>(fnv(contents))
        );
        out.emplace_back(line);
    }
}

std::vector<std::string> tree(fs::Ext4FileSystem& filesystem)
{
    std::vector<std::string> out;
    snapshot(*filesystem.root(), "", out);
    return out;
}

// 1 KiB blocks: enough names for an htree index-node level and for inode
// allocation to spill into uninitialised groups.
usize directory_names = 700;

std::string entry_name(usize index)
{
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "entry-%04zu-%s", index, pattern(index % 17 + 1, u32(index)).c_str());
    return buffer;
}

// Names up to ext4's 255 bytes (EXT4_NAME_LEN).
std::string long_name(usize length, u32 seed)
{
    std::string out = "long-" + std::to_string(length) + "-";
    return out + pattern(length - out.size(), seed);
}

usize long_names = 120;

// tests/linux/ext4_roundtrip_init.c's long_name() for names Linux made.
std::string linux_long_name(usize length, u32 seed)
{
    std::string out = "long-" + std::to_string(length) + "-";
    for (usize i = out.size(); i < length; ++i)
    {
        out += static_cast<char>('a' + (i * 5 + seed * 3) % 26);
    }
    return out;
}

// ---- write / verify ------------------------------------------------------

void workload(fs::Ext4FileSystem& filesystem, u32 block_size)
{
    auto* root = filesystem.root();
    CHECK(root);
    // Plain files: small, multi-block and appended.
    {
        auto small = make(*root, "small.txt");
        write_all(*small.node, 0, "durable ext4 writer\n");
        auto big = make(*root, "big.bin");
        write_all(*big.node, 0, pattern(block_size * 37 + 123, 7));
        write_all(*big.node, block_size * 37 + 123, "tail");
    }
    // Extent tree growth: every other block makes its own extent, beyond the
    // four inline entries and beyond one leaf block.
    {
        auto sparse = make(*root, "sparse.bin");
        const usize extents = (block_size - 12) / 12 * 4 + 40;
        for (usize i = 0; i < extents; ++i)
        {
            write_all(*sparse.node, i * 2 * block_size, pattern(17, u32(i)));
        }
        CHECK(sparse->metadata().size == (extents - 1) * 2 * block_size + 17);
        // A second file shrunk across leaf boundaries afterwards.
        auto shrink = make(*root, "shrink.bin");
        for (usize i = 0; i < extents; ++i)
        {
            write_all(*shrink.node, i * 2 * block_size, pattern(9, u32(i + 1000)));
        }
        CHECK_OK(shrink->truncate((extents / 3) * 2 * block_size + 5));
    }
    // Spill block allocation past the first groups (uninitialised bitmaps).
    {
        auto fill = make(*root, "fill.bin");
        const usize blocks = (block_size == 1024 ? 20u : 6u) * 1024 * 1024 / block_size;
        for (usize i = 0; i < blocks; i += 4)
        {
            write_all(*fill.node, i * block_size, pattern(block_size * 4, u32(i)));
        }
    }
    // htree: enough names for several leaf splits.
    {
        auto many = make(*root, "many", fs::NodeType::directory);
        for (usize i = 0; i < directory_names; ++i)
        {
            auto file = make(*many.node, entry_name(i));
            if (i % 50 == 0)
            {
                write_all(*file.node, 0, entry_name(i));
            }
        }
        // Removals and a rename inside the indexed directory.
        for (usize i = 0; i < directory_names; i += 7)
        {
            CHECK_OK(many->remove(entry_name(i), false));
        }
        CHECK_OK(many->rename(entry_name(1), *many.node, "renamed-inside-htree"));
        auto nested = make(*many.node, "nested", fs::NodeType::directory);
        CHECK_OK(nested->create_symlink("up", "../entry-0002", 0, 0));
        CHECK_OK(many->create_symlink("fast-link", "small.txt", 0, 0));
        CHECK_OK(many->create_symlink("block-link", std::string(block_size - 1, 'L'), 0, 0));
    }
    // Symlinks, hard links, rename with replacement, unlink, rmdir.
    {
        CHECK_OK(root->create_symlink("fast", "small.txt", 0, 0));
        CHECK_OK(root->create_symlink("slow", std::string(300, 's'), 0, 0));
        auto small = find(*root, "small.txt");
        CHECK(small);
        CHECK_OK(root->link("small-alias", *small.node));
        auto victim = make(*root, "victim.txt");
        write_all(*victim.node, 0, "replaced");
        auto source = make(*root, "source.txt");
        write_all(*source.node, 0, "replacement");
        CHECK_OK(root->rename("source.txt", *root, "victim.txt"));
        auto dir = make(*root, "gone", fs::NodeType::directory);
        CHECK_OK(root->remove("gone", true));
        auto moved = make(*root, "moved", fs::NodeType::directory);
        auto many = find(*root, "many");
        CHECK_OK(root->rename("moved", *many.node, "moved-here"));
    }
    // Long names: up to 255 bytes, an indexed directory of 200-byte names,
    // a rename and a hard link between long names, and socket inodes.
    {
        auto names_dir = make(*root, "names", fs::NodeType::directory);
        for (const usize length : {32u, 64u, 128u, 200u, 255u})
        {
            write_all(*make(*names_dir.node, long_name(length, 1)).node, 0, long_name(length, 2));
        }
        CHECK(!names_dir->create_child_retained(std::string(256, 'n'), {fs::NodeType::regular, 0644u, 0, 0}));
        auto nested = make(*names_dir.node, long_name(240, 3), fs::NodeType::directory);
        write_all(*make(*nested.node, long_name(250, 4)).node, 0, "nested long name");
        CHECK_OK(names_dir->rename(long_name(128, 1), *names_dir.node, long_name(180, 5)));
        auto linked = find(*names_dir.node, long_name(200, 1));
        CHECK(linked);
        CHECK_OK(names_dir->link(long_name(230, 6), *linked.node));
        CHECK_OK(names_dir->remove(long_name(64, 1), false));
        auto sock = make(*names_dir.node, "sock", fs::NodeType::socket);
        CHECK(sock->metadata().type == fs::NodeType::socket && sock->metadata().size == 0);
        make(*names_dir.node, long_name(255, 7), fs::NodeType::socket);
        auto gone = make(*names_dir.node, "sock-gone", fs::NodeType::socket);
        CHECK_OK(names_dir->remove("sock-gone", false));
        auto indexed = make(*names_dir.node, "indexed", fs::NodeType::directory);
        for (usize i = 0; i < long_names; ++i)
        {
            make(*indexed.node, long_name(200, u32(100 + i)));
        }
        for (usize i = 0; i < long_names; i += 5)
        {
            CHECK_OK(indexed->remove(long_name(200, u32(100 + i)), false));
        }
    }
    // An unlinked file that stays open is reclaimed through the orphan list.
    {
        auto open = make(*root, "open-unlinked");
        write_all(*open.node, 0, pattern(block_size * 3, 99));
        CHECK_OK(root->remove("open-unlinked", false));
        CHECK(read_all(*open.node).size() == block_size * 3);
    }
    CHECK_OK(filesystem.sync());
}

void verify(fs::Ext4FileSystem& filesystem, u32 block_size)
{
    auto* root = filesystem.root();
    CHECK(root);
    auto small = find(*root, "small.txt");
    CHECK(small && read_all(*small.node) == "durable ext4 writer\n" && small->metadata().link_count == 2);
    auto big = find(*root, "big.bin");
    CHECK(big && read_all(*big.node) == pattern(block_size * 37 + 123, 7) + "tail");
    const usize extents = (block_size - 12) / 12 * 4 + 40;
    auto sparse = find(*root, "sparse.bin");
    CHECK(sparse);
    const auto contents = read_all(*sparse.node);
    for (usize i = 0; i < extents; ++i)
    {
        CHECK(contents.substr(i * 2 * block_size, 17) == pattern(17, u32(i)));
        if (i + 1 < extents)
        {
            CHECK(
                contents.substr(i * 2 * block_size + 17, 2 * block_size - 17) == std::string(2 * block_size - 17, '\0')
            );
        }
    }
    auto fill = find(*root, "fill.bin");
    CHECK(fill);
    {
        const usize blocks = (block_size == 1024 ? 20u : 6u) * 1024 * 1024 / block_size;
        CHECK(fill->metadata().size == blocks * block_size);
        for (usize i = 0; i < blocks; i += 4 * 97)
        {
            auto chunk = fill->read(i * block_size, block_size);
            CHECK(
                chunk
                && std::string_view(reinterpret_cast<const char*>(chunk.value().data.data()), block_size)
                       == pattern(block_size * 4, u32(i)).substr(0, block_size)
            );
        }
    }
    auto shrink = find(*root, "shrink.bin");
    CHECK(shrink && shrink->metadata().size == (extents / 3) * 2 * block_size + 5);
    const auto shrunk = read_all(*shrink.node);
    CHECK(shrunk.substr((extents / 3) * 2 * block_size, 5) == pattern(9, u32(extents / 3 + 1000)).substr(0, 5));
    CHECK(shrunk.substr(((extents / 3) - 1) * 2 * block_size, 9) == pattern(9, u32(extents / 3 - 1 + 1000)));
    auto many = find(*root, "many");
    CHECK(many);
    const auto listed = names(*many.node);
    usize expected = 0;
    for (usize i = 0; i < directory_names; ++i)
    {
        const auto name = entry_name(i);
        const bool present = i % 7 != 0 && i != 1;
        CHECK(std::binary_search(listed.begin(), listed.end(), name) == present);
        expected += present;
        if (present && i % 50 == 0)
        {
            auto file = find(*many.node, name);
            CHECK(file && read_all(*file.node) == name);
        }
        else if (present && i % 97 == 3)
        {
            CHECK(find(*many.node, name));
        }
    }
    CHECK(listed.size() == expected + 5);
    CHECK(find(*many.node, "renamed-inside-htree") && find(*many.node, "moved-here"));
    auto nested = find(*many.node, "nested");
    CHECK(nested);
    auto up = find(*nested.node, "up");
    CHECK(up && read_all(*up.node) == "../entry-0002");
    auto fast_link = find(*many.node, "fast-link");
    CHECK(fast_link && read_all(*fast_link.node) == "small.txt");
    auto block_link = find(*many.node, "block-link");
    CHECK(block_link && read_all(*block_link.node) == std::string(block_size - 1, 'L'));
    auto fast = find(*root, "fast");
    CHECK(fast && fast->metadata().type == fs::NodeType::symlink && read_all(*fast.node) == "small.txt");
    auto slow = find(*root, "slow");
    CHECK(slow && read_all(*slow.node) == std::string(300, 's'));
    auto victim = find(*root, "victim.txt");
    CHECK(victim && read_all(*victim.node) == "replacement");
    CHECK(!find(*root, "source.txt") && !find(*root, "gone") && !find(*root, "moved") && !find(*root, "open-unlinked"));
    auto names_dir = find(*root, "names");
    CHECK(names_dir);
    {
        auto file = find(*names_dir.node, long_name(255, 1));
        CHECK(file && read_all(*file.node) == long_name(255, 2));
        CHECK(!find(*names_dir.node, long_name(64, 1)) && !find(*names_dir.node, long_name(128, 1)));
        auto renamed = find(*names_dir.node, long_name(180, 5));
        CHECK(renamed && read_all(*renamed.node) == long_name(128, 2));
        auto alias = find(*names_dir.node, long_name(230, 6));
        CHECK(alias && alias->metadata().link_count == 2 && read_all(*alias.node) == long_name(200, 2));
        auto nested = find(*names_dir.node, long_name(240, 3));
        CHECK(nested);
        auto inner = find(*nested.node, long_name(250, 4));
        CHECK(inner && read_all(*inner.node) == "nested long name");
        auto sock = find(*names_dir.node, "sock");
        CHECK(sock && sock->metadata().type == fs::NodeType::socket && sock->metadata().size == 0);
        auto long_sock = find(*names_dir.node, long_name(255, 7));
        CHECK(long_sock && long_sock->metadata().type == fs::NodeType::socket);
        CHECK(!find(*names_dir.node, "sock-gone"));
        auto indexed = find(*names_dir.node, "indexed");
        CHECK(indexed);
        const auto listed = names(*indexed.node);
        CHECK(listed.size() == long_names - (long_names + 4) / 5);
        for (usize i = 0; i < long_names; ++i)
        {
            CHECK(std::binary_search(listed.begin(), listed.end(), long_name(200, u32(100 + i))) == (i % 5 != 0));
        }
    }
}

void interrupted_replacement_recovery(const std::vector<std::byte>& image)
{
    RecordingDevice disk(image);
    // Retire the log and clear needs_recovery, then fail the first cleanup write.
    disk.fail_write_after(2);
    {
        auto failed = std::make_unique<fs::Ext4FileSystem>();
        CHECK(failed->mount(disk, options(true)).code() == StatusCode::io_error);
        CHECK(!failed->root() && disk.writes() == 2 && disk.flushes() >= 2);
    }
    RecordingDevice retry(std::move(disk.image()));
    CHECK(!(std::to_integer<u8>(retry.image()[1024 + 96]) & 4));
    {
        auto readonly = std::make_unique<fs::Ext4FileSystem>();
        CHECK(readonly->mount(retry, options(false)).code() == StatusCode::denied);
        CHECK(!readonly->root() && !retry.writes());
    }
    auto resumed = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(resumed->mount(retry, options(true)));
    CHECK(resumed->durable_report().reclaimed_orphans == 1);
    auto logs = find(*resumed->root(), "logs");
    CHECK(logs && !find(*logs.node, "next"));
    auto current = find(*logs.node, "current");
    CHECK(current && read_all(*current.node) == "new contents");
    CHECK_OK(resumed->sync());
    RecordingDevice clean(retry.image());
    auto readonly = std::make_unique<fs::Ext4FileSystem>();
    CHECK_OK(readonly->mount(clean, options(false)));
    CHECK(!clean.writes());
}

void synced_replacement(const char* path)
{
    DelayedDisk disk(load(path), true);
    fs::Ext4FileSystem volume;
    auto config = options(true);
    config.submission = &disk;
    CHECK_OK(volume.mount(disk, config));
    auto dir = make(*volume.root(), "logs", fs::NodeType::directory);
    auto old = make(*dir.node, "current");
    auto next = make(*dir.node, "next");
    write_all(*old.node, 0, "old contents");
    write_all(*next.node, 0, "new contents");

    // The rename has to finish the writer's checkpoint before checking both entries.
    fs::SyncTicket ticket{};
    {
        const fs::SyncScope scope(next.node, ticket);
        CHECK(next->sync().code() == StatusCode::would_block && disk.pending);
    }
    const fs::ResolveContext context{};
    auto moved = dir->rename_checked("next", *dir.node, "current", {*next.node, old.node, context, context});
    CHECK(moved && moved.value() && !disk.pending);
    CHECK_OK(ticket.poll());
    // A pending directory barrier must not let a stale unlink remove the replacement.
    fs::SyncTicket barrier{};
    {
        const fs::SyncScope scope(dir.node, barrier);
        CHECK(dir->sync_persistent().code() == StatusCode::would_block && disk.pending);
    }
    fs::RemovalCheck stale{*old.node};
    CHECK_OK(dir->remove_checked("current", false, context, &stale));
    CHECK(stale.changed && !disk.pending);
    CHECK_OK(barrier.poll());
    CHECK(!disk.log().empty() && disk.log().back().flush);
    RecordingDevice cut(disk.image());
    save((std::string(path) + ".cut").c_str(), cut.image());
    CHECK(!old->metadata().link_count);
    CHECK(std::to_integer<u8>(cut.image()[1024 + 96]) & 4);
    interrupted_replacement_recovery(cut.image());
    CHECK(read_all(*old.node) == "old contents");
    CHECK(find(*dir.node, "current").node == next.node && !find(*dir.node, "next"));
    {
        fs::Ext4FileSystem readonly;
        CHECK(readonly.mount(cut, options(false)).code() == StatusCode::denied && !cut.writes());
    }
    fs::Ext4FileSystem recovered;
    CHECK_OK(recovered.mount(cut, options(true)));
    CHECK(recovered.durable_report().reclaimed_orphans == 1);
    auto logs = find(*recovered.root(), "logs");
    CHECK(logs && !find(*logs.node, "next"));
    auto current = find(*logs.node, "current");
    CHECK(current && read_all(*current.node) == "new contents");
    CHECK_OK(recovered.sync());
    CHECK_OK(old.node->release());
    old.node = nullptr;
    CHECK_OK(dir->sync_persistent());
    CHECK(!(std::to_integer<u8>(disk.image()[1024 + 96]) & 4));
    save(path, cut.image());
}

void append_batch(const char* path)
{
    DelayedDisk disk(load(path), true);
    fs::Ext4FileSystem filesystem;
    CHECK_OK(filesystem.mount(disk, options(true)));
    auto file = make(*filesystem.root(), "append");
    constexpr usize block = 4096;
    const auto contents = pattern(block, 45);
    usize offset = 0;
    const auto append = [&]()
    {
        CHECK_OK(file->write(offset, bytes(contents)));
        offset += block;
    };
    // Creation and the recovery marker belong to the warm-up batch.
    for (usize i = 0; i < 31; ++i)
    {
        append();
    }
    for (usize batch = 0; batch < 2; ++batch)
    {
        const auto before = filesystem.durable_report();
        CHECK(!before.staged_blocks && !before.dirty_pages && before.commits);
        const usize first = disk.log().size();
        const auto reads = disk.reads(), writes = disk.writes(), flushes = disk.flushes();
        for (usize i = 0; i < 32; ++i)
        {
            append();
        }
        const auto after = filesystem.durable_report();
        CHECK(after.commits == before.commits + 1 && !after.staged_blocks && !after.dirty_pages);
        CHECK(after.written_back_pages == before.written_back_pages + 32);
        std::printf(
            "append 32 blocks: %zu reads, %zu writes, %zu flushes\n",
            disk.reads() - reads,
            disk.writes() - writes,
            disk.flushes() - flushes
        );
        CHECK(disk.reads() - reads == 9);
        CHECK(disk.writes() - writes == 43);
        CHECK(disk.flushes() - flushes == 3);
        for (usize i = first; i < first + 32; ++i)
        {
            const auto& data = disk.log()[i];
            CHECK(data.data.size() == block && !std::memcmp(data.data.data(), contents.data(), block));
            CHECK(
                std::none_of(
                    disk.log().begin() + i + 1,
                    disk.log().end(),
                    [&](const auto& op) { return op.sector == data.sector; }
                )
            );
        }
    }
    auto hole = make(*filesystem.root(), "hole");
    auto stream = make(*filesystem.root(), "stream");
    write_all(*hole.node, 0, pattern(block, 46));
    write_all(*stream.node, 0, contents);
    CHECK_OK(filesystem.sync());
    const auto sector_of_last_append = [&]() -> u64
    {
        for (auto it = disk.log().rbegin(); it != disk.log().rend(); ++it)
        {
            if (it->data.size() == block && !std::memcmp(it->data.data(), contents.data(), block))
            {
                return it->sector;
            }
        }
        return 0;
    };
    const u64 start = sector_of_last_append();
    CHECK(start);
    CHECK_OK(hole->truncate(0));
    CHECK_OK(filesystem.sync());
    write_all(*stream.node, block, contents);
    CHECK_OK(filesystem.sync());
    CHECK(sector_of_last_append() == start + block / 512);
    write_all(*stream.node, 2 * block, "x");
    CHECK_OK(filesystem.sync());
    disk.trace.clear();
    const auto first = disk.log().size();
    const auto reads = disk.reads(), writes = disk.writes(), flushes = disk.flushes();
    usize table_reads{};
    for (usize i = 0; i < 32; ++i)
    {
        auto result = stream->append(bytes("y"));
        CHECK(result && result.value() == 2 * block + 1 + i);
        if (!i)
        {
            // The size lookup supplies write_active's inode. Saving it can reread the table.
            table_reads = disk.reads() - reads;
            CHECK(table_reads <= 2);
        }
        if (i < 31)
        {
            CHECK(disk.trace.size() == table_reads); // Staged inode and cached data until commit.
        }
    }
    std::printf(
        "append 32 bytes: %zu reads, %zu writes, %zu flushes\n",
        disk.reads() - reads,
        disk.writes() - writes,
        disk.flushes() - flushes
    );
    CHECK(disk.writes() - writes == 7);
    CHECK(disk.flushes() - flushes == 4);
    // The home writes end with the inode table, the overwritten page and a flush.
    const auto table = disk.log()[disk.log().size() - 3].sector;
    CHECK(std::all_of(disk.trace.begin(), disk.trace.begin() + table_reads, [=](u64 op) { return op == table; }));
    // Commit reads the journal superblock and the primary superblock's recovery marker.
    const auto journal = disk.log()[first].sector;
    constexpr u64 primary = 1024 / 512;
    CHECK(disk.reads() - reads == table_reads + 2);
    CHECK(std::count(disk.trace.begin(), disk.trace.end(), journal) == 1);
    CHECK(std::count(disk.trace.begin(), disk.trace.end(), primary) == 1);
    save(path, disk.image());
}

void ordered_failure(const char* path)
{
    RecordingDevice disk(load(path));
    {
        fs::Ext4FileSystem filesystem;
        CHECK_OK(filesystem.mount(disk, options(true)));
        auto file = make(*filesystem.root(), "failed");
        write_all(*file.node, 0, pattern(3 * 4096, 7));
        const auto writes = disk.writes(), flushes = disk.flushes();
        disk.fail_write_after(1);
        CHECK(filesystem.sync().code() == StatusCode::io_error);
        const auto report = filesystem.durable_report();
        CHECK(!report.commits && !report.written_back_pages && report.dirty_pages == 3);
        disk.fail_write_after(100);
        CHECK(filesystem.sync().code() == StatusCode::io_error);
        CHECK(disk.writes() == writes + 1 && disk.flushes() == flushes);
    }
    fs::Ext4FileSystem recovered;
    CHECK_OK(recovered.mount(disk, options(true)));
    CHECK(!find(*recovered.root(), "failed"));
    CHECK_OK(recovered.sync());
    save(path, disk.image());
}

// One inode per table block, so journal pressure is independent of directory packing.
constexpr usize pressure_blocks = 52;

void prepare_pressure(fs::Node& root)
{
    for (usize i = 0; i < pressure_blocks * 4; ++i)
    {
        make(root, entry_name(i));
    }
}

void fill_batch(fs::Ext4FileSystem& filesystem, u32 mode)
{
    CHECK_OK(filesystem.sync());
    for (usize i = 0; i < pressure_blocks; ++i)
    {
        auto file = find(*filesystem.root(), entry_name(i * 4));
        CHECK(file);
        CHECK_OK(file->chmod(mode));
    }
    CHECK(filesystem.durable_report().staged_blocks == pressure_blocks);
}

void reservations(const char* path)
{
    RecordingDevice disk(load(path));
    fs::Ext4FileSystem filesystem;
    auto config = options(true);
    config.batch_operations = 256;
    CHECK_OK(filesystem.mount(disk, config));
    auto& root = *filesystem.root();
    CHECK(root.metadata().block_size == 1024);
    auto file = make(root, "data");
    prepare_pressure(root);
    u32 mode = 0600;
    const auto check = [&](auto operation)
    {
        fill_batch(filesystem, mode++);
        const auto before = filesystem.durable_report();
        operation();
        const auto after = filesystem.durable_report();
        CHECK(after.commits == before.commits + 1 && after.staged_blocks && after.staged_blocks < pressure_blocks);
    };
    check([&] { CHECK_OK(file->write(0, bytes(pattern(4096, 83)))); });
    check([&] { make(root, "dir", fs::NodeType::directory); });
    check([&] { CHECK_OK(root.create_symlink("long", std::string(900, 't'), 0, 0)); });
    check([&] { CHECK_OK(root.link("alias", *file.node)); });
    check([&] { CHECK_OK(root.rename("alias", root, "second")); });
    CHECK_OK(filesystem.sync());
    CHECK(read_all(*file.node) == pattern(4096, 83));
    save(path, disk.image());
}

// Neighbouring file blocks in different groups, about 40 groups in all.
constexpr usize scattered_blocks = 9000;

void scatter(const char* path)
{
    RecordingDevice disk(load(path));
    fs::Ext4FileSystem filesystem;
    CHECK_OK(filesystem.mount(disk, options(true)));
    auto file = make(*filesystem.root(), "scattered");
    const usize block = filesystem.root()->metadata().block_size;
    const auto data = pattern(block, 29);
    // Blocks are allocated in write order.
    for (usize i = 0; i < scattered_blocks; ++i)
    {
        CHECK_OK(file->write(i * 2377 % scattered_blocks * block, bytes(data)));
    }
    CHECK_OK(filesystem.sync());
    save(path, disk.image());
}

void captured_shrink(fs::Node& file, usize size, bool drain)
{
    fs::SyncTicket ticket{};
    {
        const fs::SyncScope scope(&file, ticket);
        CHECK(file.truncate(size).code() == StatusCode::would_block);
    }
    CHECK(ticket.waiting && !ticket.retry);
    const auto serial = ticket.serial;
    fs::SyncTicket peer{};
    {
        const fs::SyncScope scope(&file, peer);
        CHECK(file.query_metadata().status().code() == StatusCode::would_block);
    }
    CHECK(peer.retry && peer.serial == serial);
    // A killed owner drains its own work. A peer can also finish the generation.
    if (drain)
    {
        CHECK_OK(ticket.poll(true));
    }
    while (peer.mount)
    {
        auto status = peer.poll();
        CHECK(status || status.code() == StatusCode::would_block);
        CHECK(peer.serial == serial);
    }
    if (!drain)
    {
        CHECK_OK(ticket.poll());
    }
    CHECK(!ticket.mount && file.metadata().size == size);
}

void gather(const char* path, usize commits)
{
    DelayedDisk disk(load(path));
    fs::Ext4FileSystem filesystem;
    auto config = options(true);
    config.submission = &disk;
    CHECK_OK(filesystem.mount(disk, config));
    auto file = find(*filesystem.root(), "scattered");
    CHECK(file);
    const auto before = filesystem.durable_report().commits;
    captured_shrink(*file.node, 0, false);
    CHECK(!disk.pending && disk.submitted);
    const auto used = filesystem.durable_report().commits - before;
    std::printf("scattered truncate: %llu commits\n", static_cast<unsigned long long>(used));
    CHECK(used && used <= commits);
    CHECK_OK(filesystem.sync());
    save(path, disk.image());
}

// ---- power-cut matrix ----------------------------------------------------

// The reference tree records step boundaries. Several steps may commit together.
Held crash_keep;

std::vector<std::function<void(fs::Ext4FileSystem&)>> crash_steps(u32 b)
{
    std::vector<std::function<void(fs::Ext4FileSystem&)>> steps;
    const usize count = b == 1024 ? 40 : 140;
    steps.push_back([](fs::Ext4FileSystem& f) { auto a = make(*f.root(), "a"); });
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto a = find(*f.root(), "a");
            CHECK_OK(a->write(0, bytes(pattern(b - 9, 1))));
        }
    );
    steps.push_back([](fs::Ext4FileSystem& f) { auto d = make(*f.root(), "d", fs::NodeType::directory); });
    for (usize i = 0; i < count; ++i)
    {
        steps.push_back(
            [i](fs::Ext4FileSystem& f)
            {
                auto d = find(*f.root(), "d");
                auto x = make(*d.node, entry_name(i));
            }
        );
    }
    // An explicit sync settles the batch (and writes cached pages home).
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.sync()); });
    if (mode_name() == "batched")
    {
        // Include both submitted passes and their barriers in the cut log.
        steps.push_back([](fs::Ext4FileSystem& f) { auto a = make(*f.root(), "growth"); });
        for (usize i = 1; i <= 31; ++i)
        {
            steps.push_back(
                [b, i](fs::Ext4FileSystem& f)
                {
                    auto a = find(*f.root(), "growth");
                    CHECK(a);
                    usize waits{};
                    CHECK_OK(captured_write(*a.node, (i - 1) * b, pattern(b, u32(i)), waits));
                    CHECK((i == 31) == (waits != 0));
                }
            );
        }
    }
    steps.push_back(
        [](fs::Ext4FileSystem& f)
        {
            auto a = find(*f.root(), "a");
            auto d = find(*f.root(), "d");
            CHECK_OK(d->link("a-link", *a.node));
        }
    );
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            CHECK_OK(d->create_symlink("s", std::string(b / 2, 'q'), 0, 0));
        }
    );
    steps.push_back(
        [](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            CHECK_OK(f.root()->rename("a", *d.node, "a-moved"));
        }
    );
    for (usize i = 0; i < 6; ++i)
    {
        steps.push_back(
            [b, i](fs::Ext4FileSystem& f)
            {
                auto d = find(*f.root(), "d");
                auto a = find(*d.node, "a-moved");
                CHECK_OK(a->write((2 + i * 2) * b, bytes(pattern(11, u32(i)))));
            }
        );
    }
    // An overwrite inside an allocated block stages no metadata: with
    // write-back it stays a dirty page until the next sync or commit.
    steps.push_back(
        [](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            auto a = find(*d.node, "a-moved");
            CHECK_OK(a->write(5, bytes("OVERWRITTEN")));
        }
    );
    steps.push_back(
        [](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            auto a = find(*d.node, "a-moved");
            CHECK_OK(a->sync());
        }
    );
    steps.push_back([](fs::Ext4FileSystem& f) { crash_keep = make(*f.root(), "o"); });
    steps.push_back([b](fs::Ext4FileSystem&) { CHECK_OK(crash_keep->write(0, bytes(pattern(b, 5)))); });
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.root()->remove("o", false)); });
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            auto a = find(*d.node, "a-moved");
            CHECK_OK(a->truncate(b * 2 + 5));
        }
    );
    // Extending past a partial last block exposes its zeroed tail.
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto d = find(*f.root(), "d");
            auto a = find(*d.node, "a-moved");
            CHECK_OK(a->write(20 * b, bytes("far")));
        }
    );
    for (usize i = 0; i < count; i += 3)
    {
        steps.push_back(
            [i](fs::Ext4FileSystem& f)
            {
                auto d = find(*f.root(), "d");
                CHECK_OK(d->remove(entry_name(i), false));
            }
        );
    }
    steps.push_back([](fs::Ext4FileSystem& f) { auto e = make(*f.root(), "e", fs::NodeType::directory); });
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.root()->remove("e", true)); });
    // Closing the unlinked file reclaims it: one more transaction.
    steps.push_back([](fs::Ext4FileSystem&) { crash_keep = Held{}; });
    return steps;
}

// Leave a low committed owner and 38 free blocks beyond the filler.
// Filling the disk is setup, outside the power-cut trace.
void prepare_mixed(std::vector<std::byte>& base)
{
    RecordingDevice disk(std::move(base));
    fs::Ext4FileSystem filesystem;
    CHECK_OK(filesystem.mount(disk, options(true)));
    auto& root = *filesystem.root();
    const usize block = root.metadata().block_size;
    auto victim = make(root, "victim");
    auto file = make(root, "stream");
    auto filler = make(root, "filler");
    write_all(*victim.node, 0, pattern(block, 2));
    write_all(*file.node, 0, pattern(block, 3));
    const auto stats = root.filesystem_statistics();
    CHECK(stats && stats.value().free_blocks > 38);
    write_all(*filler.node, 0, pattern((stats.value().free_blocks - 38) * block, 4));
    CHECK_OK(filesystem.sync());
    base = std::move(disk.image());
}

std::vector<std::function<void(fs::Ext4FileSystem&)>> mixed_steps(u32 b)
{
    std::vector<std::function<void(fs::Ext4FileSystem&)>> steps;
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(find(*f.root(), "victim")->truncate(0)); });
    const auto append = [b, &steps](u32 index)
    {
        steps.push_back(
            [b, index](fs::Ext4FileSystem& f)
            {
                auto file = find(*f.root(), "stream");
                CHECK_OK(file->write(index * b, bytes(pattern(b, 100 + index))));
            }
        );
    };
    for (u32 i = 1; i <= 30; ++i)
    {
        append(i);
    }
    // Keep the overwrite in one sector and last in the batch. A cut after
    // commit but before its write may still see the preceding step.
    steps.push_back(
        [](fs::Ext4FileSystem& f)
        {
            CHECK(!f.durable_report().commits);
            CHECK_OK(find(*f.root(), "stream")->write(7, bytes("overwrite")));
            CHECK(f.durable_report().commits == 1);
        }
    );
    for (u32 i = 31; i <= 39; ++i)
    {
        append(i);
    }
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto file = find(*f.root(), "stream");
            CHECK(file->write(40 * b, bytes("full")).code() == StatusCode::no_space);
            CHECK(!f.root()->create_symlink("undo", std::string(b - 1, 's'), 0, 0));
            CHECK(f.durable_report().aborted_operations && !find(*f.root(), "undo"));
        }
    );
    steps.push_back([b](fs::Ext4FileSystem& f) { CHECK_OK(find(*f.root(), "stream")->truncate(b)); });
    steps.push_back([b](fs::Ext4FileSystem& f)
                    { CHECK_OK(find(*f.root(), "victim")->write(0, bytes(pattern(b, 9)))); });
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.sync()); });
    steps.push_back([b](fs::Ext4FileSystem& f) { CHECK_OK(find(*f.root(), "victim")->truncate(b / 2 - 1)); });
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.sync()); });
    // Append zeros so even the cut before overwrite must match the final bytes.
    steps.push_back(
        [b](fs::Ext4FileSystem& f)
        {
            auto result = find(*f.root(), "victim")->append(bytes(std::string(b / 2, '\0')));
            CHECK(result && result.value() == b / 2 - 1);
        }
    );
    steps.push_back([](fs::Ext4FileSystem& f) { CHECK_OK(f.sync()); });
    return steps;
}

// Small groups let a 32 MiB image cover more bitmaps than a transaction.
void prepare_large(std::vector<std::byte>& base, bool fragmented)
{
    RecordingDevice disk(std::move(base));
    fs::Ext4FileSystem filesystem;
    CHECK_OK(filesystem.mount(disk, options(true)));
    auto& root = *filesystem.root();
    CHECK(root.metadata().block_size == 1024);
    prepare_pressure(root);
    auto file = make(root, "large");
    const auto data = pattern(4096, 71);
    usize offset = 0;
    if (fragmented)
    {
        for (; offset < 1024 * 1024; offset += 2048)
        {
            CHECK_OK(file->write(offset, bytes(data).first(1024)));
        }
    }
    for (; offset < (fragmented ? 16u : 26u) * 1024 * 1024; offset += data.size())
    {
        CHECK_OK(file->write(offset, bytes(data)));
    }
    CHECK_OK(filesystem.sync());
    base = std::move(disk.image());
}

// The large victim is behind another orphan, both on last close and after a cut.
void large_release(const std::vector<std::byte>& base, const std::string& directory)
{
    RecordingDevice disk(base);
    fs::Ext4FileSystem filesystem;
    auto config = options(true);
    config.batch_operations = 256;
    CHECK_OK(filesystem.mount(disk, config));
    auto& root = *filesystem.root();
    auto victim = find(root, "large");
    auto head = make(root, "head");
    CHECK_OK(root.remove("large", false));
    CHECK_OK(root.remove("head", false));
    fill_batch(filesystem, 0600);
    const auto before = root.filesystem_statistics();
    CHECK(before);
    RecordingDevice cut(disk.image());
    CHECK_OK(victim.node->release());
    victim.node = nullptr;
    CHECK_OK(head.node->release());
    head.node = nullptr;
    CHECK_OK(filesystem.sync());
    const auto after = root.filesystem_statistics();
    CHECK(after && after.value().free_blocks >= before.value().free_blocks + 26 * 1024);
    save((directory + "/close.img").c_str(), disk.image());

    fs::Ext4FileSystem recovered;
    CHECK_OK(recovered.mount(cut, options(true)));
    CHECK(recovered.durable_report().reclaimed_orphans == 2);
    CHECK_OK(recovered.sync());
    const auto replay = recovered.root()->filesystem_statistics();
    CHECK(replay && replay.value().free_blocks == after.value().free_blocks);
    save((directory + "/reclaim.img").c_str(), cut.image());
}

// Last release can arrive after the first step, before its home writes.
void parked_release(const std::vector<std::byte>& base)
{
    DelayedDisk disk(base);
    fs::Ext4FileSystem filesystem;
    auto config = options(true);
    config.submission = &disk;
    CHECK_OK(filesystem.mount(disk, config));
    auto& root = *filesystem.root();
    auto victim = find(root, "large");
    CHECK_OK(root.remove("large", false));
    CHECK_OK(filesystem.sync());
    const auto before = root.filesystem_statistics();
    CHECK(before);
    fs::SyncTicket ticket{};
    {
        const fs::SyncScope scope(victim.node, ticket);
        CHECK(victim->truncate(100).code() == StatusCode::would_block);
    }
    CHECK(ticket.waiting && !ticket.retry);
    CHECK_OK(victim.node->release());
    victim.node = nullptr;
    CHECK(disk.pending && ticket.poll().code() == StatusCode::would_block);
    RecordingDevice cut(disk.image());
    CHECK_OK(ticket.poll(true));
    CHECK(!disk.pending && !ticket.mount);
    CHECK_OK(filesystem.sync());
    const auto after = root.filesystem_statistics();
    CHECK(after && after.value().free_blocks >= before.value().free_blocks + 26 * 1024);

    fs::Ext4FileSystem recovered;
    CHECK_OK(recovered.mount(cut, options(true)));
    CHECK(recovered.durable_report().reclaimed_orphans == 1);
    CHECK_OK(recovered.sync());
    const auto replay = recovered.root()->filesystem_statistics();
    CHECK(replay && replay.value().free_blocks == after.value().free_blocks);
}

std::vector<std::function<void(fs::Ext4FileSystem&)>> shrink_steps(bool fragmented)
{
    return {
        [](fs::Ext4FileSystem& f) { fill_batch(f, 0600); },
        [fragmented](fs::Ext4FileSystem& f)
        {
            auto file = find(*f.root(), "large");
            const usize size = fragmented ? 386 * 1024 : 100;
            const auto before = f.durable_report();
            CHECK(before.staged_blocks == pressure_blocks);
            captured_shrink(*file.node, size, fragmented);
            CHECK(f.durable_report().commits >= before.commits + 2);
            CHECK(read_all(*file.node).substr(0, 100) == pattern(100, 71));
        },
        [](fs::Ext4FileSystem& f) { CHECK_OK(f.sync()); }
    };
}

// e2fsck -fn leaves the scratch image unchanged between survivors.
void save_survivor(const char* path, const std::vector<std::byte>& image, const std::vector<std::byte>& previous)
{
    if (previous.empty())
    {
        save(path, image);
        return;
    }
    CHECK(previous.size() == image.size());
    auto* file = std::fopen(path, "r+b");
    CHECK(file);
    for (usize at = 0; at < image.size(); at += 4096)
    {
        const auto size = std::min<usize>(4096, image.size() - at);
        if (std::memcmp(image.data() + at, previous.data() + at, size))
        {
            CHECK(!std::fseek(file, static_cast<long>(at), SEEK_SET));
            CHECK(std::fwrite(image.data() + at, 1, size, file) == size);
        }
    }
    CHECK(!std::fclose(file));
}

bool commit_record(const RecordingDevice::Operation& op)
{
    return op.data.size() >= 8 && !std::memcmp(op.data.data(), "\xc0\x3b\x39\x98\0\0\0\2", 8);
}

// A power cut between the two sectors of the primary superblock.
bool covers_superblock(const RecordingDevice::Operation& op)
{
    return !op.flush && op.sector <= 2 && op.sector + op.data.size() / 512 > 3;
}

usize superblock_tear(const RecordingDevice::Operation& op)
{
    return (3 - op.sector) * 512;
}

void apply(std::vector<std::byte>& image, const RecordingDevice::Operation& op)
{
    if (!op.flush)
    {
        std::memcpy(image.data() + op.sector * 512, op.data.data(), op.data.size());
    }
}

// Either sector may be the one that reached the disk.
std::vector<std::byte> tear_superblock(std::vector<std::byte> image, const RecordingDevice::Operation& op, bool second)
{
    const usize at = superblock_tear(op);
    const usize from = second ? at : 0, size = second ? op.data.size() - at : at;
    std::memcpy(image.data() + op.sector * 512 + from, op.data.data() + from, size);
    return image;
}

void refuse_superblock(const std::vector<std::byte>& image, bool writable, StatusCode code)
{
    RecordingDevice disk(image);
    fs::Ext4FileSystem filesystem;
    const auto mounted = filesystem.mount(disk, options(writable));
    CHECK(mounted.code() == code && !disk.writes() && disk.image() == image);
    CHECK(code != StatusCode::io_error || mounted.message() == "ext4 superblock checksum mismatch");
}

// Damage that no torn write explains stays refused, without a write.
void damaged_superblock(const std::vector<std::byte>& torn, bool home)
{
    refuse_superblock(torn, false, home ? StatusCode::io_error : StatusCode::denied);
    // The volume name, then a word of each sector that this writer never changes.
    for (const usize at : {usize{0x78}, usize{0x1f0}, usize{0x300}})
    {
        auto image = torn;
        image[1024 + at] ^= std::byte{0x10};
        refuse_superblock(image, true, StatusCode::io_error);
    }
    // Neither sector is the logged one any more.
    auto image = torn;
    image[1024 + 12] ^= std::byte{1};
    image[1024 + 0x3fc] ^= std::byte{1};
    refuse_superblock(image, true, StatusCode::io_error);
}

// Tears every write of the primary superblock between its sectors, in both
// orders, then cuts the repair itself at each of its own device operations.
int torn_superblocks(const char* image_path, const char* outdir)
{
    const auto base = load(image_path);
    RecordingDevice recorder(base, true);
    {
        fs::Ext4FileSystem filesystem;
        CHECK_OK(filesystem.mount(recorder, options(true)));
        auto& root = *filesystem.root();
        const auto name = [](u32 i) { return "f" + std::to_string(i); };
        for (u32 i = 0; i < 24; ++i)
        {
            auto file = make(root, name(i));
            CHECK_OK(file->write(0, bytes(pattern(3000 * (i % 5 + 1), i))));
            CHECK_OK(filesystem.sync());
        }
        for (u32 i = 0; i < 24; i += 4)
        {
            // An open orphan keeps the flag set across the first sync.
            auto held = find(root, name(i));
            CHECK_OK(root.remove(name(i), false));
            CHECK_OK(filesystem.sync());
            held = Held{};
            CHECK_OK(filesystem.sync());
        }
    }
    const auto recover = [](RecordingDevice& disk)
    {
        fs::Ext4FileSystem filesystem;
        const auto mounted = filesystem.mount(disk, options(true));
        if (!mounted)
        {
            const auto message = mounted.message();
            std::fprintf(stderr, "torn superblock: %.*s\n", int(message.size()), message.data());
        }
        CHECK_OK(mounted);
        auto state = tree(filesystem);
        CHECK_OK(filesystem.sync());
        return state;
    };
    const auto flag = [](const std::vector<std::byte>& image)
    { return (std::to_integer<u8>(image[1024 + 96]) & 4) != 0; };
    std::array<usize, 2> torn{}, checked{};
    usize recuts = 0, saved = 0;
    auto image = base;
    for (const auto& op : recorder.log())
    {
        if (!covers_superblock(op))
        {
            apply(image, op);
            continue;
        }
        const auto before = image;
        apply(image, op);
        if (!std::memcmp(before.data() + 1024, image.data() + 1024, 1024))
        {
            continue;
        }
        const bool home = flag(before) && flag(image);
        // The untorn image of the same moment gives the tree to expect.
        std::vector<std::string> expected;
        {
            RecordingDevice disk(image);
            expected = recover(disk);
        }
        for (const bool second : {false, true})
        {
            const auto cut = tear_superblock(before, op, second);
            CHECK(cut != before && cut != image);
            const bool sample = torn[home]++ % 16 < 4;
            RecordingDevice disk(cut, true);
            CHECK(recover(disk) == expected);
            if (saved < 4 && sample)
            {
                save((std::string(outdir) + "/torn-" + std::to_string(saved++) + ".img").c_str(), disk.image());
            }
            if (!sample)
            {
                continue;
            }
            ++checked[home];
            damaged_superblock(cut, home);
            auto partial = cut;
            for (const auto& repair : disk.log())
            {
                const auto prior = partial;
                apply(partial, repair);
                for (int half = 0; half < (covers_superblock(repair) ? 3 : 1); ++half)
                {
                    RecordingDevice again(half ? tear_superblock(prior, repair, half == 2) : partial);
                    CHECK(recover(again) == expected);
                    ++recuts;
                }
            }
        }
    }
    CHECK(torn[0] && torn[1] && checked[0] && checked[1]);
    // The log no longer holds the superblock, so nothing can vouch for it.
    for (const u8 set : {0, 4})
    {
        auto lone = image;
        lone[1024 + 96] |= std::byte{set};
        lone[1024 + 12] ^= std::byte{1};
        refuse_superblock(lone, true, StatusCode::io_error);
    }
    std::printf(
        "PASS torn superblock: %zu flag and %zu home writes torn, %zu cuts of the repair, damage refused\n",
        torn[0],
        torn[1],
        recuts
    );
    return 0;
}

void ranges(const char* path)
{
    RecordingDevice disk(load(path), true);
    static fs::Ext4FileSystem filesystem;
    CHECK_OK(filesystem.mount(disk, options(true)));
    auto& root = *filesystem.root();
    const usize b = root.metadata().block_size;
    auto pending = make(root, "pending");
    CHECK_OK(pending->write(0, bytes("fresh")));
    CHECK_OK(pending->allocate_range(1, b, 0));
    CHECK(read_all(*pending.node) == "fresh" + std::string(b - 5, 0));
    auto file = make(root, "ranges");
    CHECK_OK(file->allocate_range(1, 3, 0));
    CHECK(read_all(*file.node) == std::string(3, 0));
    CHECK_OK(file->write(0, bytes("abc")));
    CHECK_OK(file->allocate_range(2 * b + 9, 4 * b, 1));
    CHECK_OK(file->allocate_range(2 * b + 9, 4 * b, 1));
    CHECK(read_all(*file.node) == "abc" && file->metadata().blocks == 3 * b / 512);
    CHECK_OK(file->truncate(4 * b));
    CHECK(read_all(*file.node) == "abc" + std::string(4 * b - 3, 0));
    CHECK_OK(file->write(3 * b + 7, bytes("x")));
    CHECK_OK(filesystem.sync());
    CHECK(read_all(*file.node) == "abc" + std::string(3 * b + 4, 0) + "x" + std::string(b - 8, 0));
    auto expected = pattern(5 * b, 7);
    write_all(*file.node, 0, expected);
    CHECK_OK(file->allocate_range(0, 5 * b, 0));
    CHECK(read_all(*file.node) == expected);
    CHECK_OK(file->allocate_range(9, 3 * b + 7, 3));
    expected.replace(9, 3 * b - 2, 3 * b - 2, 0);
    CHECK(read_all(*file.node) == expected && file->metadata().blocks == 3 * b / 512);
    CHECK_OK(file->allocate_range(7, 2 * b, 17));
    expected.replace(7, 2 * b - 7, 2 * b - 7, 0);
    CHECK(read_all(*file.node) == expected && file->metadata().blocks == 4 * b / 512);
    CHECK_OK(file->allocate_range(4 * b + 5, 6 * b, 16));
    expected.resize(6 * b, 0);
    expected.replace(4 * b + 5, 2 * b - 5, 2 * b - 5, 0);
    CHECK(read_all(*file.node) == expected);
    CHECK(file->allocate_range(0, b, 8).code() == StatusCode::unsupported);
    CHECK(file->allocate_range(b, b, 0).code() == StatusCode::invalid_argument);
    CHECK(read_all(*file.node) == expected);

    auto tree = make(root, "range-tree");
    for (usize i = 0; i < 12; i += 2)
    {
        CHECK_OK(tree->allocate_range(i * b, (i + 1) * b, 0));
    }
    CHECK_OK(tree->allocate_range(0, 3 * b, 3));
    CHECK_OK(tree->allocate_range(0, 11 * b, 3));
    CHECK(!tree->metadata().blocks && read_all(*tree.node) == std::string(11 * b, 0));

    auto full = make(root, "range-full");
    const auto before = pattern(100 * b, 16);
    write_all(*full.node, 0, before);
    CHECK_OK(filesystem.sync());
    auto space = [&]
    {
        auto stats = root.filesystem_statistics();
        CHECK(stats);
        return stats.value().free_blocks;
    };
    const auto free = space();
    CHECK(!full->allocate_range(0, 101 * b, 16));
    CHECK(read_all(*full.node) == before && space() == free);
    CHECK(full->allocate_range(0, disk.image().size(), 1).code() == StatusCode::no_space);
    CHECK(space() == free && read_all(*full.node) == before);
    CHECK_OK(full->allocate_range(102 * b, 103 * b, 1));
    CHECK(full->metadata().size == before.size() && space() < free);

    // Replay exactly through the commit barrier, before any home write.
    CHECK_OK(filesystem.sync());
    RecordingDevice cut(disk.image());
    const auto start = disk.log().size();
    CHECK_OK(file->allocate_range(2, 4 * b + 1, 3));
    expected.replace(2, 4 * b - 1, 4 * b - 1, 0);
    bool committed{};
    for (usize i = start; i < disk.log().size(); ++i)
    {
        const auto& op = disk.log()[i];
        if (op.flush)
        {
            if (committed)
            {
                break;
            }
            continue;
        }
        CHECK_OK(cut.write_blocks(op.sector, op.data));
        committed = commit_record(op);
    }
    CHECK(committed);
    static fs::Ext4FileSystem recovered;
    CHECK_OK(recovered.mount(cut, options(true)));
    CHECK(recovered.durable_report().replayed_transactions);
    auto result = find(*recovered.root(), "ranges");
    CHECK(result && read_all(*result.node) == expected && read_all(*file.node) == expected);
    CHECK_OK(recovered.sync());
    save(path, cut.image());
    std::printf("PASS ext4 allocation, keep size, punch, zero, refusal and commit replay block=%zu\n", b);
}

int crash_matrix(const char* image_path, const char* outdir, std::string_view workload)
{
    const bool mixed = workload == "mixed";
    const bool fragmented = workload == "fragmented";
    const bool shrink = fragmented || workload == "large";
    auto base = load(image_path);
    if (shrink)
    {
        prepare_large(base, fragmented);
        if (!fragmented)
        {
            large_release(base, outdir);
            parked_release(base);
        }
    }
    if (mixed)
    {
        prepare_mixed(base);
    }
    u32 block_size = 0;
    std::vector<std::vector<std::string>> states;
    std::vector<usize> completed; // Device-log length when step i returned.
    std::vector<bool> settled;    // Step i's state was fully committed when it returned.
    DelayedDisk recorder(base, true);
    {
        fs::Ext4FileSystem filesystem;
        auto config = options(true);
        config.submission = &recorder;
        if (shrink)
        {
            config.batch_operations = 256;
        }
        CHECK_OK(filesystem.mount(recorder, config));
        CHECK(filesystem.durable_report().profile == fs::Ext4WriterProfile::durable);
        block_size = filesystem.root()->metadata().block_size;
        states.push_back(tree(filesystem));
        completed.push_back(recorder.log().size());
        settled.push_back(true);
        for (const auto& step : shrink  ? shrink_steps(fragmented)
                                : mixed ? mixed_steps(block_size)
                                        : crash_steps(block_size))
        {
            step(filesystem);
            states.push_back(tree(filesystem));
            completed.push_back(recorder.log().size());
            const auto report = filesystem.durable_report();
            settled.push_back(!report.staged_blocks && !report.dirty_pages);
            if (std::getenv("OK_EXT4_TRACE"))
            {
                std::fprintf(
                    stderr,
                    "step %zu staged=%u dirty=%u commits=%llu log=%zu\n",
                    settled.size() - 1,
                    report.staged_blocks,
                    report.dirty_pages,
                    static_cast<unsigned long long>(report.commits),
                    recorder.log().size()
                );
            }
        }
        const auto report = filesystem.durable_report();
        std::printf(
            "crash matrix mode=%s: %llu commits, %llu batched operations, %llu pages written back\n",
            mode_name().c_str(),
            static_cast<unsigned long long>(report.commits),
            static_cast<unsigned long long>(report.batched_operations),
            static_cast<unsigned long long>(report.written_back_pages)
        );
    }
    const auto& log = recorder.log();
    std::printf("crash matrix: %zu device operations, %zu steps\n", log.size(), completed.size() - 1);
    const std::string scratch = std::string(outdir) + "/cut.img";
    usize checked = 0, fsck_runs = 0;
    std::vector<std::byte> previous;

    enum Policy
    {
        flushed,
        issued,
        subset,
        torn,
        policies
    };

    const char* policy_names[] = {"flushed", "issued", "subset", "torn"};
    u32 random = fragmented ? 0xe87d6312u : 0x94a533efu;
    usize resumed = 0;
    for (usize cut = 0; cut <= log.size(); ++cut)
    {
        // For large images keep every barrier and sample cuts inside the write runs.
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        if (shrink && cut && !log[cut - 1].flush && random % 19)
        {
            continue;
        }
        usize last_flush = 0;
        for (usize i = 0; i < cut; ++i)
        {
            if (log[i].flush)
            {
                last_flush = i + 1;
            }
        }
        for (int policy = 0; policy < policies; ++policy)
        {
            if (policy != flushed && last_flush == cut)
            {
                continue; // Nothing volatile: identical to `flushed`.
            }
            if (shrink && last_flush != cut && policy != int((random >> 8) % policies))
            {
                continue;
            }
            auto image = base;
            usize last_write = cut;
            for (usize i = cut; i-- > last_flush;)
            {
                if (!log[i].flush)
                {
                    last_write = i;
                    break;
                }
            }
            for (usize i = 0; i < cut; ++i)
            {
                const auto& op = log[i];
                if (op.flush)
                {
                    continue;
                }
                usize length = op.data.size();
                if (i >= last_flush)
                {
                    if (policy == flushed)
                    {
                        continue;
                    }
                    if (policy == subset && ((i * 2654435761u + cut) >> 7) % 2)
                    {
                        continue;
                    }
                    // Sector-granular tearing of the newest write. A write of the
                    // primary superblock tears inside it: its feature word and its
                    // checksum sit in different sectors.
                    if (policy == torn && i == last_write)
                    {
                        length = covers_superblock(op) ? superblock_tear(op) : std::max<usize>(512, length / 2);
                    }
                }
                std::memcpy(image.data() + op.sector * 512, op.data.data(), length);
            }
            // Steps that returned before the last surviving flush are durable;
            // the step in flight at the cut may or may not have committed.
            // A step is durable once a commit that left nothing staged after
            // it is on disk; batched steps in between may be lost together.
            usize lo = 0, hi = 0;
            for (usize s = 0; s < completed.size(); ++s)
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
            std::vector<std::byte> restart;
            if (shrink && !resumed)
            {
                restart = image;
            }
            RecordingDevice disk(std::move(image), !restart.empty());
            std::vector<std::string> recovered;
            {
                fs::Ext4FileSystem filesystem;
                auto mounted = filesystem.mount(disk, options(true));
                if (!mounted)
                {
                    auto message = mounted.message();
                    std::fprintf(
                        stderr,
                        "cut %zu %s: mount failed: %.*s\n",
                        cut,
                        policy_names[policy],
                        int(message.size()),
                        message.data()
                    );
                    return 1;
                }
                resumed += filesystem.durable_report().reclaimed_orphans;
                recovered = tree(filesystem);
                CHECK_OK(filesystem.sync());
            }
            if (resumed && !restart.empty())
            {
                // Cut the first recovery itself after its first commit barrier.
                bool committed = false;
                for (const auto& op : disk.log())
                {
                    if (op.flush)
                    {
                        if (committed)
                        {
                            save((std::string(outdir) + "/restart.img").c_str(), restart);
                            break;
                        }
                        continue;
                    }
                    std::memcpy(restart.data() + op.sector * 512, op.data.data(), op.data.size());
                    committed = commit_record(op);
                }
            }
            bool matched = false;
            for (usize s = lo; s <= hi && !matched; ++s)
            {
                matched = recovered == states[s];
            }
            if (!matched)
            {
                std::fprintf(
                    stderr,
                    "cut %zu %s: recovered tree matches no state in [%zu, %zu]\n",
                    cut,
                    policy_names[policy],
                    lo,
                    hi
                );
                for (const auto& line : recovered)
                {
                    if (std::find(states[hi].begin(), states[hi].end(), line) == states[hi].end())
                    {
                        std::fprintf(stderr, "  recovered only: %s\n", line.c_str());
                    }
                }
                for (const auto& line : states[hi])
                {
                    if (std::find(recovered.begin(), recovered.end(), line) == recovered.end())
                    {
                        std::fprintf(stderr, "  expected only: %s\n", line.c_str());
                    }
                }
                for (usize s = 0; s < states.size(); ++s)
                {
                    if (recovered == states[s])
                    {
                        std::fprintf(stderr, "  (it equals the state after step %zu)\n", s);
                    }
                }
                for (usize i = (cut > 12 ? cut - 12 : 0); i < cut; ++i)
                {
                    std::fprintf(
                        stderr,
                        "  op %zu: %s sector %llu bytes %zu\n",
                        i,
                        log[i].flush ? "flush" : "write",
                        static_cast<unsigned long long>(log[i].sector),
                        log[i].data.size()
                    );
                }
                for (const auto& line : recovered)
                {
                    std::fprintf(stderr, "  %s\n", line.c_str());
                }
                save(scratch.c_str(), disk.image());
                return 1;
            }
            ++checked;
            // Check every mixed survivor, plus flushed, torn and sampled other cuts.
            if (shrink || mixed || policy == flushed || policy == torn || cut % 8 == 0)
            {
                save_survivor(scratch.c_str(), disk.image(), previous);
                previous = std::move(disk.image());
                const std::string command = "e2fsck -fn " + scratch + " >" + scratch + ".log 2>&1";
                if (std::system(command.c_str()) != 0)
                {
                    std::fprintf(
                        stderr,
                        "cut %zu %s: e2fsck -fn failed after recovery (see %s.log)\n",
                        cut,
                        policy_names[policy],
                        scratch.c_str()
                    );
                    return 1;
                }
                ++fsck_runs;
            }
        }
    }
    CHECK(!shrink || resumed);
    if (shrink)
    {
        std::printf("sampled shrink: %zu recoveries resumed orphan cleanup\n", resumed);
    }
    std::printf(
        "PASS power-cut matrix: %zu possible cuts, %zu recoveries matched a step boundary, %zu e2fsck -fn clean\n",
        log.size() + 1,
        checked,
        fsck_runs
    );
    return 0;
}

// Saves the image as it stands right after the commit FLUSH of every
// `stride`-th transaction, before its checkpoint: an independent recovery
// (e2fsck replaying the journal) must reach the same tree as this writer.
int commit_cuts(const char* image_path, const char* outdir, usize stride)
{
    const auto base = load(image_path);
    DelayedDisk recorder(base, true);
    {
        fs::Ext4FileSystem filesystem;
        auto config = options(true);
        config.submission = &recorder;
        CHECK_OK(filesystem.mount(recorder, config));
        const u32 block_size = filesystem.root()->metadata().block_size;
        for (const auto& step : crash_steps(block_size))
        {
            step(filesystem);
        }
    }
    const auto& log = recorder.log();
    usize commits = 0, saved = 0;
    bool commit_pending = false;
    for (usize i = 0; i < log.size(); ++i)
    {
        const auto& op = log[i];
        if (!op.flush)
        {
            commit_pending = commit_record(op);
            continue;
        }
        if (!commit_pending)
        {
            continue;
        }
        commit_pending = false;
        if (commits++ % stride)
        {
            continue;
        }
        auto image = base;
        for (usize j = 0; j <= i; ++j)
        {
            if (!log[j].flush)
            {
                std::memcpy(image.data() + log[j].sector * 512, log[j].data.data(), log[j].data.size());
            }
        }
        char name[64];
        std::snprintf(name, sizeof(name), "/commit-%04zu.img", commits - 1);
        save((std::string(outdir) + name).c_str(), image);
        ++saved;
    }
    std::printf("saved %zu committed-not-checkpointed images out of %zu commits\n", saved, commits);
    return saved ? 0 : 1;
}

// Inserts into and removes from the indexed directory again, e.g. after
// e2fsck -D rebuilt every index with its own packing.
void extend(fs::Ext4FileSystem& filesystem)
{
    // Linux's socket inode and long names, when its workload made them.
    if (auto linux_dir = find(*filesystem.root(), "linux"))
    {
        if (auto sock = find(*linux_dir.node, "linux-sock"))
        {
            CHECK(sock->metadata().type == fs::NodeType::socket);
            sock = Held();
            CHECK_OK(linux_dir->remove("linux-sock", false));
        }
        if (find(*linux_dir.node, linux_long_name(255, 40)))
        {
            CHECK_OK(linux_dir->rename(linux_long_name(255, 40), *linux_dir.node, long_name(254, 41)));
        }
    }
    auto many = find(*filesystem.root(), "many");
    CHECK(many);
    for (usize i = 0; i < 400; ++i)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "again-%04zu-%s", i, pattern(i % 11 + 1, u32(i + 77)).c_str());
        auto file = make(*many.node, name);
        if (i % 3 == 0)
        {
            CHECK_OK(many->remove(name, false));
        }
    }
    CHECK_OK(filesystem.sync());
}

} // namespace

int main(int argc, char** argv)
{
    testing::ext4_clock::reset();
    CHECK(argc >= 3);
    const std::string mode = argv[2];
    if (mode == "ranges")
    {
        ranges(argv[1]);
        return 0;
    }
    if (mode == "recovery-reads")
    {
        recovery_reads(load(argv[1]));
        return 0;
    }
    if (mode == "reuse")
    {
        reuse(load(argv[1]));
        return 0;
    }
    if (mode == "short-mapping")
    {
        short_mapping(load(argv[1]), std::atoi(argv[3]) != 0);
        return 0;
    }
    if (mode == "prefix" || mode == "pressure-prefix")
    {
        prefix_faults(load(argv[1]), mode == "pressure-prefix");
        return 0;
    }
    if (mode == "late")
    {
        late_mutation(load(argv[1]));
        return 0;
    }
    if (mode == "bounded")
    {
        bounded(argv[1]);
        return 0;
    }
    if (mode == "synced-replacement")
    {
        synced_replacement(argv[1]);
        return 0;
    }
    if (mode == "handoff")
    {
        handoff(load(argv[1]));
        return 0;
    }
    if (mode == "short-log")
    {
        RecordingDevice disk(load(argv[1]));
        fs::Ext4FileSystem filesystem;
        CHECK_OK(filesystem.mount(disk, options(true)));
        auto& root = *filesystem.root();
        const auto before = disk.writes();
        auto result = root.create_child_retained("short", {fs::NodeType::directory, 0755, 0, 0});
        CHECK(!result && result.status().code() == StatusCode::overflow);
        CHECK(!find(root, "short") && disk.writes() == before);
        CHECK(!filesystem.durable_report().staged_blocks && !filesystem.durable_report().aborted_operations);
        CHECK_OK(filesystem.sync());
        return 0;
    }
    if (mode == "reservations")
    {
        reservations(argv[1]);
        return 0;
    }
    if (mode == "scatter")
    {
        scatter(argv[1]);
        return 0;
    }
    if (mode == "gather")
    {
        CHECK(argc == 4);
        gather(argv[1], std::strtoul(argv[3], nullptr, 10));
        return 0;
    }
    if (mode == "append")
    {
        append_batch(argv[1]);
        ordered_failure(argv[1]);
        return 0;
    }
    if (mode == "crash" || mode == "mixed" || mode == "large" || mode == "fragmented")
    {
        CHECK(argc == 4);
        return crash_matrix(argv[1], argv[3], mode);
    }
    if (mode == "torn-super")
    {
        CHECK(argc == 4);
        return torn_superblocks(argv[1], argv[3]);
    }
    if (mode == "commit-cuts")
    {
        CHECK(argc == 5);
        return commit_cuts(argv[1], argv[3], static_cast<usize>(std::atoi(argv[4])));
    }
#ifdef OK_HOST_PATH_METRICS
    if (mode == "install-work")
    {
        package_work(load(argv[1]), Install::single);
        return 0;
    }
    if (mode == "metadata-work")
    {
        metadata_work(load(argv[1]));
        return 0;
    }
    if (mode == "directory-work")
    {
        directory_work(argv[1]);
        return 0;
    }
#endif
    if (mode == "queued")
    {
        queued_io(load(argv[1]));
        return 0;
    }
    if (mode == "automatic")
    {
        automatic(load(argv[1]));
        return 0;
    }
    if (mode == "persistent" || mode == "persistent-ro" || mode == "persistent-legacy")
    {
        // OK_SYS_SYNC_PERSISTENT (fs::Node::sync_persistent): a writable
        // durable volume completes its journal work and a final FLUSH before
        // it returns, so the "flushed only" survivor of a power cut taken
        // right after the call is the whole image; read-only durable and
        // non-journalled volumes refuse without a write.
        RecordingDevice disk(load(argv[1]), true);
        fs::Ext4FileSystem filesystem;
        auto mounted = filesystem.mount(disk, options(mode != "persistent-ro"));
        if (!mounted)
        {
            auto message = mounted.message();
            std::fprintf(stderr, "mount: %.*s\n", int(message.size()), message.data());
            return 1;
        }
        auto* root = filesystem.root();
        if (mode != "persistent")
        {
            const auto writes = disk.writes(), flushes = disk.flushes();
            CHECK(
                (mode == "persistent-legacy") == (filesystem.durable_report().profile != fs::Ext4WriterProfile::durable)
            );
            CHECK(root->sync_persistent().code() == StatusCode::unsupported);
            CHECK(disk.writes() == writes && disk.flushes() == flushes);
            std::printf(
                "PASS persistent sync refused on a %s volume without a write\n",
                mode == "persistent-ro" ? "read-only durable" : "non-journalled"
            );
            return 0;
        }
        CHECK(filesystem.durable_report().profile == fs::Ext4WriterProfile::durable);
        const u32 block_size = root->metadata().block_size;
        const auto contents = pattern(block_size * 2 + 77, 31);
        auto directory = make(*root, "logs", fs::NodeType::directory);
        {
            auto file = make(*directory.node, "current", fs::NodeType::regular);
            write_all(*file.node, 0, contents);
            const auto staged = filesystem.durable_report();
            // The batch is open, except with one transaction per operation.
            CHECK(mode_name() == "per-op" || staged.staged_blocks || staged.dirty_pages);
            const auto flushes = disk.flushes();
            CHECK_OK(file.node->sync_persistent());
            CHECK_OK(directory.node->sync_persistent());
            const auto report = filesystem.durable_report();
            CHECK(!report.staged_blocks && !report.dirty_pages && disk.flushes() > flushes);
            // Nothing was written after the last FLUSH: a cut here loses nothing.
            CHECK(!disk.log().empty() && disk.log().back().flush);
            // A second call with nothing new still ends with a FLUSH.
            const auto again = disk.flushes();
            CHECK_OK(file.node->sync_persistent());
            CHECK(disk.flushes() > again && disk.log().back().flush);
        }
        // The cut image: no unmount, no seal.
        save(argv[1], disk.image());
        std::printf(
            "PASS persistent sync: open batch committed, checkpointed and flushed; the image after the call "
            "is the flushed survivor (%zu bytes in logs/current)\n",
            contents.size()
        );
        return 0;
    }
    if (mode == "reads")
    {
        // A maintained mount stages an access time per read and per listing.
        // Reading alone neither fills a batch nor ages one, so it never
        // flushes the device; the times go home with the next real commit.
        RecordingDevice disk(load(argv[1]));
        const auto at = [](i64 seconds)
        { testing::ext4_clock::set({{seconds, 5}, {1000, 1}, 1, time::RealtimeOrigin::boot_rtc}); };
        constexpr i64 epoch = 1700000000;
        constexpr u64 second = 1'000'000'000u;
        at(epoch);
        fs::Ext4FileSystem filesystem;
        auto maintained = options(true);
        maintained.timestamps = fs::Ext4TimestampPolicy::maintained;
        CHECK_OK(filesystem.mount(disk, maintained));
        auto* root = filesystem.root();
        const usize count = root->metadata().block_size == 1024 ? 400 : 8;
        auto directory = make(*root, "listed", fs::NodeType::directory);
        std::vector<Held> files;
        for (usize index = 0; index < count; ++index)
        {
            files.push_back(make(*root, "read" + std::to_string(index)));
            write_all(*files.back().node, 0, pattern(3000, static_cast<unsigned>(index)));
            if (files.size() > 64)
            {
                files.erase(files.begin());
            }
        }
        constexpr usize large = 400 * 4096;
        auto big = make(*root, "large");
        write_all(*big.node, 0, pattern(large, 77));
        CHECK_OK(filesystem.sync());
        CHECK_OK(filesystem.commit_due(100 * second));
        auto& file = *files.back().node;
        const auto before = filesystem.durable_report();
        const auto flushes = disk.flushes();
        for (unsigned index = 0; index < 1000; ++index)
        {
            at(epoch + 1 + index / 4);
            CHECK(file.read(index % 2000, 100));
            CHECK(directory->list());
            CHECK_OK(filesystem.commit_due((100 + index / 4) * second));
        }
        const auto accessed = [&]
        {
            const auto metadata = file.query_metadata();
            CHECK(metadata && metadata.value().attributes.has(fs::Attribute::access_time));
            return metadata.value().attributes.access.seconds;
        };
        CHECK(accessed() == epoch + 250);
        if (mode_name() == "per-op")
        {
            CHECK(filesystem.durable_report().commits == before.commits + 2000);
        }
        else
        {
            CHECK(filesystem.durable_report().commits == before.commits && disk.flushes() == flushes);
            CHECK(filesystem.durable_report().staged_blocks);
        }
        if (mode_name() == "batched")
        {
            // Nor does a file larger than the cache (256 pages): its clean
            // pages make room. Two passes, with access times staged.
            for (usize offset = 0; offset < 2 * large; offset += 4096)
            {
                CHECK(big->read(offset % large, 4096));
            }
            CHECK(filesystem.durable_report().commits == before.commits && disk.flushes() == flushes);
        }
        // A mutating operation among the reads still ages and commits the
        // batch, and the staged access times with it.
        {
            auto next = make(*root, "aged");
            CHECK(file.read(0, 100));
        }
        CHECK_OK(filesystem.commit_due(400 * second));
        CHECK(file.read(0, 100));
        CHECK_OK(filesystem.commit_due(406 * second));
        CHECK(filesystem.durable_report().commits > before.commits);
        // Many inodes: journal pressure, not the operation count, commits.
        files.clear();
        CHECK_OK(filesystem.sync());
        const auto start = filesystem.durable_report().commits;
        for (usize index = 0; index < count; ++index)
        {
            auto held = find(*root, "read" + std::to_string(index));
            CHECK(held && held->read(0, 100));
        }
        const auto pressed = filesystem.durable_report().commits - start;
        CHECK(mode_name() == "per-op" || (count == 8 ? pressed == 0 : pressed > 0 && pressed <= count / 100));
        CHECK_OK(filesystem.sync());
        const auto prior = big->query_metadata();
        CHECK(prior);
        CHECK_OK(filesystem.freeze_clean());
        const auto frozen = big->query_metadata();
        CHECK(frozen);
        const auto& attributes = frozen.value().attributes;
        CHECK(attributes.access.source == fs::TimestampSource::maintained_ext4);
        CHECK(attributes.modification.source == fs::TimestampSource::maintained_ext4);
        CHECK(attributes.change.source == fs::TimestampSource::maintained_ext4);
        CHECK(attributes.inode == prior.value().attributes.inode && attributes.valid == prior.value().attributes.valid);
        std::printf(
            "PASS durable reads: 1000 reads and 1000 listings of a maintained volume, %llu commits; "
            "%zu files read, %llu commits\n",
            mode_name() == "per-op" ? 2000ull : 0ull,
            count,
            static_cast<unsigned long long>(pressed)
        );
        save(argv[1], disk.image());
        return 0;
    }
    RecordingDevice disk(load(argv[1]));
    if (mode == "reject-ro")
    {
        const auto before = disk.image();
        fs::Ext4FileSystem filesystem;
        auto mounted = filesystem.mount(disk, options(false));
        CHECK(!mounted && disk.image() == before && !disk.writes());
        auto message = mounted.message();
        std::printf("PASS read-only mount refused without writes: %.*s\n", int(message.size()), message.data());
        return 0;
    }
    if (mode == "reject")
    {
        const auto before = disk.image();
        fs::Ext4FileSystem filesystem;
        auto mounted = filesystem.mount(disk, options(true));
        CHECK(!mounted && disk.image() == before && !disk.writes());
        auto message = mounted.message();
        std::printf("PASS rejected without writes: %.*s\n", int(message.size()), message.data());
        return 0;
    }
    const auto config = options(mode != "readonly");
    // The boot mount has no dynamic initializer.
    static constinit fs::Ext4FileSystem filesystem;
    auto mounted = filesystem.mount(disk, config);
    if (!mounted)
    {
        auto message = mounted.message();
        std::fprintf(stderr, "mount: %.*s\n", int(message.size()), message.data());
        return 1;
    }
    const auto report = filesystem.durable_report();
    CHECK(report.profile == fs::Ext4WriterProfile::durable);
    const u32 block_size = filesystem.root()->metadata().block_size;
    if (block_size == 1024)
    {
        directory_names = 3200;
    }
    if (mode == "profile" || mode == "replay")
    {
        if (mode == "replay")
        {
            CHECK_OK(filesystem.sync());
        }
        std::printf(
            "profile=durable csum=%d dir_index=%d jcsum_v3=%d journal_blocks=%u replayed=%u blocks=%u revoked=%u "
            "orphans=%u\n",
            report.metadata_csum,
            report.dir_index,
            report.journal_checksum_v3,
            report.journal_blocks,
            report.replayed_transactions,
            report.replayed_blocks,
            report.revoked_blocks,
            report.reclaimed_orphans
        );
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "tree")
    {
        for (const auto& line : tree(filesystem))
        {
            std::printf("%s\n", line.c_str());
        }
        CHECK_OK(filesystem.sync());
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "linux-inline")
    {
        // After the Linux gate's writes on an inline_data volume: Linux's
        // small files and directories are inline; changing them converts.
        auto* root = filesystem.root();
        auto dir = find(*root, "linux");
        CHECK(dir);
        {
            auto small = find(*dir.node, "small.txt");
            CHECK(small);
            CHECK_OK(small->write(small->metadata().size, bytes(" + durable")));
            auto tiny = find(*dir.node, "tiny");
            CHECK(tiny);
            auto added = make(*tiny.node, "added");
            write_all(*added.node, 0, "added by the durable writer");
            CHECK_OK(tiny->remove("one", false));
        }
        CHECK_OK(filesystem.sync());
        for (const auto& line : tree(filesystem))
        {
            std::printf("%s\n", line.c_str());
        }
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "interleave")
    {
        // The OS SMP stress probe's file cycle (create, two writes, fsync,
        // close, rename, reopen, read back, unlink), six workers interleaved
        // one step at a time, each with its own directory plus a shared one.
        constexpr usize workers = 6, rounds = 40;
        auto* root = filesystem.root();
        CHECK(root->create_child("shared", {fs::NodeType::directory, 0755, 0, 0}));
        for (usize w = 0; w < workers; ++w)
        {
            CHECK(root->create_child("w" + std::to_string(w), {fs::NodeType::directory, 0755, 0, 0}));
        }

        struct Cycle
        {
            Held dir, target_dir, file;
            std::string from, to, data;
            usize step{};
        };

        std::array<Cycle, workers> cycles{};
        const auto name = [](char c, usize round, usize w)
        { return std::string(1, c) + std::to_string(round) + "-" + std::to_string(w); };
        usize completed = 0;
        for (usize round = 0; round < rounds; ++round)
        {
            for (int half = 0; half < 2; ++half)
            {
                for (usize w = 0; w < workers; ++w)
                {
                    auto& c = cycles[w];
                    c.dir = find(*root, "w" + std::to_string(w));
                    c.target_dir = half ? find(*root, "shared") : find(*root, "w" + std::to_string(w));
                    const u32 seed = u32(w * 1000003u + round * 7919u + half);
                    c.from = name(half ? 'x' : 'a', round, w);
                    c.to = half ? name('w', round, w) : name('b', round, w);
                    c.data = pattern(half ? 64 + seed % 2000 : 512 + seed % (6144 - 512), seed);
                    c.step = 0;
                }
                for (usize step = 0; step < 9; ++step)
                {
                    for (usize w = 0; w < workers; ++w)
                    {
                        auto& c = cycles[w];
                        const usize mid = c.data.size() / 2;
                        switch (step)
                        {
                            case 0:
                                c.file = make(*c.dir.node, c.from);
                                break;
                            case 1:
                                CHECK_OK(c.file->write(0, bytes(std::string_view(c.data).substr(0, mid))));
                                break;
                            case 2:
                                CHECK_OK(c.file->write(mid, bytes(std::string_view(c.data).substr(mid))));
                                break;
                            case 3:
                                CHECK_OK(c.file->sync());
                                break;
                            case 4:
                                c.file = Held();
                                break;
                            case 5:
                                CHECK_OK(c.dir->rename(c.from, *c.target_dir.node, c.to));
                                break;
                            case 6:
                                c.file = find(*c.target_dir.node, c.to);
                                CHECK(c.file);
                                break;
                            case 7:
                                CHECK(read_all(*c.file.node) == c.data);
                                c.file = Held();
                                break;
                            case 8:
                                CHECK_OK(c.target_dir->remove(c.to, false));
                                ++completed;
                                break;
                        }
                    }
                }
            }
        }
        CHECK_OK(filesystem.sync());
        std::printf("PASS durable interleave: %zu file cycles from %zu interleaved workers\n", completed, workers);
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "inline-zero")
    {
        auto& root = *filesystem.root();
        auto tiny = find(root, "tiny");
        CHECK(tiny && tiny->metadata().size == 40);
        auto filler = make(root, "filler");
        const auto free = root.filesystem_statistics();
        CHECK(free);
        write_all(*filler.node, 0, pattern(free.value().free_blocks * block_size, 91));
        CHECK_OK(filesystem.sync());
        const auto full = root.filesystem_statistics();
        CHECK(full && !full.value().free_blocks);
        CHECK_OK(tiny->truncate(0));
        CHECK(!tiny->metadata().blocks && !tiny->metadata().size);
        CHECK_OK(filesystem.sync());
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "inline")
    {
        // D11 inline_data, on a mke2fs -d tree (scripts/test_ext4_durable.py
        // applies the same steps to the host tree): every data change converts
        // the inline inode to an extent inode first.
        auto* root = filesystem.root();
        {
            auto a = find(*root, "a.txt");
            CHECK(a);
            CHECK_OK(a->write(a->metadata().size, bytes("+more")));
            auto b = find(*root, "b.txt");
            CHECK(b);
            CHECK_OK(b->write(10, bytes("X")));
            auto sub = find(*root, "sub");
            auto c = find(*sub.node, "c.txt");
            CHECK(c);
            CHECK_OK(c->truncate(10));
            auto mixed = find(*root, "mixed");
            auto f4 = make(*mixed.node, "f4");
            write_all(*f4.node, 0, "four");
            CHECK_OK(mixed->remove("f1", false));
            CHECK_OK(mixed->remove("f2", false));
            auto empty = find(*root, "empty");
            CHECK_OK(sub->rename("deeper", *empty.node, "deeper"));
        }
        CHECK_OK(root->remove("gone", true));
        CHECK_OK(filesystem.sync());
        for (const auto& line : tree(filesystem))
        {
            std::printf("%s\n", line.c_str());
        }
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "largedir")
    {
        // D11 largedir: enough 31-byte hard-link names in one directory to
        // outgrow a one-node-level htree on 1 KiB blocks, so the root gains
        // a second node level; then removals and lookups across the tree.
        CHECK(argc == 4);
        const usize count = std::strtoul(argv[3], nullptr, 10);
        auto* root = filesystem.root();
        CHECK(root->create_child("huge", {fs::NodeType::directory, 0755, 0, 0}));
        auto huge = find(*root, "huge");
        std::vector<std::string> targets;
        for (usize f = 0; f < 6; ++f)
        {
            targets.push_back("target-" + std::to_string(f));
            auto file = make(*huge.node, targets.back());
        }
        const auto name = [](usize i)
        {
            char buffer[40];
            std::snprintf(buffer, sizeof(buffer), "link-%07zu-%s", i, std::string(18, char('a' + i % 26)).c_str());
            return std::string(buffer);
        };
        for (usize i = 0; i < count; ++i)
        {
            auto target = find(*huge.node, targets[i % targets.size()]);
            CHECK_OK(huge->link(name(i), *target.node));
        }
        for (usize i = 0; i < count; i += 97)
        {
            CHECK_OK(huge->remove(name(i), false));
        }
        for (usize i = 1; i < count; i += 89)
        {
            if (i % 97)
            {
                CHECK(find(*huge.node, name(i)));
            }
        }
        CHECK_OK(filesystem.sync());
        std::printf(
            "PASS durable largedir: %zu links in one directory, every 97th removed, lookups across the tree\n",
            count
        );
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "linux-attributes")
    {
        // After the Linux gate's writes: one of two files sharing an EA block
        // (h_refcount 2) goes, the other grows; the block must stay with
        // refcount 1 and its checksum updated.
        auto* root = filesystem.root();
        auto dir = find(*root, "linux");
        CHECK(dir);
        {
            auto kept = find(*dir.node, "xattr-b");
            CHECK(kept);
            CHECK_OK(kept->write(kept->metadata().size, bytes("grown by the durable writer")));
        }
        CHECK_OK(dir->remove("xattr-a", false));
        CHECK_OK(filesystem.sync());
        for (const auto& line : tree(filesystem))
        {
            std::printf("%s\n", line.c_str());
        }
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "attributes")
    {
        // D11: files carrying extended-attribute blocks (set by debugfs) are
        // written, renamed, truncated and released; the blocks stay intact
        // until their inode goes, then return to the free pool.
        auto* root = filesystem.root();
        {
            // Handles go before the removals, or the inodes stay as orphans.
            auto big = find(*root, "big.bin");
            CHECK(big);
            CHECK_OK(big->write(big->metadata().size, bytes("attribute file grows")));
            auto sparse = find(*root, "sparse.bin");
            CHECK(sparse);
            CHECK_OK(sparse->truncate(block_size * 3 + 1));
        }
        CHECK_OK(root->rename("sparse.bin", *root, "sparse-renamed.bin"));
        CHECK_OK(root->remove("big.bin", false));
        CHECK_OK(root->remove("small.txt", false));
        CHECK_OK(root->remove("small-alias", false));
        CHECK_OK(root->remove("slow", false));
        CHECK_OK(filesystem.sync());
        std::printf("PASS durable attributes: EA-carrying files written, truncated, renamed and released\n");
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "age")
    {
        // D12: the housekeeping hook drives commit_due() with monotonic time;
        // an idle batch commits once it is batch_seconds old, an overwrite
        // that staged nothing still goes home, and a failing hook is dropped.
        struct Context
        {
            fs::Ext4FileSystem* filesystem;
            usize calls;
        } context{&filesystem, 0};

        fs::set_storage_housekeeping(
            [](void* raw, u64 now)
            {
                auto& c = *static_cast<Context*>(raw);
                ++c.calls;
                return c.filesystem->commit_due(now);
            },
            &context
        );
        constexpr u64 second = 1'000'000'000u;
        CHECK_OK(fs::run_storage_housekeeping(100 * second));
        const auto base = filesystem.durable_report().commits;
        auto* root = filesystem.root();
        {
            auto file = make(*root, "aged.txt");
            write_all(*file.node, 0, "batched by age");
        }
        CHECK(filesystem.durable_report().staged_blocks || filesystem.durable_report().dirty_pages);
        CHECK_OK(fs::run_storage_housekeeping(100 * second + second / 2)); // inside the interval: not called
        CHECK(context.calls == 1);
        CHECK_OK(fs::run_storage_housekeeping(103 * second));
        CHECK(context.calls == 2 && filesystem.durable_report().commits == base);
        CHECK_OK(fs::run_storage_housekeeping(105 * second + second / 10));
        auto report = filesystem.durable_report();
        CHECK(report.commits == base + 1 && !report.staged_blocks && !report.dirty_pages);
        // An overwrite inside an allocated block: dirty page only (write-back) or nothing staged.
        {
            auto file = find(*root, "aged.txt");
            CHECK_OK(file->write(0, bytes("BATCHED")));
        }
        CHECK_OK(fs::run_storage_housekeeping(106 * second));
        CHECK_OK(fs::run_storage_housekeeping(112 * second));
        report = filesystem.durable_report();
        CHECK(!report.staged_blocks && !report.dirty_pages);
        fs::set_storage_housekeeping(
            [](void*, u64) { return Status::io_error("injected housekeeping failure"); },
            nullptr
        );
        CHECK(fs::run_storage_housekeeping(200 * second).code() == StatusCode::io_error);
        CHECK_OK(fs::run_storage_housekeeping(300 * second)); // dropped after its failure
        fs::set_storage_housekeeping(nullptr, nullptr);
        std::printf(
            "PASS durable age: idle batch committed at 5 s by the housekeeping hook, overwrite written home, "
            "failing hook reported once and dropped (%llu commits)\n",
            static_cast<unsigned long long>(report.commits)
        );
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "freeze")
    {
        // The shutdown seal: refused while a root reference is held, then a
        // clean volume (journal empty, needs_recovery clear) with every page
        // home, and writes refused.
        auto reference = filesystem.retain_root();
        CHECK(reference && reference.value().valid());
        auto* root = filesystem.root();
        {
            auto file = make(*root, "sealed.txt");
            write_all(*file.node, 0, pattern(block_size * 3 + 11, 21));
        }
        CHECK(filesystem.freeze_clean().code() == StatusCode::busy);
        CHECK_OK(reference.value().release());
        constexpr std::string_view held_name = "open\"\nfile";
        auto orphan = make(*root, held_name);
        const auto ino = orphan->metadata().attributes.inode;
        CHECK_OK(orphan->write(0, bytes(pattern(4096, 29))));
        CHECK_OK(root->remove(held_name, false));
        CHECK_OK(orphan->truncate(100));
        const auto refused = filesystem.freeze_clean();
        CHECK(refused.code() == StatusCode::busy);
        CHECK(!filesystem.durable_report().frozen);
        auto retry = filesystem.retain_root();
        CHECK(retry && retry.value().release());
        CHECK_OK(orphan.node->release());
        orphan.node = nullptr;
        CHECK(refused.message() == "ext4 detached inode=" + std::to_string(ino) + " refs=1 file=\"open' file\"");
        CHECK_OK(filesystem.freeze_clean());
        const auto report = filesystem.durable_report();
        CHECK(report.frozen && !report.staged_blocks && !report.dirty_pages);
        CHECK(!root->create("refused", fs::NodeType::regular));
        auto file = find(*root, "sealed.txt");
        CHECK(file && read_all(*file.node) == pattern(block_size * 3 + 11, 21));
        CHECK(!filesystem.retain_root());
        {
            // An open file refuses the seal, but a disk that fails meanwhile
            // is what the caller must learn: waiting for the file is no use.
            RecordingDevice broken(disk.image());
            fs::Ext4FileSystem volume;
            CHECK_OK(volume.mount(broken, options(true)));
            auto open = make(*volume.root(), "open");
            CHECK_OK(open->write(0, bytes(pattern(4096, 31))));
            CHECK_OK(volume.root()->remove("open", false));
            broken.fail_write_after(0);
            CHECK(volume.freeze_clean().code() == StatusCode::io_error);
            CHECK(!volume.retain_root() && !volume.durable_report().frozen);
        }
        std::printf("PASS durable freeze: refused while referenced, sealed clean, writes refused afterwards\n");
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "enospc")
    {
        // Operations fail inside a batch: the failed parts are undone, the
        // batch's successful operations and completed pages stay.
        auto* root = filesystem.root();
        {
            auto before = make(*root, "before");
            write_all(*before.node, 0, "kept");
        }
        auto big = make(*root, "big");
        usize written = 0;
        const auto chunk = pattern(block_size, 3);
        auto sparse = make(*root, "sparse");
        for (usize i = 0; i < 4; ++i)
        {
            write_all(*sparse.node, 2 * i * block_size, chunk);
        }
        auto reserve = make(*root, "reserve");
        write_all(*reserve.node, 0, chunk);
        Status failure{};
        for (;;)
        {
            auto status = big->write(written, bytes(chunk));
            if (!status)
            {
                failure = status;
                break;
            }
            written += chunk.size();
        }
        CHECK(failure.code() == StatusCode::no_space);
        CHECK(big->metadata().size == written);
        CHECK(!root->create_symlink("name-too-big", std::string(block_size - 1, 'x'), 0, 0));
        CHECK(!root->create_child("before", {fs::NodeType::regular, 0644, 0, 0}));
        CHECK_OK(filesystem.sync());
        CHECK_OK(reserve->truncate(0));
        // Only the pending free can supply this directory, then the long link.
        make(*root, "last-dir", fs::NodeType::directory);
        CHECK_OK(filesystem.sync());
        CHECK_OK(root->remove("last-dir", true));
        CHECK_OK(root->create_symlink("last-link", std::string(90, 'x'), 0, 0));
        CHECK_OK(root->remove("last-link", false));
        // The fifth extent needs both the last data block and a new tree block.
        CHECK_OK(filesystem.sync());
        const auto stats = root->filesystem_statistics();
        CHECK(stats && stats.value().free_blocks == 1);
        usize offset = 8 * block_size;
        auto result = sparse->write_some(offset, bytes(chunk), false);
        CHECK(!result && result.status().code() == StatusCode::no_space);
        CHECK(sparse->metadata().size == 7 * block_size);
        write_all(*reserve.node, 0, chunk);
        CHECK_OK(big->truncate(written / 2));
        {
            auto after = make(*root, "after");
            write_all(*after.node, 0, "also kept");
        }
        CHECK_OK(filesystem.sync());
        const auto report = filesystem.durable_report();
        std::printf(
            "PASS durable enospc: %zu bytes before ENOSPC, %llu operations undone inside batches\n",
            written,
            static_cast<unsigned long long>(report.aborted_operations)
        );
        CHECK(report.aborted_operations >= 1);
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "enospc-verify")
    {
        auto* root = filesystem.root();
        auto before = find(*root, "before");
        auto after = find(*root, "after");
        auto big = find(*root, "big");
        CHECK(before && read_all(*before.node) == "kept" && after && read_all(*after.node) == "also kept" && big);
        const auto contents = read_all(*big.node);
        const auto chunk = pattern(block_size, 3);
        for (usize at = 0; at + block_size <= contents.size(); at += block_size)
        {
            CHECK(contents.substr(at, block_size) == chunk);
        }
        std::printf("PASS durable enospc-verify: %zu bytes of big read back\n", contents.size());
        return 0;
    }
    if (mode == "extend")
    {
        extend(filesystem);
        std::printf("PASS durable extend: 400 inserts and 134 removals in the indexed directory\n");
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "write")
    {
        workload(filesystem, block_size);
        verify(filesystem, block_size);
        const auto after = filesystem.durable_report();
        std::printf(
            "PASS durable write: %llu transactions, %zu device writes, %zu flushes\n",
            static_cast<unsigned long long>(after.commits),
            disk.writes(),
            disk.flushes()
        );
        save(argv[1], disk.image());
        return 0;
    }
    if (mode == "verify" || mode == "readonly")
    {
        verify(filesystem, block_size);
        if (mode == "readonly")
        {
            CHECK(!filesystem.root()->create("forbidden", fs::NodeType::regular));
            CHECK(!disk.writes());
        }
        std::printf("PASS durable %s: contents, htree names, extent trees and symlinks read back\n", mode.c_str());
        if (mode == "verify")
        {
            save(argv[1], disk.image());
        }
        return 0;
    }
    std::fprintf(stderr, "unknown mode\n");
    return 2;
}
