// Two mounted volumes over one raw queue. The controller answers busy as the
// NVMe, AHCI, virtio and USB drivers do: for a taken gate, for full slots and
// for a barrier or a synchronous call beside any other request. A finished
// request keeps its slot until its owner polls it. Host threads stand in for
// CPUs. No transport or guest executes.
#include "../../src/fs/split_sync.hpp"
#include "media_images.hpp"
#include "ok/block/sessions.hpp"
#include "ok/fs/ext4/journal.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/fs/fat_fs.hpp"
#include "ok/fs/simplefs.hpp"
#include "ok/fs/storage.hpp"
#include "ok/memory/physical_map.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <unistd.h>

namespace
{
constexpr usize megabyte = 1024 * 1024;

// Depth zero is a host controller without tagged I/O.
struct Controller
{
    struct Item
    {
        u64 tag{};
        const void* owner{};
        driver::BlockTransfer transfer{};
        unsigned delay{};
    };

    explicit Controller(usize slots)
        : depth(slots)
    {
    }

    const usize depth;
    std::mutex gate;
    std::vector<Item> live;
    u64 tags{};
    usize calls{};
    // Refusals that met a volume with no request of its own.
    std::atomic<usize> starved{};
};

enum class Fault
{
    none,
    write,
    removed
};

class Port final
    : public driver::BlockDevice
    , public driver::BlockQueue
{
public:
    Port(Controller& controller, Disk& media)
        : controller_(controller)
        , media_(media)
    {
    }

    std::atomic<Fault> fault{};

    driver::BlockGeometry geometry() const override
    {
        return media_.geometry();
    }

    driver::BlockQueue* block_queue() override
    {
        return controller_.depth ? this : nullptr;
    }

    driver::BlockLimits limits() const override
    {
        return {controller_.depth, 8192, true};
    }

    Result<u64> submit(driver::BlockTransfer transfer) override
    {
        const std::unique_lock lock(controller_.gate, std::try_to_lock);
        if (!lock)
        {
            return Status::busy("request gate");
        }
        if (fault == Fault::removed)
        {
            return Status::no_device();
        }
        auto& live = controller_.live;
        const bool fenced = !live.empty() && (transfer.barrier() || live.front().transfer.barrier());
        if (fenced || live.size() == controller_.depth)
        {
            controller_.starved += !mine();
            return Status::would_block("queue full or fenced");
        }
        live.push_back({++controller_.tags, this, transfer, 2});
        return controller_.tags;
    }

    Result<bool> poll_tag(u64 tag) override
    {
        const std::unique_lock lock(controller_.gate, std::try_to_lock);
        if (!lock)
        {
            return false;
        }
        auto& live = controller_.live;
        const auto item = std::ranges::find(live, tag, &Controller::Item::tag);
        CHECK(item != live.end() && item->owner == this);
        if (fault != Fault::removed && item->delay--)
        {
            return false;
        }
        const auto transfer = item->transfer;
        live.erase(item);
        using Kind = driver::BlockTransfer::Kind;
        const auto status = transfer.kind == Kind::read    ? perform(false, [&] { return read(transfer); })
                            : transfer.kind == Kind::write ? perform(true, [&] { return write(transfer); })
                                                           : perform(false, [&] { return media_.flush(); });
        return status ? Result<bool>{true} : Result<bool>{status};
    }

    Status read_blocks(u64 first, std::span<B> out) override
    {
        return synchronous(false, [&] { return media_.read_blocks(first, out); });
    }

    Status prepare_write(u64 first, usize bytes) override
    {
        return synchronous(false, [&] { return media_.prepare_write(first, bytes); });
    }

    Status write_blocks(u64 first, std::span<const B> in) override
    {
        return synchronous(true, [&] { return media_.write_blocks(first, in); });
    }

    Status flush() override
    {
        return synchronous(false, [&] { return media_.flush(); });
    }

private:
    bool mine() const
    {
        return std::ranges::any_of(controller_.live, [&](const auto& item) { return item.owner == this; });
    }

    Status read(const driver::BlockTransfer& transfer)
    {
        return media_.read_blocks(transfer.first_block, transfer.out);
    }

    Status write(const driver::BlockTransfer& transfer)
    {
        return media_.write_blocks(transfer.first_block, transfer.in);
    }

    template <typename Action>
    Status perform(bool writes, Action action)
    {
        const auto state = fault.load();
        if (state == Fault::removed)
        {
            return Status::no_device();
        }
        return state == Fault::write && writes ? Status::io_error("medium error") : action();
    }

    template <typename Action>
    Status synchronous(bool writes, Action action)
    {
        const std::unique_lock lock(controller_.gate, std::try_to_lock);
        if (!lock)
        {
            return Status::busy("request gate");
        }
        // Without tags, another class driver holds the bus at every other call.
        if (controller_.depth ? !controller_.live.empty() : ++controller_.calls % 2)
        {
            CHECK(!mine());
            ++controller_.starved;
            return Status::busy("tagged I/O active");
        }
        return perform(writes, action);
    }

    Controller& controller_;
    Disk& media_;
};

void session_requests(usize depth)
{
    Controller controller(depth);
    Disk disk(32);
    Port port(controller, disk);
    block::BlockSessions<1> service;
    block::BlockSessions<1>::Session session;
    auto key = service.register_device(port, 1);
    CHECK(key && service.acquire(key.value(), {5, 12}, block::SessionAccess::writable, session));

    // A parked peer owns the only raw slot. Only polling it can free the slot.
    Disk other(32);
    Port peer(controller, other);
    std::array<B, 512> scratch{}, bytes{};
    block::Batch batch;
    auto poll = [&] { batch.poll(peer, true); };
    block::SlotHolder holder;
    holder.join([](void* p) { (*static_cast<decltype(poll)*>(p))(); }, &poll);
    const auto occupy = [&]
    {
        if (depth)
        {
            batch.reset();
            CHECK(batch.add({driver::BlockTransfer::Kind::read, 1, scratch}));
            CHECK(!batch.poll(peer));
        }
    };
    bytes.front() = B{42};
    occupy();
    CHECK(session.write_blocks(2, bytes));
    CHECK(disk[7].front() == B{42});
    occupy();
    CHECK(session.flush());
    occupy();
    bytes.fill({});
    CHECK(session.read_blocks(2, bytes) && bytes.front() == B{42});
    auto report = session.report().value();
    CHECK(report.reads == 1 && report.writes == 1 && report.flushes == 1);
    CHECK(report.completed_reads == 1 && report.completed_writes == 1 && report.completed_flushes == 1);
    CHECK(!report.in_flight && !report.pending_writes && controller.starved >= 3);
    CHECK(disk.writes == 1 && disk.reads == 1 && disk.flushes == 1);

    // Guarded I/O always uses the synchronous raw method, even with tags.
    struct Guard
    {
        Status in_flight_exact(block::BlockSessions<1>::Session& active)
        {
            const auto progress = active.report().value();
            CHECK(progress.in_flight && progress.reads == 2 && progress.completed_reads == 1);
            return {};
        }
    } guard;

    occupy();
    CHECK(session.read_blocks_guarded(2, bytes, guard));
    CHECK(session.report().value().completed_reads == 2 && disk.reads == 2);
    occupy();
    port.fault = Fault::write;
    CHECK(session.write_blocks(2, bytes).code() == StatusCode::io_error);
    report = session.report().value();
    CHECK(report.state == block::DeviceState::quarantined && report.first_error == StatusCode::io_error);
    CHECK(report.writes == 2 && report.completed_writes == 1 && controller.live.empty());
    CHECK(controller.tags == depth * 9 && !block::contention.waiters.load());
}

void revoked_guard()
{
    Controller controller(0);
    Disk disk(32);
    Port port(controller, disk);
    block::BlockSessions<1> service;
    block::BlockSessions<1>::Session session;
    auto key = service.register_device(port, 1);
    CHECK(key && service.acquire(key.value(), {0, 32}, block::SessionAccess::readonly, session));

    struct Guard
    {
        bool revoked{};

        Status in_flight_exact(block::BlockSessions<1>::Session&)
        {
            return revoked ? Status::busy("lost authority") : Status{};
        }
    } guard;

    block::SlotHolder holder;
    holder.join([](void* p) { static_cast<Guard*>(p)->revoked = true; }, &guard);
    std::array<B, 512> bytes{};
    CHECK(session.read_blocks_guarded(0, bytes, guard).code() == StatusCode::busy);
    const auto report = session.report().value();
    CHECK(guard.revoked && controller.calls == 1 && !disk.reads);
    CHECK(report.state == block::DeviceState::quarantined && !report.in_flight && !report.completed_reads);
}

void synchronous_providers()
{
    Controller controller(0);
    Disk disk(4096);
    Port port(controller, disk);
    SimpleDiskFileSystem simple;
    CHECK(simple.format(port, "queue") && simple.mount(port));
    CHECK(disk.writes == simplefs_data_start_block);
    CHECK(simple.create("sample", NodeType::regular));
    std::array<B, 512> bytes{};
    bytes.front() = B{73};
    CHECK(simple.write_file("sample", bytes));
    bytes.fill({});
    CHECK(simple.read_file_into("sample", bytes) && bytes.front() == B{73});

    BlockCache cache;
    CHECK(cache.attach(port));
    {
        // A waiter must let the peer inspect the cache without taking a held lock.
        block::SlotHolder holder;
        holder.join([](void* p) { CHECK(!static_cast<BlockCache*>(p)->stats().errors); }, &cache);
        CHECK(cache.read_block(15, bytes) && cache.write_block(15, bytes));
    }
    CHECK(cache.stats().read_requests == 1 && cache.stats().write_requests == 1 && cache.stats().misses == 1);
    CHECK(!cache.stats().errors && cache.stats().device_reads == 1 && cache.stats().device_writes == 1);
    port.fault = Fault::write;
    CHECK(cache.write_block(15, bytes).code() == StatusCode::io_error && cache.stats().errors == 1);
    port.fault = Fault::none;

    Ext4RecoveryBinding binding;
    CHECK(binding.inspect(port, {0, disk.blocks}).code() == StatusCode::unsupported);
    auto io = jbd2::RecoveryIo::open(port, {0, 2048, 1024, 1024, 1024});
    std::array<u8, 1024> data{};
    CHECK(io && io.value().read_block(0, data) && io.value().write_block(8, data) && io.value().flush());
    port.fault = Fault::removed;
    CHECK(io.value().flush().code() == StatusCode::no_device && !block::contention.waiters.load());
}

memory::MemoryManager& pages()
{
    using namespace memory;
    alignas(4096) static std::array<B, 8 * megabyte> ram{};
    static MemoryManager manager;
    static const bool ready = []
    {
        PhysicalMemoryMap map;
        return map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable}, MapSource::fdt)
               && map.normalize(4096) && manager.initialize(map, 4096) && manager.initialize_objects();
    }();
    CHECK(ready);
    return manager;
}

enum class Kind
{
    ext4,
    fat,
    exfat
};

const char* ext4_image{};

Disk medium(Kind kind)
{
    if (kind != Kind::ext4)
    {
        return kind == Kind::fat ? fat32() : exfat();
    }
    std::ifstream file(ext4_image, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(file), {}};
    CHECK(!bytes.empty() && bytes.size() % 512 == 0);
    Disk disk(bytes.size() / 512);
    for (usize at = 0; at < bytes.size(); at += 512)
    {
        if (std::any_of(&bytes[at], &bytes[at] + 512, [](char c) { return c; }))
        {
            std::memcpy(disk[at / 512].data(), &bytes[at], 512);
        }
    }
    return disk;
}

struct Volume
{
    Volume(Kind type, driver::BlockDevice& device)
        : kind(type)
    {
        if (kind == Kind::ext4)
        {
            fs::Ext4MountOptions options{true, fs::Ext4TimestampPolicy::unqualified};
            options.batch_operations = 32;
            options.page_memory = &pages();
            options.cache_pages = 64;
            CHECK(ext4.mount(device, options));
            root = ext4.root();
        }
        else
        {
            CHECK(fat.mount(device, true, {.memory = &pages()}));
            root = fat.root();
        }
    }

    Node& file()
    {
        if (!root->lookup("data"))
        {
            CHECK(root->create("data", NodeType::regular));
        }
        auto* found = root->lookup("data");
        CHECK(found);
        return *found;
    }

    Kind kind;
    fs::Ext4FileSystem ext4;
    fs::FatFileSystem fat;
    Node* root{};
};

Data contents(unsigned seed)
{
    Data data(12 * 4096);
    for (usize i = 0; i < data.size(); ++i)
    {
        data[i] = B(i / 7 + i / 4096 + seed * 31);
    }
    return data;
}

void verify(Kind kind, Disk& media, const Data& expected)
{
    Controller alone(3);
    Port port(alone, media);
    const auto volume = std::make_unique<Volume>(kind, port);
    Data found(expected.size());
    for (usize at = 0; at < found.size(); at += 4096)
    {
        const auto got = volume->file().read(at, 4096);
        CHECK(got && got.value().size == 4096);
        std::memcpy(found.data() + at, got.value().data.data(), 4096);
    }
    CHECK(found == expected);
}

// A sync that may park with its requests in flight.
Status split_sync(Node& file, SyncTicket& ticket)
{
    const SyncScope scope(&file, ticket);
    return file.sync();
}

// No other CPU exists here: a wait that only spins would never end.
void one_cpu(usize depth, Kind other, Fault fault)
{
    Controller controller(depth);
    auto first = medium(Kind::ext4), second = medium(other);
    Port left(controller, first), right(controller, second);
    const auto parked = std::make_unique<Volume>(Kind::ext4, left);
    const auto active = std::make_unique<Volume>(other, right);
    auto &a = parked->file(), &b = active->file();
    CHECK(parked->root->sync() && active->root->sync());
    const auto old = contents(1), data = contents(2);
    CHECK(a.write(0, old));
    SyncTicket ticket;
    CHECK(split_sync(a, ticket).code() == StatusCode::would_block && ticket.waiting && !controller.live.empty());
    controller.starved = 0;
    left.fault = fault;
    CHECK(b.write(0, data) && b.sync());
    CHECK(controller.starved);
    CHECK(controller.live.empty());

    if (other == Kind::ext4)
    {
        // Both park. Either order of turns gets both through.
        CHECK(b.write(0, old));
        SyncTicket peer;
        CHECK(split_sync(b, peer).code() == StatusCode::would_block);
        for (usize turn = 0; ticket.mount || peer.mount; ++turn)
        {
            CHECK(turn < 10000);
            if (ticket.mount)
            {
                const auto status = ticket.poll();
                CHECK(ticket.mount || status.ok() == (fault == Fault::none));
            }
            if (peer.mount)
            {
                const auto status = peer.poll();
                CHECK(peer.mount || status);
            }
        }
        CHECK(b.write(0, data) && b.sync());
    }
    else
    {
        CHECK(ticket.poll(true).ok() == (fault == Fault::none));
    }
    CHECK(controller.live.empty() && !block::contention.waiters.load());
    CHECK(a.sync().ok() == (fault == Fault::none));
    verify(other, second, data);
    if (fault == Fault::none)
    {
        verify(Kind::ext4, first, old);
    }
}

// Returns how often a volume was refused with nothing in flight.
usize two_cpus(usize depth, Kind failing, Kind other, Fault fault)
{
    constexpr unsigned rounds = 24;
    Controller controller(depth);
    auto first = medium(failing), second = medium(other);
    Port left(controller, first), right(controller, second);
    const auto one = std::make_unique<Volume>(failing, left);
    const auto two = std::make_unique<Volume>(other, right);
    controller.starved = 0;
    std::atomic<unsigned> ready{};
    std::atomic<unsigned> progress{};
    const auto run = [&](Volume& volume, unsigned cpu, bool fails)
    {
        const smp::ScopedHostedCpu current(cpu);
        auto& file = volume.file();
        ++ready;
        while (ready != 2)
        {
            std::this_thread::yield();
        }
        Status status{};
        for (unsigned round = 0; round < rounds && status; ++round)
        {
            if (fails && round == rounds / 2)
            {
                left.fault = fault;
            }
            status = file.write(0, contents(round));
            if (!status)
            {
                break;
            }
            SyncTicket ticket;
            status = round % 2 ? split_sync(file, ticket) : file.sync();
            while (ticket.mount)
            {
                std::this_thread::yield();
                status = ticket.poll();
            }
            if (!fails)
            {
                ++progress;
            }
        }
        CHECK(status.ok() == (!fails || fault == Fault::none));
        CHECK(!smp::lock_violation_count(cpu));
    };
    std::thread peer([&] { run(*one, 1, true); });
    run(*two, 0, false);
    peer.join();
    CHECK(progress == rounds && controller.live.empty() && !block::contention.waiters.load());
    verify(other, second, contents(rounds - 1));
    if (fault == Fault::none)
    {
        verify(failing, first, contents(rounds - 1));
    }
    return controller.starved;
}
} // namespace

int main(int argc, char** argv)
{
    CHECK(argc == 2);
    ext4_image = argv[1];
    // A volume that waits for ever must not hold up the caller.
    alarm(240);
    session_requests(0);
    session_requests(1);
    revoked_guard();
    synchronous_providers();
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    constexpr std::array faults{Fault::none, Fault::write, Fault::removed};
    for (const usize depth : {1u, 2u, 32u})
    {
        for (const auto fault : faults)
        {
            for (const auto other : {Kind::ext4, Kind::fat, Kind::exfat})
            {
                one_cpu(depth, other, fault);
            }
        }
        std::printf("shared queue depth=%zu one CPU passed\n", depth);
    }
    for (const usize depth : {0u, 1u, 2u, 32u})
    {
        usize starved{};
        for (const auto fault : faults)
        {
            starved += two_cpus(depth, Kind::ext4, Kind::ext4, fault);
            for (const auto other : {Kind::fat, Kind::exfat})
            {
                starved += two_cpus(depth, Kind::ext4, other, fault);
                starved += two_cpus(depth, other, Kind::ext4, fault);
            }
        }
        // One pair may take turns by chance, but not every pair.
        CHECK(starved);
        std::printf("shared queue depth=%zu two CPUs passed, starved=%zu\n", depth, starved);
    }
}
