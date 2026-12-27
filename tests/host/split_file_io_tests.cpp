// Hosted entry, scheduler and user-copy model. No guest execution.
#define OK_NATIVE_MODEL_MEMORY_BYTES 65536
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/memory/physical_map.hpp"

#include <memory>
#include <vector>

namespace ok::arch
{
Result<time::RealtimeSample> realtime_sample()
{
    return Status::not_initialized();
}
} // namespace ok::arch

namespace
{
namespace io = native::file_io;
constexpr usize page = sched::pipe_capacity;
constexpr uptr input = hw::user_begin + 3 * page, output = input + 5 * page;
using N = syscall::Number;

struct File final : fs::Node
{
    std::array<std::byte, 8 * page> bytes{};
    usize size{};
    u64 cost{2'000'000};
    bool fail{};
    sched::SchedulerState* kill_during_write{};

    std::string_view name() const override
    {
        return "slices";
    }

    bool concurrent_io() const override
    {
        return true;
    }

    fs::Metadata metadata() const override
    {
        fs::Metadata info{};
        info.size = size;
        return info;
    }

    fs::Node* lookup(std::string_view) override
    {
        return nullptr;
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported();
    }

    Status chmod(u32) override
    {
        return Status::unsupported();
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported();
    }

    Result<fs::FileBuffer> read(usize at, usize count) const override
    {
        mock::now += cost;
        fs::FileBuffer result{};
        if (at < size)
        {
            result.size = std::min(count, size - at);
            std::memcpy(result.data.data(), bytes.data() + at, result.size);
        }
        return result;
    }

    Status write(usize at, std::span<const std::byte> in) override
    {
        mock::now += cost;
        if (fail || at + in.size() > bytes.size())
        {
            return Status::no_space();
        }
        std::memcpy(bytes.data() + at, in.data(), in.size());
        size = std::max(size, at + in.size());
        if (auto* scheduler = std::exchange(kill_during_write, nullptr))
        {
            static_cast<void>(scheduler->request_group_exit(scheduler->current_thread()->owner, {0, 9}));
        }
        return {};
    }
};

std::byte* user(uptr address)
{
    return mock::memory.data() + address - hw::user_begin;
}

void exercise(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& process = *scheduler.find(pid);
    auto& first = process.leader();
    File file;
    const auto open = [&](i32 fd)
    {
        const auto id = scheduler.allocate_description(
            {.readable = true, .writable = true, .flags = posix::o_APPEND, .node = &file}
        );
        CHECK(id && scheduler.install_descriptor(process.resources(), fd, id.value()));
        return static_cast<uptr>(fd);
    };
    const uptr fd = open(4), other = open(5);
    const auto dup = kernel.posix().duplicate(fd);
    CHECK(dup);
    const auto id = process.fd_table().entry(fd)->description;
    auto* original = scheduler.open_description(id);
    auto* independent = scheduler.open_description(process.fd_table().entry(other)->description);

    const auto submit =
        [&](sched::ThreadControlBlock& t, N number, uptr descriptor, uptr address, uptr count, uptr offset = 0)
    {
        activate(kernel, pid, t.tid);
        t.syscall_pending = true;
        bool complete = true;
        auto result =
            native::dispatch(kernel, pid, {static_cast<uptr>(number), {descriptor, address, count, offset}}, complete);
        t.syscall_pending = !complete;
        CHECK(kernel.posix().activate(0));
        return result;
    };
    const auto resume = [&](sched::ThreadControlBlock& t, io::Request& request)
    {
        activate(kernel, pid, t.tid);
        scheduler.settle_wait_links(0);
        bool complete = true;
        const auto result = io::resume(kernel, process, t, request, complete);
        t.syscall_pending = !complete;
        CHECK(kernel.posix().activate(0));
        return result;
    };

    std::memset(user(input), 'A', 3 * page);
    std::memset(user(output), 'B', 2 * page);
    CHECK(submit(first, N::write, fd, input, 3 * page) == 3 * page && !first.syscall_pending);
    file.size = 0;
    const auto tid = peer(kernel, pid);
    auto& second = *scheduler.find_thread(pid, tid);
    auto& a = io::requests[process.thread_index(first)];
    auto& b = io::requests[process.thread_index(second)];
    file.cost = 600'000;
    CHECK(submit(first, N::write, fd, input, 3 * page) == 3 * page && !first.syscall_pending);
    file.size = 0;
    file.cost = 2'000'000;
    const std::array<native::PipeVector, 4> vectors{
        {{input, 17}, {0, 0}, {input + 17, page}, {input + 17 + page, page - 17}}
    };
    std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
    CHECK(submit(first, N::writev, fd, info_address, 4) == 0 && a.progress.done == page && a.progress.index == 2);
    CHECK(!scheduler.position_lock(original)->owned_by_current_cpu() && first.queued_cpu == 0);
    std::memset(user(info_address), 0xff, sizeof(vectors));
    CHECK(submit(second, N::write, other, output, 2 * page) == 0 && b.ticket.thread == tid && !b.owns);
    CHECK(second.state == sched::ProcessState::blocked && !second.probe);
    activate(kernel, pid, pid);
    CHECK(kernel.posix().duplicate_to(other, fd));
    CHECK(kernel.posix().fcntl(dup.value(), posix::f_SETFL, 0));
    CHECK(kernel.posix().activate(0));
    // A caught signal stays pending through the final slice.
    action(kernel, pid, handler);
    auto* queue = native::private_signal_queue(first);
    CHECK(
        queue && queue->enqueue({sigchld, -6, static_cast<u32>(pid), 0}) == native::PrivateSignalQueue::Enqueue::queued
    );
    native::private_signal_probe(kernel, process);
    CHECK(native::step(kernel));
    CHECK(!first.syscall_pending && first.native_frame.registers[14] == 2 * page && queue->maybe_pending());
    CHECK(second.queued_cpu == 0 && !second.wait_registration.active());
    CHECK(original->offset == 2 * page && independent->offset == 0);
    CHECK(resume(second, b) == 0 && b.progress.done == page);
    CHECK(resume(second, b) == 2 * page && file.size == 4 * page);
    CHECK(!std::memcmp(file.bytes.data(), user(input), 2 * page));
    CHECK(!std::memcmp(file.bytes.data() + 2 * page, user(output), 2 * page));

    const uptr shared = dup.value();
    original->offset = 0;
    CHECK(submit(first, N::read, shared, output, 2 * page) == 0 && a.progress.done == page);
    CHECK(submit(second, N::lseek, shared, 7, 0) == 0 && b.ticket.thread == tid);
    mock::write_forbidden = output + page;
    CHECK(resume(first, a) == page && original->offset == page);
    mock::write_forbidden = 0;
    CHECK(resume(second, b) == 7 && original->offset == 7);

    std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
    original->offset = 0;
    CHECK(submit(first, N::readv, shared, info_address, 4) == 0 && a.progress.done == page);
    CHECK(resume(first, a) == 2 * page && original->offset == 2 * page);
    CHECK(submit(first, N::pread64, shared, output, 2 * page, 2 * page) == 0 && a.progress.done == page);
    CHECK(resume(first, a) == 2 * page && original->offset == 2 * page && *user(output + page) == std::byte{'B'});
    CHECK(submit(first, N::pwrite64, shared, input, 2 * page, 3 * page) == 0 && a.progress.done == page);
    file.fail = true;
    CHECK(resume(first, a) == page && original->offset == 2 * page && !io::owners);
    file.fail = false;

    // Linux pwrite64 snapshots append once and never moves f_pos.
    activate(kernel, pid, pid);
    CHECK(kernel.posix().fcntl(shared, posix::f_SETFL, posix::o_APPEND));
    {
        auto pin = kernel.posix().pin(shared);
        bool complete = true;
        const native::lu::Call call{.arguments = {shared, input, 2 * page, 0}, .argument_count = 4};
        CHECK(
            io::linux_offset<
                native::lu::Profile::x86_64>(kernel, process, pin, shared, call, false, false, true, complete)
            == 0
        );
        CHECK(!complete && a.progress.done == page && a.progress.append);
        first.syscall_pending = true;
    }
    CHECK(kernel.posix().fcntl(shared, posix::f_SETFL, 0));
    CHECK(kernel.posix().activate(0));
    CHECK(resume(first, a) == 2 * page && file.size == 6 * page && original->offset == 2 * page);
    CHECK(!std::memcmp(file.bytes.data() + 4 * page, user(input), 2 * page));

    // Exec must thaw the group before parsing even a bad path.
    CHECK(submit(first, N::write, shared, input, 2 * page) == 0 && a.progress.done == page);
    CHECK(submit(second, N::execve, 0, 0, 0) == 0 && second.syscall_pending);
    CHECK(!scheduler.frozen(pid) && second.wait_registration.active());
    CHECK(resume(first, a) == 2 * page && !second.wait_registration.active());
    CHECK(submit(second, N::execve, 0, 0, 0) < 0 && !second.syscall_pending);

    // A fatal exit while parked must retire the counted pin and writer.
    CHECK(submit(first, N::write, shared, input, 3 * page) == 0 && a.progress.done == page);
    static_cast<void>(scheduler.request_group_exit(pid, {0, 9}));
    CHECK(native::step(kernel));
    CHECK(!io::owners && !native::file_request_count());
    CHECK(!scheduler.open_description(id));
    release(kernel, pid);
}

// Trap both writers through the actual Linux routing and step loop.
void scheduled_writers(Kernel& kernel)
{
    File file;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    auto& first = p.leader();
    auto& second = *s.find_thread(pid, peer(kernel, pid));
    const auto id =
        s.allocate_description({.readable = true, .writable = true, .flags = posix::o_APPEND, .node = &file});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
    std::memset(user(input), 'A', 3 * page);
    std::memset(user(output), 'B', 3 * page);
    *user(site) = std::byte{0x0f};
    *user(site + 1) = std::byte{0x05};
    const auto prepare = [](auto& t, u64 number, uptr address)
    {
        auto& f = t.native_frame;
        f.pc = site + 2;
        f.registers[14] = number;
        f.registers[9] = 4;
        f.registers[10] = address;
        f.registers[11] = 3 * page;
    };
    prepare(first, 1, input);
    prepare(second, 18, output);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto entries = mock::entries;
    CHECK(native::step(kernel) && file.size == page && mock::entries == entries + 1);
    CHECK(native::step(kernel) && file.size == page && mock::entries == entries + 2);
    CHECK(first.syscall_pending && second.syscall_pending);
    CHECK((first.wait_registration.active() != second.wait_registration.active()) && io::owners);
    CHECK(
        !smp::kernel_lock.owned_by_current_cpu()
        && !s.position_lock(s.open_description(id.value()))->owned_by_current_cpu()
    );
    mock::entry_trap = {hw::TrapKind::timer};
    for (usize turn = 0; turn < 16 && (first.syscall_pending || second.syscall_pending); ++turn)
    {
        CHECK(native::step(kernel));
    }
    CHECK(!first.syscall_pending && !second.syscall_pending && !io::owners && !native::file_request_count());
    CHECK(first.native_frame.registers[14] == 3 * page && second.native_frame.registers[14] == 3 * page);
    CHECK(file.size == 6 * page);
    const bool first_won = file.bytes.front() == std::byte{'A'};
    CHECK(!std::memcmp(file.bytes.data(), user(first_won ? input : output), 3 * page));
    CHECK(!std::memcmp(file.bytes.data() + 3 * page, user(first_won ? output : input), 3 * page));
    CHECK(s.open_description(id.value())->offset == (first_won ? 3 : 6) * page);
    release(kernel, pid);
}

void partial_exit(Kernel& kernel)
{
    File file;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    const auto id = s.allocate_description({.writable = true, .node = &file});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
    activate(kernel, pid, pid);
    file.kill_during_write = &s;
    bool complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, 3 * page}}, complete) == page && complete);
    CHECK(file.size == page && s.open_description(id.value())->offset == page);
    CHECK(!io::owners && !native::file_request_count());
    CHECK(kernel.posix().activate(0) && native::step(kernel));
    CHECK(!s.open_description(id.value()));
    release(kernel, pid);
}

void sibling_exec(Kernel& kernel)
{
    struct ModelEntropy final : driver::EntropySource
    {
        Status fill(std::span<std::byte> out) override
        {
            std::fill(out.begin(), out.end(), std::byte{17});
            return {};
        }
    };

    static ModelEntropy entropy;
    kernel.posix().set_entropy_source(&entropy);
    // An ELF64 model image with separate code and data pages.
    std::array<std::byte, 4112> elf{};
    const auto put = [&](usize at, u64 value, usize width)
    {
        for (usize i = 0; i < width; ++i)
        {
            elf[at + i] = static_cast<std::byte>(value >> (8 * i));
        }
    };
    put(0, 0x03010102464c457fULL, 8);
    put(16, 2, 2);
    put(18, 62, 2);
    put(20, 1, 4);
    put(24, hw::user_begin + 256, 8);
    put(32, 64, 8);
    put(52, 64, 2);
    put(54, 56, 2);
    put(56, 2, 2);
    for (usize i = 0; i < 2; ++i)
    {
        const auto at = 64 + i * 56;
        put(at, 1, 4);
        put(at + 4, i ? 6 : 5, 4);
        put(at + 8, i * 4096, 8);
        put(at + 16, hw::user_begin + i * 4096, 8);
        put(at + 24, hw::user_begin + i * 4096, 8);
        put(at + 32, i ? 16 : 512, 8);
        put(at + 40, 4096, 8);
        put(at + 48, 4096, 8);
    }
    constexpr char path[] = "/split-exec";
    CHECK(kernel.vfs().create_readonly_file(path, elf));
    std::memcpy(user(info_address), path, sizeof(path));
    File file;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    const auto tid = peer(kernel, pid);
    const auto before = p.resources().native_space.root;
    const auto id = s.allocate_description({.readable = true, .writable = true, .node = &file});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
    activate(kernel, pid, pid);
    bool complete = true;
    p.leader().syscall_pending = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, 2 * page}}, complete) == 0 && !complete);
    const auto replace = [&]
    {
        activate(kernel, pid, tid);
        complete = true;
        CHECK(native::dispatch(kernel, pid, {OK_SYS_EXECVE, {info_address}}, complete) == 0 && !complete);
        CHECK(kernel.posix().activate(0));
    };
    replace();
    CHECK(p.record_count() == 2 && p.resources().native_space.root == before && file.size == page);
    CHECK(native::step(kernel) && file.size == 2 * page && !native::file_request_count());
    CHECK(!std::memcmp(file.bytes.data(), user(input), 2 * page));
    replace();
    CHECK(p.record_count() == 1 && p.resources().native_space.root != before && !io::owners);
    release(kernel, pid);
}

// A delayed transport. Home writes keep the actual span until completion.
struct Disk final
    : driver::BlockDevice
    , driver::BlockSubmission
{
    std::vector<std::byte> image;
    std::vector<u64> trace;
    std::span<const driver::BlockWrite> borrowed{};
    usize submits{}, barriers{}, fail_at{};
    bool active{}, delayed{}, refuse_writes{};

    explicit Disk(const std::vector<std::byte>& bytes)
        : image(bytes)
    {
    }

    driver::BlockDevice& device() override
    {
        return *this;
    }

    driver::BlockGeometry geometry() const override
    {
        return {image.size() / 512, 512, true};
    }

    Status read_blocks(u64 first, std::span<std::byte> out) override
    {
        CHECK(!active && first * 512 + out.size() <= image.size());
        std::memcpy(out.data(), image.data() + first * 512, out.size());
        return {};
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) override
    {
        CHECK(!active && first * 512 + in.size() <= image.size());
        std::memcpy(image.data() + first * 512, in.data(), in.size());
        trace.push_back(first);
        return {};
    }

    Status flush() override
    {
        CHECK(!active);
        trace.push_back(~u64{0});
        return {};
    }

    Status submit_writes(std::span<const driver::BlockWrite> batch) override
    {
        CHECK(!active);
        if (refuse_writes && !batch.empty())
        {
            return Status::io_error("batch refused");
        }
        active = delayed = true;
        borrowed = batch;
        ++submits;
        return {};
    }

    Status submit_flush() override
    {
        ++barriers;
        return submit_writes({});
    }

    Result<bool> poll() override
    {
        CHECK(active);
        if (std::exchange(delayed, false))
        {
            return false;
        }
        active = false;
        if (borrowed.empty() && fail_at == barriers)
        {
            return Status::io_error("failed barrier");
        }
        if (borrowed.empty())
        {
            CHECK(flush());
        }
        for (const auto& write : borrowed)
        {
            CHECK(write_blocks(write.first_block, write.bytes));
        }
        borrowed = {};
        return true;
    }
};

void checkpoints(Kernel& kernel, const char* path)
{
    std::vector<std::byte> image(8 * 1024 * 1024);
    auto* input_file = std::fopen(path, "rb");
    CHECK(input_file && std::fread(image.data(), 1, image.size(), input_file) == image.size());
    std::fclose(input_file);
    const auto populate = [](fs::Ext4FileSystem& fs)
    {
        CHECK(fs.root()->create("test", fs::NodeType::regular));
        auto* node = fs.root()->lookup("test");
        CHECK(node && node->write(0, {user(input), page}));
        return node;
    };
    Disk baseline(image);
    {
        auto fs = std::make_unique<fs::Ext4FileSystem>();
        CHECK(fs->mount(baseline));
        CHECK(populate(*fs)->sync());
    }
    {
        // A synchronous driver still yields between checkpoint operations.
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk));
        auto* node = populate(*volume);
        fs::SyncTicket ticket{.yield = [](u64) { return true; }};
        {
            const fs::SyncScope scope(node, ticket);
            CHECK(node->sync().code() == StatusCode::would_block && ticket.mount);
        }
        usize turns{};
        while (ticket.mount && ++turns < 128)
        {
            const auto status = ticket.poll();
            CHECK(!ticket.waiting && (status || status.code() == StatusCode::would_block));
        }
        CHECK(!ticket.mount && turns > 4 && !disk.submits);
        CHECK(disk.trace == baseline.trace && disk.image == baseline.image);
    }
    for (const auto operation : {N::fsync, N::fdatasync, N::sync_persistent})
    {
        for (const bool failure : {false, true})
        {
            Disk disk(image);
            auto volume = std::make_unique<fs::Ext4FileSystem>();
            CHECK(volume->mount(disk, fs::Ext4MountOptions{.submission = &disk}));
            auto* node = populate(*volume);
            const auto pid = create(kernel);
            activate(kernel, pid, pid);
            auto& s = kernel.scheduler();
            auto& p = *s.find(pid);
            auto& t = p.leader();
            if (operation == N::sync_persistent)
            {
                p.resources().personality = sched::UserPersonality::native;
            }
            const auto id = s.allocate_description({.readable = true, .writable = true, .node = node});
            CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
            disk.fail_at = failure ? 4 : 0;
            t.syscall_pending = true;
            bool complete = true;
            CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(operation), {4}}, complete) == 0 && !complete);
            CHECK(s.close_descriptor(p.resources(), 4));
            CHECK(kernel.posix().activate(0));
            for (usize turns = 0; t.syscall_pending && turns < 128; ++turns)
            {
                CHECK(disk.active && t.wait_registration.active() && s.open_description(id.value()));
                mock::now += 2'000'000;
                CHECK(native::step(kernel));
            }
            CHECK(!t.syscall_pending && !disk.active && !s.open_description(id.value()));
            const auto result = t.native_frame.registers[operation == N::sync_persistent ? 0 : 14];
            CHECK(static_cast<i64>(result) == (failure ? -5 : 0));
            CHECK(disk.barriers == 4 && disk.submits > 4);
            if (failure)
            {
                CHECK(!node->sync() && !node->write(0, {user(input), 1}));
            }
            else
            {
                CHECK(disk.trace == baseline.trace && disk.image == baseline.image);
            }
            release(kernel, pid);
        }
    }

    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.submission = &disk}));
        auto* node = populate(*volume);
        disk.refuse_writes = true;
        fs::SyncTicket ticket{};
        {
            const fs::SyncScope scope(node, ticket);
            CHECK(node->sync().code() == StatusCode::would_block && ticket.waiting);
        }
        CHECK(ticket.poll().code() == StatusCode::io_error && !disk.active && !ticket.mount);
        CHECK(!node->sync() && !volume->durable_report().commits);
    }
    {
        // Exit has to drain DMA before the last pin can go away.
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.submission = &disk}));
        auto* node = populate(*volume);
        auto& s = kernel.scheduler();
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.writable = true, .node = node});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        bool complete = true;
        p.leader().syscall_pending = true;
        CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(N::fsync), {4}}, complete) == 0 && !complete);
        CHECK(kernel.posix().activate(0));
        mock::now += 2'000'000;
        CHECK(native::step(kernel) && !disk.borrowed.empty());
        CHECK(s.close_descriptor(p.resources(), 4) && s.open_description(id.value()));
        static_cast<void>(s.request_group_exit(pid, {0, 9}));
        CHECK(native::step(kernel));
        CHECK(!disk.active && !s.open_description(id.value()) && !native::file_request_count());
        CHECK(disk.trace == baseline.trace && disk.image == baseline.image);
        release(kernel, pid);
    }
    // A periodic commit holds one image while the next writer exhausts
    // a two-frame cache. The arrival must finish the old request first.
    alignas(4096) static std::array<std::byte, 512 * page> ram{};
    static memory::MemoryManager memory;
    memory::PhysicalMemoryMap map;
    CHECK(
        map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable}, memory::MapSource::fdt)
    );
    CHECK(map.normalize(page) && memory.initialize(map, page) && memory.initialize_objects());
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .cache_pages = 2, .submission = &disk}));
    auto* node = populate(*volume);
    fs::set_storage_housekeeping(
        [](void* mount, u64 now) { return static_cast<fs::Ext4FileSystem*>(mount)->commit_due(now); },
        volume.get()
    );
    CHECK(fs::run_storage_housekeeping(1) && fs::run_storage_housekeeping(6'000'000'001));
    CHECK(disk.active && volume->durable_report().commits == 0);
    CHECK(fs::run_storage_housekeeping(6'000'000'002) && !disk.borrowed.empty());
    CHECK(node->write(page, {user(output), 2 * page}));
    CHECK(!disk.active && volume->durable_report().commits >= 1);
    CHECK(fs::run_storage_housekeeping(6'000'000'003));
    fs::set_storage_housekeeping(nullptr, nullptr);
    CHECK(node->sync() && volume->durable_report().cached_pages <= 2);
    for (usize i = 0; i < 3; ++i)
    {
        const auto read = node->read(i * page, page);
        CHECK(
            read && read.value().size == page
            && !std::memcmp(read.value().data.data(), user(i ? output + (i - 1) * page : input), page)
        );
    }
    // A failed periodic request disables the hook and quarantines the mount.
    CHECK(node->write(3 * page, {user(input), page}));
    disk.fail_at = disk.barriers + 1;
    fs::set_storage_housekeeping(
        [](void* mount, u64 now) { return static_cast<fs::Ext4FileSystem*>(mount)->commit_due(now); },
        volume.get()
    );
    CHECK(fs::run_storage_housekeeping(15'000'000'000) && disk.active);
    CHECK(!fs::run_storage_housekeeping(15'000'000'001) && !disk.active);
    CHECK(!node->sync() && fs::run_storage_housekeeping(25'000'000'000));
    fs::set_storage_housekeeping(nullptr, nullptr);
    std::puts(
        "PASS checkpoint tickets, ordered trace, delayed and failed barriers, pressure and periodic commit (hosted)"
    );
}
} // namespace

int main(int argc, char** argv)
{
    static Kernel kernel;
    [[maybe_unused]] u64 (*const forks)(Kernel&, u64, u64) = &fork;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    mock::spaces_enabled = true;
    const auto violations = smp::lock_violation_count(0);
    scheduled_writers(kernel);
    exercise(kernel);
    partial_exit(kernel);
    sibling_exec(kernel);
    CHECK(argc == 2);
    checkpoints(kernel, argv[1]);
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("PASS split file calls, ownership, copies, signals, exec and exit (hosted)");
}
