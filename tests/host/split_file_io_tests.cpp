// Hosted entry, scheduler and user-copy model. No guest execution.
#define OK_NATIVE_MODEL_MEMORY_BYTES 65536
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_FILE_IRQ_MODEL 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#include "../../src/fs/path_metrics.hpp"
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "ok/fs/fat_fs.hpp"
#include "ok/memory/physical_map.hpp"

#include <memory>
#include <thread>
#include <vector>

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
    bool fail{}, check_release{}, interrupt{};
    sched::OpenFileDescription* fork_source{};

    Status retain() override
    {
        if (fork_source)
        {
            // A failed cwd retain precedes inheritance of the two aliases.
            CHECK(fork_source->references == 2);
            return Status::no_space();
        }
        return {};
    }

    Status release() override
    {
        if (check_release)
        {
            CHECK(native::file_request_count() == 1);
            check_release = false;
        }
        return {};
    }

    Status truncate(usize length) override
    {
        CHECK(length <= bytes.size());
        size = length;
        return {};
    }

    sched::SchedulerState* kill_during_write{};
    mutable sched::SchedulerState* park_read{};
    sched::SchedulerState* park_write{};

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
        if (auto* scheduler = std::exchange(park_read, nullptr))
        {
            CHECK(scheduler->register_current_wait(sched::ThreadWaitReason::device_read, 71));
            return Status::would_block("waiting for input");
        }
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
        if (auto* scheduler = std::exchange(park_write, nullptr))
        {
            CHECK(scheduler->register_current_wait(sched::ThreadWaitReason::device_read, 72));
            return Status::would_block("waiting for output");
        }
        mock::now += cost;
        if (interrupt && at == page)
        {
            ok_interrupt_top_half(8);
        }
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
#ifdef OK_HOST_PATH_METRICS
    fs::path_metrics = {};
    const auto references = original->references;
    CHECK(submit(first, N::pread64, fd, output, page) == page && !first.syscall_pending);
    CHECK(original->references == references && !io::owners && !fs::path_metrics.description_retains);
    CHECK(!std::memcmp(user(output), user(input), page));
    std::printf("pread bytes=%zu extra description retains=%u\n", page, fs::path_metrics.description_retains);
    std::memset(user(output), 'B', page);
#endif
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
        native::lu::Call call{.arguments = {shared, input, 2 * page, 0}, .argument_count = 4};
        io::exec_drain[process.process_slot()] = true;
        CHECK(
            io::linux_offset<
                native::lu::Profile::x86_64>(kernel, process, pin, shared, call, false, false, true, complete)
            == 0
        );
        CHECK(!complete && !io::owners && !a.progress.done);
        call.arguments = {};
        io::end_drain(scheduler, process);
        scheduler.settle_wait_links(0);
        complete = true;
        CHECK(io::resume(kernel, process, first, a, complete) == 0);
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
    CHECK(scheduler.wait_snapshot(process, second).wait_class == sched::WaitClass::deferred);
    CHECK(resume(first, a) == 2 * page && !second.wait_registration.active());
    // The woken exec has not reclaimed the group yet.
    const auto size = file.size;
    std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
    CHECK(submit(first, N::writev, other, info_address, 1) == 0 && first.syscall_pending);
    CHECK(first.wait_registration.active() && !io::owners && file.size == size);
    std::memset(user(info_address), 0xff, sizeof(vectors));
    activate(kernel, pid, tid);
    CHECK(kernel.posix().duplicate_to(shared, other));
    CHECK(submit(second, N::execve, 0, 0, 0) < 0 && !second.syscall_pending);
    CHECK(!first.wait_registration.active());
    CHECK(resume(first, a) == 17 && !first.syscall_pending);
    CHECK(independent->offset == size + 17 && file.size == size + 17);
    activate(kernel, pid, tid);
    CHECK(kernel.posix().duplicate_to(fd, other));
    CHECK(kernel.posix().activate(0));

    // Admission is FIFO even when a younger caller runs first after wake.
    auto& third = *scheduler.find_thread(pid, peer(kernel, pid));
    auto& c = io::requests[process.thread_index(third)];
    file.size = 0;
    original->offset = 0;
    CHECK(submit(first, N::write, shared, input, 2 * page) == 0);
    CHECK(submit(second, N::write, other, output, page) == 0 && !b.owns);
    CHECK(resume(first, a) == 2 * page);
    CHECK(submit(third, N::write, shared, input, page) == 0 && !c.owns);
    CHECK(resume(second, b) == page && resume(third, c) == page);
    CHECK(file.size == 3 * page && file.bytes[2 * page] == std::byte{'A'});

    // An older waiter that lacks the position reserves the writer too.
    original->offset = 0;
    CHECK(submit(first, N::read, shared, output, 2 * page) == 0 && a.owns);
    CHECK(submit(second, N::write, shared, input, page) == 0 && !b.owns);
    CHECK(submit(third, N::pwrite64, other, input, page, 0) == 0 && !c.owns);
    CHECK(scheduler.complete_wait(b.ticket, sched::WaitCompletion::cancelled));
    CHECK(resume(second, b) == -125 && !third.wait_registration.active());
    CHECK(resume(third, c) == page && resume(first, a) == 2 * page);

    // F_SETLK must use the final shared offset and the captured flock.
    original->offset = 0;
    CHECK(submit(first, N::read, shared, output, 2 * page) == 0 && a.owns);
    const auto relative_lock = [&](u32 command, u8 offset)
    {
        activate(kernel, pid, tid);
        auto& frame = second.native_frame;
        frame.registers[14] = 72;
        frame.registers[9] = shared;
        frame.registers[10] = command;
        frame.registers[11] = info_address;
        if (command == 7)
        {
            frame.pc = site + 2;
            *user(site) = std::byte{0x0f};
            *user(site + 1) = std::byte{0x05};
            const auto active = native::entry_stacks.activate_entry(second.entry_stack, {pid, tid}, 0);
            CHECK(active);
            mock::entry_trap = {hw::TrapKind::syscall, 256};
            CHECK(
                native::shared_capture.enter(
                    native::syscall_origins,
                    native::vfs_continuations,
                    process,
                    second,
                    active.value(),
                    scheduler
                )
            );
            CHECK(native::entry_stacks.deactivate_entry(second.entry_stack, {pid, tid}, 0));
            mock::entry_trap = {hw::TrapKind::timer};
        }
        std::memset(user(info_address), 0, 32);
        user(info_address)[0] = user(info_address)[2] = user(info_address)[16] = std::byte{1};
        user(info_address)[8] = std::byte{offset};
        bool done = true;
        CHECK(
            (user::linux_bootstrap::dispatch<lu::Profile::x86_64, io::linux_offset<lu::Profile::x86_64>, io::FileCalls>(
                 kernel,
                 pid,
                 frame,
                 done,
                 [&](hw::Syscall call, bool& complete) { return native::dispatch(kernel, pid, call, complete); }
             )
             == 0)
        );
        CHECK(!done && b.ticket.thread == tid);
        second.syscall_pending = true;
        std::memset(user(info_address), 0xff, 32);
        CHECK(kernel.posix().activate(0));
    };
    io::exec_drain[process.process_slot()] = true;
    relative_lock(6, 0);
    CHECK(!a.next);
    io::end_drain(scheduler, process);
    CHECK(resume(second, b) == 0 && b.ticket.thread == tid);
    CHECK(resume(first, a) == 2 * page && resume(second, b) == 0);
    const auto outsider = create(kernel);
    auto& owner = scheduler.find(outsider)->resources();
    sched::RecordLock query{sched::lock_file_key(id, *original), outsider, &owner, 0, 3 * page, 1};
    CHECK(
        scheduler.record_lock(query, true, false) && query.owner == &process.resources() && query.first == 2 * page
        && query.last == 2 * page
    );
    // A blocking grant must not keep the position while waiting on the range.
    sched::RecordLock held{query.key, outsider, &owner, 2 * page + 1, 2 * page + 1, 1};
    CHECK(scheduler.record_lock(held, false, false));
    original->offset = 0;
    CHECK(submit(first, N::read, shared, output, 2 * page) == 0 && a.owns);
    relative_lock(7, 1);
    CHECK(resume(first, a) == 2 * page && resume(second, b) == -11);
    CHECK(!io::owners && second.wait_registration.active() && second.syscall_pending);
    native::bind_descriptor_wait(kernel, process, second);
    const auto range = scheduler.wait_snapshot(process, second);
    CHECK(native::private_signal_admit_blocked(kernel, process, second, range));
    CHECK(submit(third, N::lseek, shared, 37, 0) == 37);
    held.type = 2;
    CHECK(scheduler.record_lock(held, false, false) && !second.wait_registration.active());
    // A wake between observation and classification cannot change that observation.
    CHECK(native::private_signal_admit_blocked(kernel, process, second, range));
    CHECK(
        scheduler.observe_wait(process, second, range.ticket, range.reason, range.key) == sched::WaitCompletion::ready
    );
    CHECK(!native::private_signal_admit_blocked(kernel, process, second));
    auto wrong = range;
    ++wrong.key;
    CHECK(!native::private_signal_admit_blocked(kernel, process, second, wrong));
    activate(kernel, pid, tid);
    scheduler.settle_wait_links(0);
    bool granted = true;
    CHECK(native::resume_lock(kernel, process, second, granted) == 0 && granted);
    second.syscall_pending = false;
    CHECK(kernel.posix().activate(0));
    held.type = 1;
    CHECK(scheduler.record_lock(held, true, false) && held.owner == &process.resources());
    release(kernel, outsider);

    // Replacement of a queued ftruncate descriptor cannot redirect it.
    File replacement;
    replacement.size = 17;
    const auto replacement_id = scheduler.allocate_description({.writable = true, .node = &replacement});
    CHECK(replacement_id && scheduler.install_descriptor(process.resources(), 9, replacement_id.value()));
    file.size = 0;
    CHECK(submit(first, N::write, other, input, 2 * page) == 0 && a.owns);
    CHECK(submit(second, N::ftruncate, shared, 0, 0) == 0 && !b.owns && b.ticket.thread);
    CHECK(file.size == page);
    activate(kernel, pid, third.tid);
    CHECK(kernel.posix().duplicate_to(9, shared));
    CHECK(kernel.posix().activate(0));
    CHECK(resume(first, a) == 2 * page && independent->offset == 2 * page && file.size == 2 * page);
    CHECK(resume(second, b) == 0 && file.size == 0 && replacement.size == 17 && !scheduler.open_description(id));

    // A fatal exit while parked must retire the counted pin and writer.
    CHECK(submit(first, N::write, other, input, 3 * page) == 0 && a.progress.done == page);
    static_cast<void>(scheduler.request_group_exit(pid, {0, 9}));
    CHECK(native::step(kernel));
    CHECK(!io::owners && !native::file_request_count());
    CHECK(!scheduler.open_description(id) && !scheduler.open_description(replacement_id.value()));
    release(kernel, pid);
}

void provider_retry(Kernel& kernel)
{
    File file;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    auto& t = p.leader();
    file.park_read = &s;
    file.size = 1;
    file.bytes[0] = std::byte{'R'};
    *user(output) = std::byte{};
    const auto id = s.allocate_description({.readable = true, .node = &file});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
    t.native_frame.registers[14] = 0;
    t.native_frame.registers[9] = 4;
    t.native_frame.registers[10] = output;
    t.native_frame.registers[11] = 1;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    CHECK(native::step(kernel) && t.syscall_pending && t.wait_registration.active() && !io::owners);
    mock::entry_trap = {hw::TrapKind::timer};
    CHECK(s.close_descriptor(p.resources(), 4));
    t.native_frame.registers[10] = 0;
    s.wake_waiters(sched::ThreadWaitReason::device_read, 71);
    CHECK(native::step(kernel) && !t.syscall_pending);
    CHECK(t.native_frame.registers[14] == 1 && *user(output) == std::byte{'R'});
    CHECK(!s.open_description(id.value()) && !native::file_request_count());

    // Staging both vectors before the wait must leave byte zero retryable.
    const auto writer = s.allocate_description({.writable = true, .node = &file});
    CHECK(writer && s.install_descriptor(p.resources(), 4, writer.value()));
    file.park_write = &s;
    file.size = 0;
    *user(input) = std::byte{'W'};
    const std::array<native::PipeVector, 2> vectors{{{input, 1}, {output, 1}}};
    std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
    t.native_frame.registers[14] = 20;
    t.native_frame.registers[9] = 4;
    t.native_frame.registers[10] = info_address;
    t.native_frame.registers[11] = 2;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    CHECK(native::step(kernel) && t.syscall_pending && t.wait_registration.active() && !io::owners);
    mock::entry_trap = {hw::TrapKind::timer};
    const auto& progress = io::requests[p.thread_index(t)].progress;
    CHECK(!file.size && !progress.done && !progress.index && !progress.start);
    std::memset(user(info_address), 0, sizeof(vectors));
    s.wake_waiters(sched::ThreadWaitReason::device_read, 72);
    CHECK(native::step(kernel) && !t.syscall_pending && t.native_frame.registers[14] == 2);
    CHECK(file.size == 2 && !std::memcmp(file.bytes.data(), "WR", 2));
    CHECK(s.open_description(writer.value())->offset == 2 && !native::file_request_count());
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

void path_truncation(Kernel& kernel, const char* path, i64 expected)
{
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    auto& t = *s.find_thread(pid, peer(kernel, pid));
    std::strcpy(reinterpret_cast<char*>(user(info_address)), path);
    for (auto operation : {N::truncate, N::open, N::creat, N::openat})
    {
        activate(kernel, pid, pid);
        const auto file = kernel.posix().open(path, posix::o_CREAT | posix::o_RDWR | posix::o_APPEND, 0666);
        CHECK(file);
        const auto fd = static_cast<uptr>(file.value());
        auto pin = kernel.posix().pin(fd);
        auto* node = pin->node;
        bool complete = true;
        mock::copy_clock_step = 2'000'000;
        CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {fd, input, page * 2}}, complete) == 0 && !complete);
        mock::copy_clock_step = 0;
        activate(kernel, pid, t.tid);
        complete = true;
        const uptr flags = posix::o_RDWR | posix::o_TRUNC | posix::o_CLOEXEC;
        const bool relative = operation == N::openat;
        io::exec_drain[p.process_slot()] = relative;
        CHECK(
            native::dispatch(
                kernel,
                pid,
                {static_cast<uptr>(operation),
                 {relative ? static_cast<uptr>(posix::at_FDCWD) : info_address,
                  relative               ? info_address
                  : operation == N::open ? flags
                                         : 0,
                  flags}},
                complete
            ) == 0
            && !complete
        );
        auto& b = io::requests[p.thread_index(t)];
        CHECK(b.ticket.thread && node->metadata().size == page);
        if (relative)
        {
            CHECK(!io::owners->next);
            io::end_drain(s, p);
        }
        activate(kernel, pid, pid);
        CHECK(kernel.posix().unlink(path));
        auto fresh = kernel.posix().open(path, posix::o_CREAT | posix::o_RDWR, 0666);
        CHECK(fresh && kernel.posix().write(fresh.value(), {user(input), 7}));
        complete = true;
        CHECK(
            io::resume(kernel, p, p.leader(), io::requests[p.thread_index(p.leader())], complete) == expected
            && complete
        );
        activate(kernel, pid, t.tid);
        s.settle_wait_links(0);
        auto result = io::resume(kernel, p, t, b, complete);
        CHECK(complete && node->metadata().size == 0 && kernel.posix().pin(fresh.value())->node->metadata().size == 7);
        if (operation != N::truncate)
        {
            CHECK(result >= 0 && kernel.posix().pin(result)->node == node);
            CHECK(operation == N::creat || p.fd_table().entry(result)->close_on_exec);
            CHECK(kernel.posix().close(result));
        }
        else
        {
            CHECK(result == 0);
        }
        CHECK(kernel.posix().close(fd) && kernel.posix().close(fresh.value()) && kernel.posix().unlink(path));
    }
    {
        const auto fd = kernel.posix().open(path, posix::o_CREAT | posix::o_RDWR).value();
        const auto pin = kernel.posix().pin(fd);
        const auto refs = pin->references;
        bool finished = true;
        fs::path_metrics = {};
        CHECK(io::begin(kernel, p, pin, fd, {io::Kind::sequential, true, input, page}, finished) == page);
        CHECK(io::sync(kernel, p, fd, false, finished) == 0);
        CHECK(io::sync(kernel, p, fd, true, finished) == -95);
        CHECK(
            io::begin(kernel, p, pin, fd, {io::Kind::linux_positioned, true, input, page, 0, page}, finished) == page
        );
        CHECK(io::begin(kernel, p, pin, fd, {io::Kind::positioned, true, 0, page, 0, page}, finished) == -14);
        CHECK(!fs::path_metrics.file_requests && !fs::path_metrics.description_retains);
        CHECK(
            finished && !io::owners && !native::file_request_count() && pin->offset == page && pin->references == refs
        );
        CHECK(kernel.posix().close(fd) && kernel.posix().unlink(path));
    }
    // A missing target must stay absent until exec reopens admission.
    const auto count = kernel.posix().open_file_count();
    io::exec_drain[p.process_slot()] = true;
    bool complete = true;
    const auto result = native::dispatch(kernel, pid, {OK_SYS_CREAT, {info_address, 0600}}, complete);
    CHECK(kernel.posix().resolve_node(posix::at_FDCWD, path).status().code() == StatusCode::not_found);
    CHECK(!complete && result == 0 && t.wait_registration.active() && kernel.posix().open_file_count() == count);
    *user(info_address) = std::byte{};
    io::end_drain(s, p);
    activate(kernel, pid, t.tid);
    s.settle_wait_links(0);
    complete = true;
    const auto created = io::resume(kernel, p, t, io::requests[p.thread_index(t)], complete);
    CHECK(complete && created >= 0 && kernel.posix().pin(created)->writable);
    CHECK(kernel.posix().close(created) && kernel.posix().unlink(path));
    CHECK(kernel.posix().activate(0));
    release(kernel, pid);
}

void signals_and_stop(Kernel& kernel)
{
    auto& s = kernel.scheduler();
    File file;
    const auto writer = create(kernel), waiter = create(kernel);
    auto& p = *s.find(writer);
    auto& q = *s.find(waiter);
    auto& a = p.leader();
    auto& b = q.leader();
    const auto install = [&](auto& process)
    {
        const auto id =
            s.allocate_description({.readable = true, .writable = true, .flags = posix::o_APPEND, .node = &file});
        CHECK(id && s.install_descriptor(process.resources(), 4, id.value()));
        return id.value();
    };
    const auto id = install(p);
    install(q);
    auto send = [&](u64 sender, u64 recipient, u32 sig, bool directed = false)
    {
        auto& process = *s.find(sender);
        auto& t = process.leader();
        const auto before = t.native_frame;
        t.native_frame.registers[14] = directed ? 234 : 62;
        t.native_frame.registers[9] = recipient;
        t.native_frame.registers[10] = directed ? recipient : sig;
        t.native_frame.registers[11] = sig;
        bool complete = true;
        i64 result = -1;
        CHECK(native::private_signal_call(kernel, process, t, complete, result) && result == 0 && complete);
        t.native_frame = before;
    };
    auto start = [&](auto& t, usize count)
    {
        activate(kernel, t.owner, t.tid);
        t.syscall_pending = true;
        bool complete = true;
        CHECK(native::dispatch(kernel, t.owner, {OK_SYS_WRITE, {4, input, count}}, complete) == 0 && !complete);
    };
    start(a, page * 3);
    CHECK(kernel.posix().activate(0));
    start(b, page);
    auto wait = s.wait_snapshot(q, b);
    CHECK(wait.view == sched::SchedulerState::WaitView::armed && wait.wait_class == sched::WaitClass::deferred);
    CHECK(io::owners && io::owners->next && !io::owners->next->owns);
    send(writer, waiter, 19);
    CHECK(q.job_control().stopped && !io::owners->next);
    send(writer, waiter, 18);
    CHECK(!q.job_control().stopped && s.wait_snapshot(q, b).ticket == wait.ticket);
    // Complete a wake between arming and park settlement on the owner CPU.
    CHECK(s.complete_wait(wait.ticket, sched::WaitCompletion::ready));
    {
        native::StepLock lock;
        native::bind_descriptor_wait(kernel, q, b);
        native::settle_park(kernel, lock, 0);
    }
    CHECK(kernel.posix().activate(0) && b.queued_cpu == 0 && !b.probe);
    activate(kernel, waiter, waiter);
    s.settle_wait_links(0);
    bool complete = true;
    CHECK(io::resume(kernel, q, b, io::requests[q.thread_index(b)], complete) == 0 && !complete);
    CHECK(s.wait_snapshot(q, b).ticket != wait.ticket);
    action(kernel, waiter, handler);
    auto& actions = *native::private_signal_table(kernel, waiter);
    constexpr u32 usr1 = 10;
    *actions.find(usr1) = *actions.find(sigchld);
    send(writer, waiter, usr1);
    CHECK(pending(waiter).info.signal == usr1 && !b.probe);
    CHECK(kernel.posix().activate(0));
    send(writer, waiter, usr1, true);
    CHECK(native::private_signal_queue(b)->maybe_pending() && !b.probe);
    send(waiter, writer, 19);
    CHECK(!p.job_control().stop_report && !p.job_control().stopped);
    CHECK(native::step(kernel));
    CHECK(p.job_control().stop_report && p.job_control().stopped && io::owners && !io::owners->owns);
    CHECK(file.size == page && s.open_description(id)->offset == page && a.native_frame.registers[14] == page);
    CHECK(native::step(kernel) && !b.syscall_pending && file.size == page * 2);
    CHECK(native::private_signal_queue(b)->maybe_pending() && pending(waiter).info.signal == usr1);
    send(waiter, writer, 18);
    CHECK(!p.job_control().stopped);
    start(a, page * 3);
    CHECK(kernel.posix().activate(0));
    a.native_signal_mask.set(15);
    send(waiter, writer, 15);
    activate(kernel, writer, writer);
    complete = true;
    CHECK(io::resume(kernel, p, a, io::requests[p.thread_index(a)], complete) == 0 && !complete);
    CHECK(!s.exit_pending(writer) && file.size == 4 * page);
    CHECK(kernel.posix().activate(0));
    a.native_signal_mask.set(15, false);
    release(kernel, waiter);
    CHECK(native::step(kernel) && file.size == page * 4 && !io::owners && s.exit_pending(writer));
    CHECK(native::step(kernel) && !s.open_description(id));
    release(kernel, writer);
}

void masked_writer(Kernel& kernel)
{
    enum class Delivery
    {
        parked,
        before_park,
        peer_masks,
        timer
    };
    for (const auto delivery : {Delivery::parked, Delivery::before_park, Delivery::peer_masks, Delivery::timer})
    {
        File file;
        auto& s = kernel.scheduler();
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        auto& a = p.leader();
        auto& b = *s.find_thread(pid, peer(kernel, pid));
        a.native_signal_mask.set(15, delivery != Delivery::peer_masks);
        const auto id = s.allocate_description({.writable = true, .node = &file});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        const auto write = [&](auto& thread)
        {
            activate(kernel, pid, thread.tid);
            thread.syscall_pending = true;
            bool complete = true;
            CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, 3 * page}}, complete) == 0 && !complete);
        };
        write(a);
        CHECK(native::shutdown_report(kernel).wait_members == 1);
        if (delivery != Delivery::before_park)
        {
            write(b);
            CHECK(kernel.posix().activate(0));
        }
        if (delivery == Delivery::timer)
        {
            CHECK(
                native::private_timer_signal(
                    kernel,
                    p,
                    b.tid,
                    {15, sched::PendingSignalInfo::timer_code(64), 0, 0, 0, 7},
                    false
                )
                == native::PrivateTimerSend::sent
            );
        }
        else
        {
            CHECK(native::private_generate_signal(kernel, p, {{15, 0, 1, 0}}) == native::JobSignalOutcome::accepted);
        }
        if (delivery == Delivery::peer_masks)
        {
            CHECK(!s.exit_pending(pid));
            a.native_signal_mask.set(15);
            native::private_jobctl_settle(kernel);
        }
        if (delivery == Delivery::before_park)
        {
            CHECK(!s.exit_pending(pid));
            write(b);
            native::StepLock lock;
            native::settle_park(kernel, lock, 0);
            CHECK(kernel.posix().activate(0));
        }
        CHECK(s.exit_pending(pid) && file.size == page);
        CHECK(native::step(kernel) && file.size == page && !native::file_request_count());
        release(kernel, pid);
    }
}

void fork_and_count(Kernel& kernel)
{
    File file;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    const auto id = s.allocate_description({.writable = true, .node = &file});
    CHECK(
        id && s.install_descriptor(p.resources(), 4, id.value()) && s.install_descriptor(p.resources(), 5, id.value())
    );
    auto* original = s.open_description(id.value());
    activate(kernel, pid, pid);
    const auto old = p.resources().cwd_node;
    p.resources().cwd_node = &file;
    file.fork_source = original;
    const auto rejected = s.fork_process(pid);
    CHECK(!rejected && rejected.status().code() == StatusCode::no_space);
    CHECK(original->references == 2 && p.children().empty());
    file.fork_source = nullptr;
    p.resources().cwd_node = old;
    auto& t = *s.find_thread(pid, peer(kernel, pid));
    bool complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, page * 2}}, complete) == 0 && !complete);
    activate(kernel, pid, t.tid);
    // The stop won before this sibling's fork, but the writer still owns its claims.
    native::private_jobctl_stop(kernel, p, OK_SIGSTOP);
    CHECK(!p.job_control().stopped && io::stops[p.process_slot()] == OK_SIGSTOP);
    complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_FORK, {}}, complete) == 0 && !complete);
    CHECK(p.children().empty());
    static_cast<void>(native::send_kernel_process_signal(kernel, pid, OK_SIGCONT));
    CHECK(!io::stops[p.process_slot()] && !p.job_control().stop_report);
    CHECK(kernel.posix().close(4) && kernel.posix().close(5));
    file.check_release = true;
    activate(kernel, pid, pid);
    complete = true;
    CHECK(io::resume(kernel, p, p.leader(), io::requests[p.thread_index(p.leader())], complete) == 2 * page);
    CHECK(complete && !file.check_release && !native::file_request_count());

    // A close during the position wait leaves the relative call with the last pin.
    const auto last = s.allocate_description({.writable = true, .node = &file});
    CHECK(last && s.install_descriptor(p.resources(), 4, last.value()));
    auto& owner = io::requests[p.thread_index(p.leader())];
    CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, 2 * page}}, complete) == 0 && !complete);
    activate(kernel, pid, t.tid);
    {
        auto pin = kernel.posix().pin(4);
        io::Call call{.kind = io::Kind::relative_lock, .size = 6};
        call.record[0] = call.record[2] = 1;
        complete = true;
        CHECK(io::begin(kernel, p, pin, 4, call, complete) == 0 && !complete);
    }
    CHECK(kernel.posix().close(4));
    activate(kernel, pid, pid);
    complete = true;
    CHECK(io::resume(kernel, p, p.leader(), owner, complete) == 2 * page && complete);
    activate(kernel, pid, t.tid);
    file.check_release = true;
    CHECK(io::resume(kernel, p, t, io::requests[p.thread_index(t)], complete) == -9);
    CHECK(!file.check_release && !native::file_request_count());
    CHECK(kernel.posix().activate(0));
    release(kernel, pid);
}

void interrupt_service(Kernel& kernel)
{
    File file;
    file.interrupt = true;
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    auto& t = p.leader();
    const auto id = s.allocate_description({.writable = true, .node = &file});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));

    struct Service
    {
        sched::DescriptionPositionLock* position;
        bool ran{};
    } context{s.position_lock(s.open_description(id.value()))};

    const auto handler = +[](void* data, interrupt::IrqLine)
    {
        auto& state = *static_cast<Service*>(data);
        CHECK(
            !state.position->owned_by_current_cpu() && !smp::in_kernel_free()
            && !smp::kernel_lock.owned_by_current_cpu()
        );
        state.ran = true;
    };
    smp::bkl_lock();
    CHECK(interrupt::start_platform_irqs());
    CHECK(interrupt::bind_platform_irq(8, interrupt::IrqTrigger::edge, handler, &context));
    smp::bkl_unlock();
    t.native_frame.pc = site + 2;
    *user(site) = std::byte{0x0f};
    *user(site + 1) = std::byte{0x05};
    t.native_frame.registers[14] = 1;
    t.native_frame.registers[9] = 4;
    t.native_frame.registers[10] = input;
    t.native_frame.registers[11] = 3 * page;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    CHECK(!interrupt::platform_irq_pending());
    CHECK(native::step(kernel) && file.size == page && !context.ran);
    mock::entry_trap = {hw::TrapKind::timer};
    CHECK(native::step(kernel) && file.size == 2 * page && context.ran);
    CHECK(native::step(kernel) && file.size == 3 * page && !t.syscall_pending);
    CHECK(interrupt::unbind_platform_irq(8, handler, &context));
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
    activate(kernel, pid, pid);
    complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_FTRUNCATE, {4, 0}}, complete) == 0 && !complete);
    CHECK(s.close_descriptor(p.resources(), 4) && s.open_description(id.value()) && !io::owners);
    replace();
    CHECK(p.record_count() == 1 && p.resources().native_space.root != before && !io::owners);
    CHECK(!s.open_description(id.value()) && !native::file_request_count() && file.size == 2 * page);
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
    const fs::Ext4FileSystem* observe{};
    fs::Ext4DurableReport observed{};
    usize submits{}, barriers{}, fail_at{};
    usize reads{};
    u64 read_cost{};
    usize delay{1}, remaining{}, fail_submit{};
    bool active{}, refuse_writes{}, fail_journal{}, fail_inode{}, failed_read{}, fail_after_write{};
    u64 inode_sector{~u64{0}};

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
        ++reads;
        mock::now += read_cost;
        const auto* data = image.data() + first * 512;
        if (fail_inode && inode_sector == ~u64{0})
        {
            inode_sector = first;
        }
        else if (
            (fail_after_write && !trace.empty()) || (fail_inode && first == inode_sector)
            || (fail_journal && !std::memcmp(data, "\xc0\x3b\x39\x98\0\0\0\4", 8))
        )
        {
            failed_read = true;
            return Status::io_error("injected read failure");
        }
        std::memcpy(out.data(), data, out.size());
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
        if (observe)
        {
            // A diagnostic on another CPU cannot wait for this flush.
            const smp::ScopedHostedCpu other(1);
            observed = observe->durable_report();
        }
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
        active = true;
        remaining = delay;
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
        if (remaining)
        {
            --remaining;
            return false;
        }
        active = false;
        if (submits == fail_submit || (borrowed.empty() && fail_at == barriers))
        {
            borrowed = {};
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

std::vector<std::byte> read_image(const char* path)
{
    std::vector<std::byte> image(8 * 1024 * 1024);
    auto* input_file = std::fopen(path, "rb");
    CHECK(input_file && std::fread(image.data(), 1, image.size(), input_file) == image.size());
    std::fclose(input_file);
    return image;
}

void automatic_writes(Kernel& kernel, const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    auto& s = kernel.scheduler();
    enum class Case
    {
        immediate,
        at_arm,
        parked,
        retry,
        positioned,
        joined,
        failed,
        prefix,
        late,
        late_exit,
        killed,
        stopped,
        exec
    };
    for (auto scenario :
         {Case::immediate,
          Case::at_arm,
          Case::parked,
          Case::retry,
          Case::positioned,
          Case::joined,
          Case::failed,
          Case::prefix,
          Case::late,
          Case::late_exit,
          Case::killed,
          Case::stopped,
          Case::exec})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(
            disk,
            fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk}
        ));
        CHECK(volume->root()->create("auto", fs::NodeType::regular));
        auto* node = volume->root()->lookup("auto");
        CHECK(node && node->sync());
        const auto before = volume->durable_report();
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        auto& t = p.leader();
        activate(kernel, pid, pid);
        const auto id =
            s.allocate_description({.writable = true, .flags = posix::o_APPEND, .offset = 17, .node = node});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        auto* open = s.open_description(id.value());
        CHECK(s.retain_description(id.value()));
        disk.delay = scenario == Case::immediate ? 0 : scenario == Case::at_arm ? 1 : scenario == Case::retry ? 4 : 2;
        if (scenario == Case::killed)
        {
            disk.delay = 6;
        }
        if (scenario == Case::failed)
        {
            disk.fail_submit = 2;
        }
        if (scenario == Case::prefix)
        {
            disk.fail_at = 4;
        }
        std::memset(user(input), 'W', 2 * page);
        const std::array<native::PipeVector, 3> vectors{{{input, 9}, {input + 9, page}, {input + page + 9, page - 9}}};
        std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
        t.syscall_pending = true;
        bool complete = true;
        const bool positioned = scenario == Case::positioned;
        const auto result = positioned
                                ? native::dispatch(kernel, pid, {OK_SYS_PWRITE64, {4, input, 2 * page, 0}}, complete)
                                : native::dispatch(kernel, pid, {OK_SYS_WRITEV, {4, info_address, 3}}, complete);
        CHECK(kernel.posix().activate(0));
        if (scenario == Case::immediate)
        {
            CHECK(complete && result == 2 * page && open->offset == 2 * page && disk.submits == 14);
            t.syscall_pending = false;
        }
        else
        {
            auto& request = io::requests[p.thread_index(t)];
            CHECK(!complete && !result && request.owns && request.sync.mount && request.sync.accepted == page);
            CHECK(!request.progress.done && open->offset == 17 && !s.position_lock(open)->owned_by_current_cpu());
            CHECK(volume->durable_report().dirty_pages == 1 && volume->durable_report().commits == before.commits);
            CHECK(disk.active == (scenario != Case::at_arm));
            CHECK(t.wait_registration.active() == disk.active);
            fs::SyncTicket other{};
            if (scenario == Case::joined)
            {
                // A helper completes page one and starts another checkpoint before page two.
                CHECK(node->sync());
                const fs::SyncScope scope(node, other);
                CHECK(!node->sync() && other.waiting && !other.retry);
            }
            CHECK(s.close_descriptor(p.resources(), 4));
            std::memset(user(info_address), 0, sizeof(vectors));
            std::memset(user(input), 'Z', page);
            const bool late = scenario == Case::late || scenario == Case::late_exit;
            if (late)
            {
                // Another fsync finishes the append, then fails its own log flush.
                fs::SyncTicket helper{};
                {
                    const fs::SyncScope scope(node, helper);
                    CHECK(!node->sync() && helper.retry && helper.serial == request.sync.serial);
                }
                CHECK(helper.poll(true) && volume->durable_report().commits == before.commits + 1);
                disk.fail_at = disk.barriers + 1;
                helper = {};
                {
                    const fs::SyncScope scope(node, helper);
                    CHECK(!node->sync() && helper.mount && !helper.retry);
                }
                for (usize turn = 0; helper.mount && turn < 64; ++turn)
                {
                    static_cast<void>(helper.poll());
                }
                CHECK(!helper.mount && !node->sync() && open->offset == 17);
            }
            const bool killed = scenario == Case::killed || scenario == Case::late_exit;
            if (killed)
            {
                static_cast<void>(s.request_group_exit(pid, {0, 9}));
            }
            if (scenario == Case::stopped)
            {
                native::private_jobctl_stop(kernel, p, 19);
                CHECK(!p.job_control().stopped);
            }
            if (scenario == Case::exec)
            {
                const auto tid = peer(kernel, pid);
                activate(kernel, pid, tid);
                constexpr char path[] = "/split-exec";
                std::memcpy(user(info_address), path, sizeof(path));
                complete = true;
                CHECK(native::dispatch(kernel, pid, {OK_SYS_EXECVE, {info_address}}, complete) == 0 && !complete);
                CHECK(io::exec_drain[p.process_slot()] && kernel.posix().activate(0));
            }
            for (usize turn = 0; request.caller.tid && turn < 128; ++turn)
            {
                if (scenario == Case::retry)
                {
                    mock::now += 2'000'000;
                }
                CHECK(native::step(kernel));
            }
            const bool one = killed || late || scenario == Case::stopped || scenario == Case::prefix;
            const auto expected = one ? page : 2 * page;
            const bool failed = scenario == Case::failed;
            CHECK(!disk.active && !io::owners && !io::polling && !request.caller.tid);
            CHECK(!other.mount || other.poll());
            CHECK(open->offset == (failed || positioned ? 17 : expected));
            if (!killed)
            {
                CHECK(
                    !t.syscall_pending
                    && static_cast<i64>(t.native_frame.registers[14]) == (failed ? -5 : static_cast<i64>(expected))
                );
            }
            if (scenario == Case::stopped)
            {
                CHECK(p.job_control().stopped);
            }
            if (failed || late || scenario == Case::prefix)
            {
                CHECK(!node->sync() && volume->durable_report().commits == before.commits + (failed ? 0 : 1));
            }
            else
            {
                CHECK(node->metadata().size == expected);
                const auto data = node->read(0, page);
                CHECK(data && data.value().size == page && data.value().data[0] == std::byte{'W'});
            }
        }
        CHECK(s.release_description(id.value()));
        release(kernel, pid);
    }
    std::puts("PASS automatic writev and pwrite, wake races, retry, prefix, stop, exec and group exit (hosted)");
}

void competing_calls(Kernel& kernel, const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    auto& s = kernel.scheduler();
    for (auto operation : {N::write, N::writev, N::ftruncate, N::fsync, N::fdatasync})
    {
        Disk disk(image);
        disk.delay = 4;
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(
            disk,
            fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk}
        ));
        auto* root = volume->root();
        CHECK(root->create("a", fs::NodeType::regular) && root->create("b", fs::NodeType::regular));
        auto* a = root->lookup("a");
        auto* b = operation == N::writev ? root->lookup("b") : a;
        CHECK(a && b && a->sync());
        const auto pid = create(kernel);
        const auto tid = peer(kernel, pid);
        auto& p = *s.find(pid);
        auto& first = p.leader();
        auto& second = *s.find_thread(pid, tid);
        const auto install = [&](int fd, fs::Node* node)
        {
            auto id = s.allocate_description(
                {.writable = true, .flags = posix::o_APPEND, .offset = node == a ? 0u : 17u, .node = node}
            );
            CHECK(id && s.install_descriptor(p.resources(), fd, id.value()));
            return id.value();
        };
        const auto original = install(4, a);
        const auto other = install(5, b);
        const auto start = [&](auto& t, N number, uptr fd, uptr address, usize size)
        {
            activate(kernel, pid, t.tid);
            if (&t == &second)
            {
                CHECK(s.retain_description(original) && kernel.posix().duplicate_to(5, 4));
            }
            t.syscall_pending = true;
            bool complete = true;
            CHECK(
                native::dispatch(kernel, pid, {static_cast<uptr>(number), {fd, address, size}}, complete) == 0
                && !complete
            );
            CHECK(kernel.posix().activate(0));
        };
        std::memset(user(input), 'A', page);
        std::memset(user(output), 'B', page);
        start(first, N::write, 4, input, page);
        CHECK(disk.active && disk.submits == 1);
        const std::array<native::PipeVector, 2> vectors{{{output, 7}, {output + 7, page - 7}}};
        std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
        const bool writing = operation == N::write || operation == N::writev;
        start(
            second,
            operation,
            5,
            operation == N::writev ? info_address
            : writing              ? output
                                   : 0,
            operation == N::writev ? 2
            : writing              ? page
                                   : 0
        );
        auto& owner = io::requests[p.thread_index(first)];
        auto& contender = io::requests[p.thread_index(second)];
        CHECK(owner.owns && contender.ticket.thread && disk.active && disk.submits == 1);
        const bool failure = operation == N::fdatasync;
        const bool join = operation == N::fsync || operation == N::writev || failure;
        CHECK(contender.sync.retry == join && (join || !contender.owns));
        if (failure)
        {
            disk.fail_at = 2; // Both callers must observe the failed home barrier.
        }
        if (operation == N::writev)
        {
            // A shared F_SETFL must not change the saved append decision.
            auto* open = s.open_description(other);
            const sched::DescriptionPositionGuard position(s.position_lock(open));
            open->flags = 0;
        }
        for (usize turn = 0; (first.syscall_pending || second.syscall_pending) && turn < 256; ++turn)
        {
            io::poll_storage(s);
            for (auto* t : {&first, &second})
            {
                if (!t->syscall_pending || t->wait_registration.active())
                {
                    continue;
                }
                activate(kernel, pid, t->tid);
                s.settle_wait_links(0);
                bool complete = true;
                auto result = io::resume(kernel, p, *t, io::requests[p.thread_index(*t)], complete);
                CHECK(kernel.posix().activate(0));
                t->syscall_pending = !complete;
                if (complete)
                {
                    CHECK(result == (failure ? -5 : t == &first || writing ? static_cast<i64>(page) : 0));
                }
            }
        }
        CHECK(!first.syscall_pending && !second.syscall_pending && !disk.active && !io::polling && !io::owners);
        CHECK(s.open_description(original)->offset == (failure ? 0 : page) && s.release_description(original));
        CHECK(s.open_description(other)->offset == (writing ? (a == b ? 2 * page : page) : 0));
        if (failure)
        {
            CHECK(disk.barriers == 2 && !a->sync());
        }
        else if (writing)
        {
            const auto read = b->read(a == b ? page : 0, page);
            CHECK(read && read.value().size == page && !std::memcmp(read.value().data.data(), user(output), page));
        }
        else if (operation == N::fsync)
        {
            CHECK(disk.barriers == 4 && a->metadata().size == page);
        }
        else
        {
            CHECK(!a->metadata().size);
        }
        release(kernel, pid);
    }
    std::puts("PASS competing writers, descriptor replacement, truncate and joining fsync (hosted)");
}

// A copy and a write that share the target's description, in both orders. Every
// write waits for its own commit, so the second call always meets a parked owner.
void copied_files(Kernel& kernel, const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    auto& s = kernel.scheduler();
    constexpr usize copied = 2 * page + 100;
    for (const bool copy_first : {false, true})
    {
        for (const bool placed : {false, true})
        {
            Disk disk(image);
            disk.delay = 4;
            auto volume = std::make_unique<fs::Ext4FileSystem>();
            CHECK(volume->mount(
                disk,
                fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk}
            ));
            auto* root = volume->root();
            CHECK(root->create("from", fs::NodeType::regular) && root->create("to", fs::NodeType::regular));
            auto *from = root->lookup("from"), *to = root->lookup("to");
            for (usize i = 0; i < copied + 8; ++i)
            {
                *user(output + i) = static_cast<std::byte>(i / 7 + i);
            }
            std::memset(user(input), 'A', page);
            CHECK(from && to && from->write(0, {user(output), copied + 8}) && from->sync() && to->sync());
            const auto pid = create(kernel);
            const auto tid = peer(kernel, pid);
            auto& p = *s.find(pid);
            auto& copier = p.leader();
            auto& writer = *s.find_thread(pid, tid);
            const auto source = s.allocate_description({.readable = true, .offset = placed ? 3u : 8u, .node = from});
            const auto target = s.allocate_description({.writable = true, .node = to});
            CHECK(source && target && s.install_descriptor(p.resources(), 4, source.value()));
            CHECK(s.install_descriptor(p.resources(), 5, target.value()));
            const u64 start = 8;
            std::memcpy(user(info_address), &start, sizeof(start));
            const auto copy = [&]
            {
                activate(kernel, pid, copier.tid);
                copier.syscall_pending = true;
                bool complete = true;
                user::linux_file_io::FileCopy plan{.width = 8, .range = true};
                if (placed)
                {
                    plan.source_address = info_address;
                    plan.source_offset = 8;
                    plan.source_placed = true;
                }
                {
                    const auto in = kernel.posix().pin(4), out = kernel.posix().pin(5);
                    // More than the file holds: the copy ends with it.
                    const auto result =
                        io::FileCalls::copy(kernel, p, in, out, plan, 2 * copied, ~u64{0} >> 1, complete);
                    CHECK(!result && !complete);
                }
                CHECK(kernel.posix().activate(0));
            };
            const auto write = [&]
            {
                activate(kernel, pid, writer.tid);
                writer.syscall_pending = true;
                bool complete = true;
                CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(N::write), {5, input, page}}, complete) == 0);
                CHECK(!complete && kernel.posix().activate(0));
            };
            if (copy_first)
            {
                copy();
                write();
            }
            else
            {
                write();
                copy();
            }
            const auto& second = io::requests[p.thread_index(copy_first ? writer : copier)];
            CHECK(disk.active && !second.owns && second.ticket.thread);
            for (usize turn = 0; (copier.syscall_pending || writer.syscall_pending) && turn < 512; ++turn)
            {
                io::poll_storage(s);
                for (auto* t : {&copier, &writer})
                {
                    if (!t->syscall_pending || t->wait_registration.active())
                    {
                        continue;
                    }
                    activate(kernel, pid, t->tid);
                    s.settle_wait_links(0);
                    bool complete = true;
                    const auto result = io::resume(kernel, p, *t, io::requests[p.thread_index(*t)], complete);
                    CHECK(kernel.posix().activate(0));
                    t->syscall_pending = !complete;
                    CHECK(!complete || result == static_cast<i64>(t == &copier ? copied : page));
                }
            }
            CHECK(!copier.syscall_pending && !writer.syscall_pending && !io::owners && !io::polling);
            CHECK(s.open_description(target.value())->offset == copied + page && to->metadata().size == copied + page);
            CHECK(s.open_description(source.value())->offset == (placed ? 3 : copied + 8));
            const u64 end = placed ? copied + 8 : 8;
            CHECK(!std::memcmp(user(info_address), &end, sizeof(end)));
            std::vector<std::byte> all(copied + page), expected(copied + page, std::byte{'A'});
            std::memcpy(expected.data() + (copy_first ? 0 : page), user(output + 8), copied);
            for (usize at = 0; at < all.size();)
            {
                const auto part = to->read(at, page);
                CHECK(part && part.value().size && part.value().size <= all.size() - at);
                std::memcpy(all.data() + at, part.value().data.data(), part.value().size);
                at += part.value().size;
            }
            CHECK(all == expected && !native::file_request_count());
            release(kernel, pid);
        }
    }
    std::puts("PASS a copy and a write of one description keep each other's bytes (hosted)");
}

// A commit that starts between two chunks delays a read. It is not the end of the file.
void joined_read(Kernel& kernel, const std::vector<std::byte>& image)
{
    auto& s = kernel.scheduler();
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(volume->mount(disk, fs::Ext4MountOptions{.submission = &disk}));
    CHECK(volume->root()->create("read", fs::NodeType::regular));
    auto* node = volume->root()->lookup("read");
    std::memset(user(input), 'R', 3 * page);
    CHECK(node && node->write(0, {user(input), 3 * page}) && node->sync());
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    auto& t = p.leader();
    static_cast<void>(peer(kernel, pid));
    const auto id = s.allocate_description({.readable = true, .node = node});
    CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
    const std::array<native::PipeVector, 3> vectors{{{output, 9}, {output + 9, page}, {output + page + 9, page - 9}}};
    for (const bool vectored : {false, true})
    {
        std::memset(user(output), 0, 2 * page);
        std::memcpy(user(info_address), vectors.data(), sizeof(vectors));
        s.open_description(id.value())->offset = 0;
        activate(kernel, pid, pid);
        s.settle_wait_links(0);
        disk.read_cost = 2'000'000;
        t.syscall_pending = true;
        bool complete = true;
        const auto number = vectored ? N::readv : N::read;
        const uptr address = vectored ? info_address : output, count = vectored ? 3 : 2 * page;
        CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(number), {4, address, count}}, complete) == 0);
        CHECK(!complete && kernel.posix().activate(0));
        disk.read_cost = 0;
        auto& request = io::requests[p.thread_index(t)];
        CHECK(request.progress.done == page && !request.sync.mount);
        fs::SyncTicket other{};
        {
            const fs::SyncScope scope(node, other);
            CHECK(!node->sync() && other.waiting);
        }
        for (usize turn = 0; t.syscall_pending && turn < 64; ++turn)
        {
            CHECK(native::step(kernel));
        }
        CHECK(!t.syscall_pending && t.native_frame.registers[14] == 2 * page);
        CHECK(!std::memcmp(user(output), user(input), 2 * page));
        CHECK(s.open_description(id.value())->offset == 2 * page && other.poll(true) && !io::owners);
    }
    // A short pread that meets a checkpoint must keep its original pin.
    activate(kernel, pid, pid);
    s.settle_wait_links(0);
    fs::SyncTicket barrier{};
    {
        const fs::SyncScope scope(node, barrier);
        CHECK(!node->sync() && barrier.waiting);
    }
    std::memset(user(output), 0, page);
    t.syscall_pending = true;
    bool complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_PREAD64, {4, output, page, 0}}, complete) == 0 && !complete);
    CHECK(kernel.posix().close(4) && s.open_description(id.value()) && kernel.posix().activate(0));
    for (usize turn = 0; t.syscall_pending && turn < 64; ++turn)
    {
        CHECK(native::step(kernel));
    }
    CHECK(!t.syscall_pending && t.native_frame.registers[14] == page && !s.open_description(id.value()));
    CHECK(!std::memcmp(user(output), user(input), page) && barrier.poll(true) && !io::owners);
    release(kernel, pid);
}

// Others may commit without a pause. Each call still runs after a bounded number.
void passed_by(Kernel& kernel, const std::vector<std::byte>& image)
{
    auto& s = kernel.scheduler();
    for (const auto operation : {N::read, N::write, N::ftruncate, N::fsync})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.batch_operations = 1, .submission = &disk}));
        CHECK(volume->root()->create("late", fs::NodeType::regular));
        auto* node = volume->root()->lookup("late");
        CHECK(node && node->write(0, {user(input), page}));
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        auto& t = p.leader();
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.readable = true, .writable = true, .node = node});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        fs::SyncTicket other{};
        const auto commit = [&]
        {
            const fs::SyncScope scope(node, other);
            CHECK(!node->sync() && other.waiting && !other.retry);
        };
        commit();
        t.syscall_pending = true;
        bool complete = true;
        const uptr address = operation == N::ftruncate ? 0 : input;
        const usize size = operation == N::write ? 2 * page : page;
        CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(operation), {4, address, size}}, complete) == 0);
        CHECK(!complete && kernel.posix().activate(0));
        auto& request = io::requests[p.thread_index(t)];
        usize passed{};
        while (request.sync.retry && passed < 64)
        {
            // The other caller ends its commit and starts the next before this one runs.
            ++passed;
            CHECK(other.poll(true));
            commit();
            CHECK(native::step(kernel));
        }
        CHECK(passed == (operation == N::fsync ? 0 : fs::SyncTicket::join_limit));
        for (usize turn = 0; t.syscall_pending && turn < 64; ++turn)
        {
            // The second page waits for commits again.
            CHECK(request.progress.done != page || !request.sync.joins);
            CHECK(native::step(kernel));
        }
        const bool transfer = operation == N::read || operation == N::write;
        CHECK(!t.syscall_pending && t.native_frame.registers[14] == (transfer ? size : 0));
        CHECK(other.poll(true) && !disk.active && !io::owners && !io::polling);
        release(kernel, pid);
    }
}

// A write that syncs (RWF_DSYNC) has taken all its data when its sync parks.
// Then only the sync decides: its failure is the result, a signal is not.
void synced_writes(Kernel& kernel, const std::vector<std::byte>& image)
{
    auto& s = kernel.scheduler();
    for (const bool failing : {true, false})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.batch_operations = 1, .submission = &disk}));
        CHECK(volume->root()->create("late", fs::NodeType::regular));
        auto* node = volume->root()->lookup("late");
        CHECK(node && node->write(0, {user(input), page}));
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        auto& t = p.leader();
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.readable = true, .writable = true, .node = node});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        fs::SyncTicket other{};
        {
            const fs::SyncScope scope(node, other);
            CHECK(!node->sync() && other.waiting && !other.retry);
        }
        t.syscall_pending = true;
        bool complete = true;
        const auto operation = failing ? N::write : N::fsync;
        CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(operation), {4, input, page}}, complete) == 0);
        CHECK(!complete && kernel.posix().activate(0));
        auto& request = io::requests[p.thread_index(t)];
        CHECK(request.sync.retry == failing);
        const auto before = volume->durable_report().commits;
        if (failing)
        {
            request.call.vector_flags = user::linux_file_io::rwf_dsync;
        }
        else
        {
            request.progress.done = page; // The write part is over.
            io::stop_signal(request).store(true);
        }
        CHECK(other.poll(true));
        const auto barriers = disk.barriers;
        for (usize turn = 0; t.syscall_pending && turn < 64; ++turn)
        {
            if (failing && request.call.kind == io::Kind::sync && !disk.fail_at)
            {
                CHECK(request.progress.done == page);
                disk.fail_at = disk.barriers + 1;
            }
            CHECK(native::step(kernel));
        }
        CHECK(!t.syscall_pending);
        CHECK(static_cast<i64>(t.native_frame.registers[14]) == (failing ? -5 : static_cast<i64>(page)));
        CHECK(failing || (volume->durable_report().commits == before && disk.barriers == barriers));
        CHECK(!disk.active && !io::owners && !io::polling);
        release(kernel, pid);
    }
}

void stopped_truncation(Kernel& kernel, const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    auto& s = kernel.scheduler();
    enum class Case
    {
        descriptor,
        path,
        opening,
        late_open,
        killed
    };
    for (auto scenario : {Case::descriptor, Case::path, Case::opening, Case::late_open, Case::killed})
    {
        const bool path = scenario == Case::path;
        const bool opening = scenario == Case::opening || scenario == Case::late_open || scenario == Case::killed;
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(
            disk,
            fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk}
        ));
        auto* root = volume->root();
        CHECK(root->create("target", fs::NodeType::regular) && root->create("other", fs::NodeType::regular));
        auto* target = root->lookup("target");
        auto* other = root->lookup("other");
        CHECK(target && other && target->write(0, {user(input), page}));
        const auto pid = create(kernel);
        auto& p = *s.find(pid);
        auto& t = p.leader();
        activate(kernel, pid, pid);
        CHECK(target->retain());
        auto id =
            path ? Result<u16>{sched::invalid_description} : s.allocate_description({.writable = true, .node = target});
        CHECK(id);
        fs::SyncTicket writer{};
        {
            const fs::SyncScope scope(other, writer);
            usize offset{};
            CHECK(!other->write_some(offset, {user(input), page}, false) && writer.waiting);
        }
        t.syscall_pending = true;
        bool complete = true;
        if (path)
        {
            CHECK(
                io::FileCalls::prepare(
                    kernel,
                    p,
                    0,
                    complete,
                    [&](io::Request& request) -> i64
                    {
                        request.truncation.node = target;
                        return -11;
                    }
                )
                == 0
            );
        }
        else if (opening)
        {
            // Model the open after path resolution, before descriptor publication.
            auto slot = s.reserve_descriptor_slot(p.resources(), 4);
            CHECK(slot && slot.value().fd == 4 && s.retain_description(id.value()));
            CHECK(
                io::FileCalls::prepare(
                    kernel,
                    p,
                    0,
                    complete,
                    [&](io::Request& request) -> i64
                    {
                        request
                            .truncation = {slot.value(), id.value(), nullptr, posix::o_WRONLY | posix::o_TRUNC, page};
                        return -11;
                    }
                )
                == 0
            );
        }
        else
        {
            CHECK(s.install_descriptor(p.resources(), 4, id.value()));
            CHECK(native::dispatch(kernel, pid, {OK_SYS_FTRUNCATE, {4, 0}}, complete) == 0);
            CHECK(s.close_descriptor(p.resources(), 4));
        }
        auto& request = io::requests[p.thread_index(t)];
        CHECK(!complete && request.sync.retry && request.owns && kernel.posix().activate(0));
        native::private_jobctl_stop(kernel, p, 19);
        for (usize turn = 0; !p.job_control().stopped && turn < 64; ++turn)
        {
            CHECK(native::step(kernel));
        }
        CHECK(p.job_control().stopped && t.syscall_pending && !io::owners && !request.owns);
        CHECK(writer.poll() && target->metadata().size == page && (path || s.open_description(id.value())));
        CHECK(!opening || request.truncation.slot);
        // Keep the submission pending through the wait registration poll.
        disk.delay = 4;
        static_cast<void>(native::private_generate_signal(kernel, p, {{18, 0, 1, 0}}));
        CHECK(!p.job_control().stopped && native::step(kernel) && t.syscall_pending);
        CHECK(request.sync.waiting && !request.sync.retry && disk.active);
        CHECK(!opening || request.truncation.slot);
        const auto commits = volume->durable_report().commits;
        if (scenario == Case::late_open)
        {
            // A peer finishes the truncate, then fails its own sync.
            CHECK(other->query_metadata() && !disk.active && !target->query_metadata().value().size);
            disk.fail_journal = true;
            CHECK(!other->sync() && disk.failed_read);
        }
        if (scenario == Case::killed)
        {
            static_cast<void>(s.request_group_exit(pid, {0, 9}));
        }
        for (usize turn = 0; request.caller.tid && turn < 64; ++turn)
        {
            CHECK(native::step(kernel));
        }
        CHECK(!request.caller.tid && !disk.active && volume->durable_report().commits == commits + 1);
        if (scenario == Case::killed)
        {
            CHECK(!io::owners && !io::polling && !target->metadata().size);
            CHECK(!p.fd_table().entry(4)->used && !p.fd_table().entry(4)->reservation);
            CHECK(!s.open_description(id.value()));
            release(kernel, pid);
            continue;
        }
        CHECK(!t.syscall_pending);
        CHECK(t.native_frame.registers[14] == (opening ? 4u : 0u));
        CHECK(scenario == Case::late_open || !target->metadata().size);
        if (path)
        {
            CHECK(kernel.posix().publish_truncate(request.truncation).status().code() == StatusCode::bad_descriptor);
        }
        else
        {
            CHECK(opening ? p.fd_table().entry(4)->description == id.value() : !s.open_description(id.value()));
        }
        release(kernel, pid);
    }
}

void deferred_cleanup(const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(
        volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 2, .submission = &disk})
    );
    auto* root = volume->root();
    CHECK(root->create("live", fs::NodeType::regular) && root->create("orphan", fs::NodeType::regular));
    auto* live = root->lookup("live");
    auto orphan = root->lookup_child_retained("orphan");
    CHECK(live && orphan && orphan.value()->write(0, {user(input), page}) && volume->sync());
    CHECK(volume->commit_due(1) && root->remove("orphan", false));
    const auto before = volume->durable_report();
    fs::SyncTicket writer{};
    {
        const fs::SyncScope scope(live, writer);
        usize offset{};
        CHECK(!live->write_some(offset, {user(input), page}, false) && writer.waiting);
    }
    CHECK(orphan.value()->release() && disk.active && writer.poll(true));
    const auto pending = volume->durable_report();
    CHECK(pending.commits == before.commits + 1 && pending.batched_operations == before.batched_operations + 2);
    CHECK(pending.staged_blocks && !pending.dirty_pages);
    CHECK(volume->commit_due(5'000'000'000) && volume->durable_report().staged_blocks);
    CHECK(volume->commit_due(5'000'000'001));
    const auto after = volume->durable_report();
    CHECK(!after.staged_blocks && after.commits == pending.commits + 1);
    CHECK(after.batched_operations == pending.batched_operations + 1);
}

void shrink_append_cut(const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(
        volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk})
    );
    CHECK(volume->root()->create("tail", fs::NodeType::regular));
    auto* file = volume->root()->lookup("tail");
    constexpr usize block = 1024, end = 513;
    std::array<std::byte, block> data{};
    data.fill(std::byte{'x'});
    CHECK(file && file->write(0, data) && file->truncate(end) && file->sync());

    // One dirty page now mixes a committed block and a fresh block.
    data.fill(std::byte{'y'});
    fs::SyncTicket writer{};
    {
        const fs::SyncScope scope(file, writer);
        usize offset{};
        CHECK(!file->write_some(offset, data, true) && writer.waiting && writer.offset == end);
    }
    CHECK(disk.borrowed.size() == 1 && disk.borrowed.front().bytes.front() == std::byte{'y'});
    for (usize turn = 0; turn < 16; ++turn)
    {
        CHECK(writer.poll().code() == StatusCode::would_block && writer.waiting);
        if (disk.borrowed.size() == 1 && disk.borrowed.front().bytes.front() == std::byte{'x'})
        {
            break;
        }
    }
    // Cut after commit, before the overwrite of the retained block.
    CHECK(disk.barriers == 1 && disk.borrowed.size() == 1 && disk.borrowed.front().bytes[end] == std::byte{'y'});
    Disk cold(disk.image);
    auto recovered = std::make_unique<fs::Ext4FileSystem>();
    CHECK(recovered->mount(cold));
    auto* replayed = recovered->root()->lookup("tail");
    CHECK(replayed);
    const auto read = replayed->read(0, end + block);
    CHECK(read && read.value().size == end + block);
    for (usize i = 0; i < end + block; ++i)
    {
        CHECK(read.value().data[i] == (i < end ? std::byte{'x'} : i < block ? std::byte{} : std::byte{'y'}));
    }
    CHECK(writer.poll(true));
    const auto complete = file->read(end, block);
    CHECK(complete && complete.value().size == block && !std::memcmp(complete.value().data.data(), data.data(), block));
}

void checkpoint_helpers(const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(
        volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &disk})
    );
    auto* root = volume->root();
    CHECK(root->create("helper", fs::NodeType::regular));
    auto* node = root->lookup("helper");
    CHECK(node && node->sync());
    const auto start = [&](fs::SyncTicket& ticket, usize offset)
    {
        const fs::SyncScope scope(node, ticket);
        CHECK(!node->write_some(offset, {user(input), page}, false) && disk.active && ticket.waiting);
    };
    fs::SyncTicket writer{};
    start(writer, 0);
    const auto stale = writer;
    std::atomic<bool> go{};
    auto assist = [&](smp::CpuId cpu)
    {
        const smp::ScopedHostedCpu other(cpu);
        while (!go.load())
        {
            std::this_thread::yield();
        }
        static_cast<void>(stale.ready(stale.mount, stale.serial, stale.request));
    };
    std::thread one(assist, 1), two(assist, 2);
    go.store(true);
    one.join();
    two.join();
    CHECK(!disk.active && disk.submits == 1);
    {
        const smp::ScopedHostedCpu other(1);
        CHECK(writer.poll().code() == StatusCode::would_block && disk.submits == 2);
    }
    CHECK(stale.ready(stale.mount, stale.serial, stale.request) && disk.active);
    // A namespace operation drains the owner and cannot reuse its bytes early.
    CHECK(root->remove("helper", false) && !disk.active);
    CHECK(writer.poll() && !writer.mount);
    CHECK(root->create("next", fs::NodeType::regular));
    node = root->lookup("next");
    CHECK(node);
    start(writer, 0);
    auto late = stale;
    CHECK(late.poll() && disk.active);
    CHECK(volume->freeze_clean() && !disk.active && volume->durable_report().frozen);
    CHECK(writer.poll() && !writer.mount);
    Disk cold(disk.image);
    auto reopened = std::make_unique<fs::Ext4FileSystem>();
    CHECK(reopened->mount(cold, fs::Ext4MountOptions{.page_memory = &memory}));
    auto* file = reopened->root()->lookup("next");
    CHECK(file);
    cold.reads = 0;
    auto read = [&](smp::CpuId cpu)
    {
        const smp::ScopedHostedCpu other(cpu);
        const auto data = file->read(0, page);
        CHECK(data && data.value().size == page && !std::memcmp(data.value().data.data(), user(input), page));
    };
    std::thread reader(read, 1);
    read(0);
    reader.join();
    CHECK(cold.reads == 5); // One inode read, one fill of four blocks.
    std::puts("PASS concurrent pollers, migration, late tickets, unlink, freeze and one cold fill (hosted)");
}

void mixed_mappings(Kernel& kernel, fs::Node& node)
{
    struct Picture final : ModuleFileOperations
    {
        usize opens{}, closes{}, releases{};
        const sched::ProcessResources* child{};

        void map_open(ModuleFile&, void*) override
        {
            ++opens;
        }

        void map_close(ModuleFile&, void*) override
        {
            ++closes;
            if (closes == 1)
            {
                CHECK(child && child->mm.dead && !child->native_space.root && child->native_pages.empty());
            }
        }

        void release(ModuleFile&) override
        {
            ++releases;
        }
    } picture;

    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& parent = kernel.scheduler().find(pid)->resources();
    const auto data = input;
    const auto view = data + hw::page_size;
    auto map_data = [&](uptr address)
    {
        return native::native_mmap(
            parent,
            address,
            hw::page_size,
            3,
            posix::map_SHARED | posix::map_FIXED,
            3,
            0,
            &node,
            0,
            {},
            true
        );
    };
    CHECK(map_data(data));
    auto& table = fs::kernel_module_files;
    constexpr auto slot = fs::kernel_file_slot;
    auto region = table.register_region(slot, fs::window_major, fs::window_minor, 1, "window", picture, nullptr);
    CHECK(region && table.add_node(slot, region.value(), fs::window_minor, "windows", 0666));
    auto entry = table.find_node(-1, "windows");
    CHECK(entry);
    auto handle = table.open_node(*entry, 0, {});
    CHECK(handle);
    auto file = table.acquire(handle.value());
    CHECK(file && table.put(handle.value()));
    auto map_picture = [&](uptr address)
    {
        return native::native_mmap_module(
            parent,
            address,
            hw::page_size,
            true,
            file.value(),
            &picture,
            0,
            hw::page_read,
            true
        );
    };
    CHECK(map_picture(view));
    auto* mapped = native::disk::find(node);
    CHECK(mapped && mapped->aliases == 1);
    {
        auto* page_zero = native::disk::lookup(*mapped, 0);
        CHECK(page_zero);
        auto* visible = native::disk::bytes(*page_zero);
        auto saved = *visible;
        *visible = std::byte{'m'};
        sched::OpenFileDescription open{.used = true, .readable = true, .writable = true, .node = &node};
        CHECK(!io::Slice::try_page(open, parent.native_space, false, output, 1, 0));
        CHECK(kernel.posix().pread(open, {user(output), 1}, 0) && *user(output) == std::byte{'m'});
        *user(output) = saved;
        const posix::FileWriteGuard guard(&open);
        CHECK(guard.status());
        auto written = io::Slice::try_page(open, parent.native_space, true, output, 1, 0);
        CHECK(written && *written && written->value() == 1 && *visible == saved);
    }
    CHECK(native::native_mprotect(parent, data, 2 * hw::page_size, 3).code() == StatusCode::denied);
    const auto child_pid = fork(kernel, pid);
    const auto* child = &kernel.scheduler().find(child_pid)->resources();
    picture.child = child;
    CHECK(picture.opens == 1 && native::module_mappings.areas_of(child) == 1 && mapped->aliases == 2);
    const auto& inherited = child->native_pages[native::record_at(child->native_pages, data)];
    const auto& original = parent.native_pages[native::record_at(parent.native_pages, data)];
    CHECK(inherited.physical_address == original.physical_address && inherited.shm_slot != original.shm_slot);
    CHECK(inherited.copy_on_write && !(inherited.flags & hw::page_write));
    raw_exit(kernel, child_pid, child_pid, 0);
    CHECK(picture.closes == 1 && !picture.releases && mapped->aliases == 1);
    activate(kernel, pid, pid);
    CHECK(kernel.posix().wait(pid, child_pid));

    // A refused replacement must leave the picture and the file alias intact.
    parent.limits.address_space.current = 0;
    CHECK(map_data(view).status().code() == StatusCode::no_memory);
    parent.limits.address_space.current = ~u64{0};
    CHECK(picture.closes == 1 && mapped->aliases == 1);
    CHECK(table.reference(file.value()) && map_picture(data));
    CHECK(!native::disk::find(node) && native::module_mappings.areas_of(&parent) == 2);
    CHECK(map_data(view) && picture.closes == 2);
    CHECK(native::native_munmap(parent, data, 2 * hw::page_size));
    CHECK(picture.closes == 3 && picture.releases == 1 && !native::disk::find(node));
    CHECK(table.unregister_region(slot, region.value()));
    CHECK(kernel.posix().activate(0));
    release(kernel, pid);
}

#ifdef OK_HOST_PATH_METRICS
void positioned_work(Kernel& kernel, fs::Node* file, Disk* device, bool ext4 = false)
{
    namespace fio = ok::user::linux_file_io;
    const char* type = ext4 ? "ext4" : device ? "FAT" : "RAM";
    constexpr auto start = hw::user_begin;
    std::memset(user(start), 73, 65536);
    CHECK(file && file->write(0, {user(start), 65536}));
    if (ext4)
    {
        CHECK(file->sync());
    }
    auto& scheduler = kernel.scheduler();
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& process = *scheduler.find(pid);
    const auto id = scheduler.allocate_description({.readable = true, .writable = true, .node = file});
    CHECK(id && scheduler.install_descriptor(process.resources(), 4, id.value()));
    const auto call = [&](N number, usize length)
    {
        activate(kernel, pid, pid);
        bool done = true;
        process.leader().syscall_pending = true;
        fio::positioned_calls = fio::positioned_fallbacks = 0;
        mock::copies = mock::outputs = 0;
        fs::path_metrics = {};
        const auto result = native::dispatch(kernel, pid, {static_cast<uptr>(number), {4, start, length, 0}}, done);
        CHECK(done && kernel.posix().activate(0));
        process.leader().syscall_pending = false;
        return result;
    };
    CHECK(call(N::pread64, page) == page);
    const auto reads = device ? device->reads : 0;
    for (usize length : {1u, 4096u, 65536u})
    {
        for (auto number : {N::pwrite64, N::pread64})
        {
            const bool writing = number == N::pwrite64;
            user(start)[length - 1] = writing ? std::byte{69} : std::byte{};
            CHECK(call(number, length) == static_cast<i64>(length) && user(start)[length - 1] == std::byte{69});
            const auto work = fs::path_metrics;
            std::printf(
                "%s %s bytes=%zu calls=%zu copies=%zu admissions=%u ranges=%u provider copies=%u retains=%u\n",
                type,
                writing ? "pwrite" : "pread",
                length,
                fio::positioned_calls,
                static_cast<usize>(mock::copies + mock::outputs),
                work.operations,
                work.range_reads + work.range_writes,
                work.provider_copies,
                work.description_retains
            );
            CHECK(fio::positioned_calls == 1 && mock::copies + mock::outputs == 1 && !fio::positioned_fallbacks);
            CHECK(writing || length > page || !work.description_retains);
            if (ext4)
            {
                CHECK(work.operations == 1 && !work.inode_stores && !work.page_probes);
                if (length <= page)
                {
                    CHECK(work.direct_copies == 1 && work.file_lookups == 1 && !work.provider_copies);
                }
                else
                {
                    CHECK((writing ? work.range_writes : work.range_reads) == 1);
                }
                CHECK(work.page_lookups == 1 && !work.metadata);
            }
            else if (device)
            {
                CHECK(work.fat_hits == 1);
            }
            else
            {
                CHECK(work.read_locks == static_cast<unsigned>(writing));
            }
        }
    }
    CHECK(!device || device->reads == reads);
    mock::write_forbidden = start + page;
    CHECK(call(N::pread64, 2 * page) == page && fio::positioned_fallbacks == 1);
    mock::write_forbidden = 0;
    CHECK(file->sync());
    CHECK(file->truncate(1) && call(N::pread64, page) == 1);
    CHECK(file->sync());
    release(kernel, pid);
}
#endif
void borrowed_writeback(const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .submission = &disk}));
    CHECK(volume->root()->create("borrow", fs::NodeType::regular));
    auto* node = volume->root()->lookup("borrow");
    std::array<std::byte, page> data{};
    CHECK(node && node->write(0, data) && node->sync());
    data.fill(std::byte{'b'});
    CHECK(node->write(0, data));
    const auto frame = node->page_cache()->lookup(0);
    CHECK(frame);
    const auto* bytes = reinterpret_cast<const std::byte*>(frame.value().address);
    fs::SyncTicket owner{};
    {
        const fs::SyncScope scope(node, owner);
        CHECK(!node->sync() && owner.mount);
    }
    // The four 1 KiB submissions must borrow this page until completion.
    usize submitted{};
    for (usize turns = 0; owner.mount && turns < 64; ++turns)
    {
        if (disk.active && submitted < page && disk.borrowed.size() == 1
            && disk.borrowed.front().bytes.data() == bytes + submitted)
        {
            CHECK(disk.borrowed.front().bytes.size() == 1024);
            fs::SyncTicket contender{};
            const fs::SyncScope scope(node, contender);
            usize at = submitted;
            const std::byte replacement{'c'};
            CHECK(!node->write_some(at, {&replacement, 1}, false) && contender.retry);
            CHECK(!std::memcmp(bytes, data.data(), page));
            submitted += 1024;
        }
        auto status = owner.poll();
        CHECK(status || status.code() == StatusCode::would_block);
    }
    CHECK(!owner.mount && submitted == page && !volume->durable_report().dirty_pages);
    std::puts("PASS delayed writeback borrows the dirty frame and excludes writers (hosted)");
}

void declined_transfer_error(fs::Node& node)
{
    // A failed gate handoff supersedes an earlier request for staging.
    const auto* saved = fs::mapped::provider;
    auto provider = *saved;
    provider.transfer = [](fs::Node&, usize, fs::mapped::Transfer& transfer) -> Result<usize>
    {
        static_cast<void>(transfer.decline());
        return Status::io_error("checkpoint failed");
    };
    fs::mapped::provider = &provider;
    const sched::OpenFileDescription entry{.readable = true, .writable = true, .node = &node};
    for (bool writing : {false, true})
    {
        auto result = io::Slice::try_page(entry, {}, writing, input, page, 0);
        CHECK(result && !*result && result->status().code() == StatusCode::io_error);
    }
    fs::mapped::provider = saved;
}

void cached_transfers(Kernel& kernel, const std::vector<std::byte>& image, memory::MemoryManager& memory)
{
    using S = smp::FreeSyscall;
    for (u32 batch : {32u, 2u, 1u})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(
            disk,
            fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = batch, .submission = &disk}
        ));
        auto* root = volume->root();
        CHECK(root->create("cached", fs::NodeType::regular));
        auto* node = root->lookup("cached");
        std::memset(user(input), 'a', page);
        CHECK(node && node->write(0, {user(input), page}) && node->sync());
        if (batch == 1)
        {
            declined_transfer_error(*node);
        }
        auto frame = node->page_cache()->lookup(0);
        CHECK(frame);
        auto* bytes = reinterpret_cast<std::byte*>(frame.value().address);

        const auto pid = create(kernel);
        activate(kernel, pid, pid);
        auto& s = kernel.scheduler();
        auto& p = *s.find(pid);
        auto& t = p.leader();
        const auto id = s.allocate_description({.readable = true, .writable = true, .offset = 17, .node = node});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        auto& request = io::requests[p.thread_index(t)];
        native::ReturnBudget budget{mock::now, ~u64{0}, 0};
        auto call = [&](S name, uptr address)
        {
            auto& registers = t.native_frame.registers;
            registers[14] = name == S::fsync ? 74 : name == S::pwrite64 ? 18 : 17;
            registers[9] = 4;
            registers[10] = address;
            registers[11] = page;
            registers[5] = 0;
            budget.sample = mock::now;
            fs::path_metrics = {};
            return native::repeat_file(kernel, p, t, t.native_frame, name, budget);
        };
        auto check_copy = [&]
        {
            CHECK(fs::path_metrics.operations == 1 && fs::path_metrics.file_lookups == 1);
            CHECK(fs::path_metrics.direct_copies == 1 && !fs::path_metrics.staged_copies);
        };
        const auto outputs = mock::outputs;
        CHECK(call(S::pread64, output + 1) == page);
        CHECK(mock::outputs == outputs + 1 && mock::output_source == bytes);
        CHECK(!std::memcmp(user(output + 1), user(input), page));
        check_copy();

        io::Request blocker{};
        blocker.caller = {pid, t.tid};
        blocker.index = p.thread_index(t);
        blocker.writer = sched::lock_file_key(id.value(), *s.open_description(id.value()));
        CHECK(io::acquire(s, blocker) && blocker.owns);
        CHECK(!call(S::pwrite64, input) && !t.wait_registration.active() && !request.caller.tid);
        io::drop_claims(s, blocker);

        mock::forbidden = input;
        CHECK(call(S::pwrite64, input) == -14 && !volume->durable_report().dirty_pages);
        mock::forbidden = 0;
        CHECK(!std::memcmp(bytes, user(input), page));
        std::memset(user(output), 'x', page * 2);
        mock::write_forbidden = output + page;
        CHECK(call(S::pread64, output + page / 2) == page / 2);
        mock::write_forbidden = 0;
        CHECK(!std::memcmp(bytes, user(output + page / 2), page / 2) && *user(output + page) == std::byte{'x'});

        if (batch > 1)
        {
            const auto inputs = mock::copies;
            std::memset(user(input), 'b', page);
            mock::input_hook = [](uptr, usize) { CHECK(fs::mapped::gate.owned_by_current_cpu()); };
            CHECK(call(S::pwrite64, input) == page);
            mock::input_hook = nullptr;
            CHECK(mock::copies == inputs + 1 && mock::input_destination == bytes);
            check_copy();
            CHECK(!std::memcmp(bytes, user(input), page));
            CHECK(call(S::fsync, 0) == 0);
        }
        else
        {
            // Only half the input is readable when the checkpoint takes ownership.
            std::memset(user(input), 'c', page);
            mock::forbidden = input + page;
            CHECK(call(S::pwrite64, input + page / 2) == 0);
            mock::forbidden = 0;
            CHECK(request.sync.accepted == page / 2);
        }
        CHECK(budget.file_pending && request.sync.mount && request.owns);
        const auto before = t.io.read();
        CHECK(s.open_description(id.value())->offset == 17);
        const auto inputs = mock::copies;
        std::memset(user(input), 'd', page * 2);
        CHECK(s.close_descriptor(p.resources(), 4) && s.open_description(id.value()));
        t.syscall_pending = true;
        bool complete = true;
        CHECK(!io::park_sync(s, request, complete) && !complete);
        CHECK(kernel.posix().activate(0));
        for (usize turns = 0; turns < 128 && t.syscall_pending; ++turns)
        {
            mock::now += 2'000'000;
            CHECK(native::step(kernel));
        }
        CHECK(!t.syscall_pending && !s.open_description(id.value()) && !request.caller.tid && !io::owners);
        CHECK(mock::copies == inputs && t.native_frame.registers[14] == (batch > 1 ? 0 : page / 2));
        const auto after = t.io.read();
        CHECK(after.syscw - before.syscw == (batch == 1));
        CHECK(after.wchar - before.wchar == (batch > 1 ? 0 : page / 2));
        CHECK(!volume->durable_report().dirty_pages);
        auto data = node->read(0, page);
        CHECK(data && data.value().size == page);
        CHECK(data.value().data[0] == (batch > 1 ? std::byte{'b'} : std::byte{'c'}));
        CHECK(data.value().data[page - 1] == (batch > 1 ? std::byte{'b'} : std::byte{'a'}));
        if (batch == 2)
        {
            CHECK(root->create("prime", fs::NodeType::regular));
            // A wide input can fault after a full page. Never read the suffix on resume.
            activate(kernel, pid, pid);
            auto wide = s.allocate_description({.writable = true, .node = node});
            CHECK(wide && s.install_descriptor(p.resources(), 4, wide.value()));
            t.syscall_pending = true;
            t.native_frame.registers[14] = 18;
            complete = true;
            mock::forbidden = input + 2 * page;
            CHECK(!native::dispatch(
                kernel,
                pid,
                {static_cast<uptr>(N::pwrite64), {4, input + page / 2, 2 * page, 0}},
                complete
            ));
            mock::forbidden = 0;
            CHECK(!complete && request.sync.accepted == page + page / 2 && kernel.posix().activate(0));
            const auto copied = mock::copies;
            for (usize turns = 0; turns < 128 && t.syscall_pending; ++turns)
            {
                mock::now += 2'000'000;
                CHECK(native::step(kernel));
            }
            CHECK(!t.syscall_pending && t.native_frame.registers[14] == page + page / 2);
            CHECK(mock::copies == copied && node->query_metadata().value().size == page + page / 2);
        }
        release(kernel, pid);
    }
    std::puts("PASS single cache copy, fault prefix, writer conflict and parked checkpoint (hosted)");
}

void checkpoints(Kernel& kernel, const char* path, const char* legacy)
{
    const auto image = read_image(path);
    const auto populate = [](fs::Ext4FileSystem& fs)
    {
        CHECK(fs.root()->create("test", fs::NodeType::regular));
        auto* node = fs.root()->lookup("test");
        CHECK(node && node->write(0, {user(input), page}));
        return node;
    };
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.batch_operations = 1}));
        auto* node = populate(*volume);
        CHECK(node->sync());
        const auto before = disk.image;
        // Fail the inode table reread for save_inode after mapping an overwrite.
        disk.fail_inode = true;
        usize offset{};
        std::memset(user(output), 'Z', 1024);
        CHECK(!node->write_some(offset, {user(output), 1024}, false) && disk.failed_read);
        CHECK(disk.image == before);
    }
    {
        Disk disk(read_image(legacy));
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk));
        auto* node = populate(*volume);
        CHECK(node->truncate(page - 1) && node->sync());
        // Only the first byte was visible through the old inode.
        usize offset = page - 2;
        disk.fail_inode = true;
        std::memset(user(output), 'Y', 2);
        const auto count = node->write_some(offset, {user(output), 2}, false);
        CHECK(disk.failed_read && count && count.value() == 1);
        disk.fail_inode = false;
        const auto last = node->read(offset, 2);
        CHECK(last && last.value().size == 1 && last.value().data[0] == std::byte{'Y'});
    }
    // Fail the next block after an overwrite, extension or hole fill.
    for (usize size : {page, usize{1023}, usize{1022}, usize{0}})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(disk, fs::Ext4MountOptions{.batch_operations = 32}));
        auto* node = populate(*volume);
        CHECK(node->truncate(size));
        if (!size)
        {
            CHECK(node->write(1024, {user(input), 1}));
        }
        CHECK(node->sync());
        auto& s = kernel.scheduler();
        const auto pid = create(kernel);
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.writable = true, .offset = 1022, .node = node});
        CHECK(id && s.install_descriptor(s.find(pid)->resources(), 4, id.value()));
        disk.trace.clear();
        disk.fail_after_write = true;
        std::memset(user(output), 'Z', 3);
        bool done = true;
        const auto count = native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, output, 3}}, done);
        CHECK(disk.failed_read && disk.trace.size() == 1);
        CHECK(disk.image[disk.trace.front() * 512 + 1022] == std::byte{'Z'});
        const i64 visible = size == page ? 2 : size == 1023 ? 1 : 0;
        CHECK(done && count == (visible ? visible : -5));
        CHECK(s.open_description(id.value())->offset == 1022 + static_cast<usize>(visible));
        CHECK(kernel.posix().activate(0));
        release(kernel, pid);
    }
    Disk baseline(image);
    {
        auto fs = std::make_unique<fs::Ext4FileSystem>();
        CHECK(fs->mount(baseline));
        auto* node = populate(*fs);
        const auto before = fs->durable_report();
        baseline.observe = fs.get();
        CHECK(node->sync());
        baseline.observe = nullptr;
        const auto after = fs->durable_report();
        CHECK(before.staged_blocks && after.commits == before.commits + 1 && !after.staged_blocks);
        CHECK(baseline.observed.profile == before.profile && baseline.observed.commits == before.commits);
        CHECK(
            baseline.observed.next_sequence == before.next_sequence
            && baseline.observed.staged_blocks == before.staged_blocks
        );
        CHECK(after.next_sequence == before.next_sequence + 1 && after.batched_operations > before.batched_operations);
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
        for (usize failure = 0; failure <= 4; ++failure)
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
            disk.delay = 2;
            disk.fail_at = failure;
            t.syscall_pending = true;
            bool complete = true;
            io::exec_drain[p.process_slot()] = !failure;
            CHECK(native::dispatch(kernel, pid, {static_cast<uptr>(operation), {4}}, complete) == 0 && !complete);
            CHECK(s.close_descriptor(p.resources(), 4));
            CHECK(kernel.posix().activate(0));
            if (!failure)
            {
                CHECK(!disk.active && !io::owners && s.open_description(id.value()));
                io::end_drain(s, p);
                CHECK(native::step(kernel) && t.syscall_pending);
            }
            if (operation == N::fsync)
            {
                action(kernel, pid, handler);
                CHECK(
                    native::private_generate_signal(kernel, p, {{sigchld, 0, 1, 0}})
                    == native::JobSignalOutcome::accepted
                );
                CHECK(!t.probe && t.wait_registration.active() && pending(pid).info.signal == sigchld);
            }
            if (!failure)
            {
                // No housekeeping or second caller can advance this mount.
                native::private_jobctl_stop(kernel, p, 19);
                CHECK(!p.job_control().stopped && disk.active);
                const auto& request = io::requests[p.thread_index(t)];
                CHECK(!request.position && !request.writer);
            }
            for (usize turns = 0; t.syscall_pending && turns < 128; ++turns)
            {
                CHECK(disk.active && t.wait_registration.active() && s.open_description(id.value()));
                if (disk.barriers == 3)
                {
                    // Home flush completed. Empty-log flush is still pending.
                    const auto report = volume->durable_report();
                    CHECK(report.commits == 1 && !report.staged_blocks);
                }
                mock::now += 2'000'000;
                CHECK(native::step(kernel));
            }
            CHECK(!t.syscall_pending && !disk.active && !s.open_description(id.value()));
            CHECK(p.job_control().stopped == !failure && !io::owners);
            const auto result = t.native_frame.registers[operation == N::sync_persistent ? 0 : 14];
            CHECK(static_cast<i64>(result) == (failure ? -5 : 0));
            CHECK(disk.barriers == (failure ? failure : 4));
            CHECK(volume->durable_report().commits == (!failure || failure > 2 ? 1 : 0));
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
        disk.delay = 2;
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
    alignas(4096) static std::array<std::byte, 512 * page> ram{};
    static memory::MemoryManager memory;
    memory::PhysicalMemoryMap map;
    CHECK(
        map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable}, memory::MapSource::fdt)
    );
    CHECK(map.normalize(page) && memory.initialize(map, page) && memory.initialize_objects());
    borrowed_writeback(image, memory);
    cached_transfers(kernel, image, memory);
    {
        Disk disk(image);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK(mount->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1}));
        auto* target = populate(*mount);
        fs::SyncTicket ticket{.yield = [](u64) { return true; }};
        usize offset = page;
        {
            const fs::SyncScope scope(target, ticket);
            CHECK(!target->write_some(offset, {user(input), page}, false) && ticket.mount);
        }
        usize blocks{};
        while (ticket.mount)
        {
            const auto before = disk.trace.size();
            const auto status = ticket.poll();
            CHECK(!ticket.waiting && (status || status.code() == StatusCode::would_block));
            blocks += disk.trace.size() == before + 1;
        }
        CHECK(blocks >= 9 && !disk.submits && !mount->durable_report().dirty_pages);
        mixed_mappings(kernel, *target);
    }
    // Reclaim checkpoints byte one. The next page's parked commit fails.
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(volume->mount(
            disk,
            fs::Ext4MountOptions{.page_memory = &memory, .cache_pages = 1, .batch_operations = 1, .submission = &disk}
        ));
        auto* file = populate(*volume);
        CHECK(file->write(page, {user(input), page}) && file->sync());
        const auto before = volume->durable_report().commits;
        const auto pid = create(kernel);
        auto& s = kernel.scheduler();
        auto& p = *s.find(pid);
        auto& t = p.leader();
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.writable = true, .offset = page - 1, .node = file});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        disk.fail_at = 1;
        disk.delay = 3;
        t.syscall_pending = true;
        bool done = true;
        CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, input, 2}}, done) == 0 && !done);
        CHECK(kernel.posix().activate(0));
        for (usize turn = 0; t.syscall_pending && turn < 64; ++turn)
        {
            CHECK(native::step(kernel));
        }
        CHECK(!t.syscall_pending && t.native_frame.registers[14] == 1);
        CHECK(s.open_description(id.value())->offset == page);
        CHECK(volume->durable_report().commits == before + 1 && !file->sync());
        release(kernel, pid);
    }
#ifdef OK_HOST_PATH_METRICS
    {
        Disk disk(image);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK(mount->mount(disk, fs::Ext4MountOptions{.page_memory = &memory}));
        auto* root = mount->root();
        CHECK(root->create("ranges", fs::NodeType::regular));
        auto* file = root->lookup("ranges");
        positioned_work(kernel, file, &disk, true);
        CHECK(!mount->durable_report().dirty_pages);
    }
#endif
    automatic_writes(kernel, image, memory);
    competing_calls(kernel, image, memory);
    copied_files(kernel, image, memory);
    joined_read(kernel, image);
    passed_by(kernel, image);
    synced_writes(kernel, image);
    stopped_truncation(kernel, image, memory);
    deferred_cleanup(image, memory);
    shrink_append_cut(image, memory);
    checkpoint_helpers(image, memory);
    for (const bool failure : {false, true})
    {
        Disk joined(image);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK(mount->mount(
            joined,
            fs::Ext4MountOptions{.page_memory = &memory, .batch_operations = 1, .submission = &joined}
        ));
        auto* target = populate(*mount);
        fs::SyncTicket writer{};
        {
            const fs::SyncScope scope(target, writer);
            usize offset = page;
            CHECK(!target->write_some(offset, {user(input), page}, false) && writer.waiting);
        }
        joined.fail_submit = failure ? 1 : 0;
        fs::set_storage_housekeeping(
            [](void* fs, u64 now) { return static_cast<fs::Ext4FileSystem*>(fs)->commit_due(now); },
            mount.get()
        );
        CHECK(sched::kernel_tasks_pending() && sched::kernel_timer_deadline() == 0);
        CHECK(fs::run_storage_housekeeping(1) && joined.active && joined.submits == 1);
        CHECK(sched::kernel_timer_deadline() == 1'000'001);
        CHECK(fs::stop_storage_housekeeping().ok() == !failure && !joined.active && joined.borrowed.empty());
        CHECK(sched::kernel_timer_deadline() == ~u64{0});
        CHECK(writer.poll().ok() == !failure && !writer.mount);
        CHECK(mount->freeze_clean().ok() == !failure);
    }
    enum class Policy
    {
        cached,
        direct,
        journal_fault,
        legacy
    };
    for (const auto mode : {Policy::cached, Policy::direct, Policy::journal_fault, Policy::legacy})
    {
        // Exactly the last byte of the second unaligned chunk needs a block.
        const bool cached = mode == Policy::cached, journal_fault = mode == Policy::journal_fault,
                   plain = mode == Policy::legacy;
        const usize block = plain ? page : 1024;
        Disk full(plain ? read_image(legacy) : image);
        auto mount = std::make_unique<fs::Ext4FileSystem>();
        CHECK(mount->mount(
            full,
            fs::Ext4MountOptions{
                .page_memory = cached ? &memory : nullptr,
                .cache_pages = 16,
                .batch_operations = journal_fault ? 1u : 32u
            }
        ));
        auto* root = mount->root();
        CHECK(root->create("target", fs::NodeType::regular) && root->create("fill", fs::NodeType::regular));
        auto* target = root->lookup("target");
        auto* fill = root->lookup("fill");
        std::memset(user(input), 'X', 2 * page);
        std::memset(user(output), 'Y', 2 * page);
        CHECK(target && fill && target->write(0, {user(input), 2 * page}) && target->sync());
        usize at = 0;
        for (;;)
        {
            const auto status = fill->write(at, {user(input), block});
            if (!status)
            {
                CHECK(status.code() == StatusCode::no_space || (plain && status.code() == StatusCode::no_memory));
                break;
            }
            at += block;
        }
        CHECK(fill->sync());
        const auto pid = create(kernel);
        auto& s = kernel.scheduler();
        auto& p = *s.find(pid);
        activate(kernel, pid, pid);
        const auto id = s.allocate_description({.readable = true, .writable = true, .offset = 1, .node = target});
        CHECK(id && s.install_descriptor(p.resources(), 4, id.value()));
        auto* open = s.open_description(id.value());
        bool done = true;
        CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, output, 2 * page}}, done) == 2 * page - 1 && done);
        CHECK(open->offset == page * 2 && target->metadata().size == page * 2);
        const auto last = target->read(page, page);
        CHECK(last && last.value().size == page && !std::memcmp(last.value().data.data(), user(output), page));
        CHECK(native::dispatch(kernel, pid, {OK_SYS_PWRITE64, {4, input, 2 * page, 1}}, done) == 2 * page - 1 && done);
        CHECK(target->truncate(2 * page - 1) && kernel.posix().fcntl(4, posix::f_SETFL, posix::o_APPEND));
        open->offset = 0;
        if (journal_fault)
        {
            CHECK(target->sync());
            full.fail_journal = true;
            CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, output, 2}}, done) == -5 && done);
            CHECK(
                full.failed_read && open->offset == 0
                && target->query_metadata().status().code() == StatusCode::io_error
            );
            Disk cold(full.image);
            auto reopened = std::make_unique<fs::Ext4FileSystem>();
            CHECK(reopened->mount(cold));
            auto* saved = reopened->root()->lookup("target");
            CHECK(saved && saved->metadata().size == 2 * page - 1);
            CHECK(kernel.posix().activate(0));
            release(kernel, pid);
            continue;
        }
        CHECK(native::dispatch(kernel, pid, {OK_SYS_WRITE, {4, output, 2}}, done) == 1 && done);
        CHECK(open->offset == page * 2 && target->metadata().size == page * 2 && target->sync());
        CHECK(kernel.posix().activate(0));
        release(kernel, pid);
        CHECK(plain ? mount->sync() : mount->freeze_clean());
    }
    const auto age = [](void* mount, u64 now) { return static_cast<fs::Ext4FileSystem*>(mount)->commit_due(now); };
    for (const bool failure : {false, true})
    {
        Disk disk(image);
        auto volume = std::make_unique<fs::Ext4FileSystem>();
        CHECK(
            volume->mount(disk, fs::Ext4MountOptions{.page_memory = failure ? nullptr : &memory, .submission = &disk})
        );
        populate(*volume);
        fs::set_storage_housekeeping(age, volume.get());
        CHECK(fs::run_storage_housekeeping(1));
        CHECK(sched::kernel_timer_deadline() == 1 + fs::storage_housekeeping_interval_ns);
        CHECK(fs::run_storage_housekeeping(6'000'000'001) && disk.active);
        CHECK(sched::kernel_timer_deadline() == 6'001'000'001);
        if (failure)
        {
            disk.fail_at = disk.barriers;
            const auto status = fs::stop_storage_housekeeping();
            CHECK(status.code() == StatusCode::io_error && status.message() == "failed barrier");
            CHECK(!disk.active && !volume->freeze_clean());
            continue;
        }
        CHECK(fs::run_storage_housekeeping(6'000'000'002) && !disk.borrowed.empty());
        CHECK(fs::stop_storage_housekeeping() && !disk.active && disk.borrowed.empty());
        const auto report = volume->durable_report();
        CHECK(report.commits == 1 && !report.staged_blocks && !report.dirty_pages && report.written_back_pages);
        CHECK(volume->freeze_clean() && volume->durable_report().frozen);
    }
    Disk disk(image);
    auto volume = std::make_unique<fs::Ext4FileSystem>();
    CHECK(volume->mount(disk, fs::Ext4MountOptions{.page_memory = &memory, .cache_pages = 2, .submission = &disk}));
    auto* node = populate(*volume);
    fs::set_storage_housekeeping(age, volume.get());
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
    fs::set_storage_housekeeping(age, volume.get());
    CHECK(fs::run_storage_housekeeping(15'000'000'000) && disk.active);
    for (u64 turn = 1; disk.barriers < disk.fail_at && turn < 16; ++turn)
    {
        CHECK(fs::run_storage_housekeeping(15'000'000'000 + turn));
    }
    CHECK(!fs::run_storage_housekeeping(15'000'000'016) && !disk.active);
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
    provider_retry(kernel);
    exercise(kernel);
    partial_exit(kernel);
    path_truncation(kernel, "/truncate-sliced", page);
    CHECK(native::start_boot_services(kernel) && kernel.vfs().shm_mounted());
    path_truncation(kernel, "/dev/shm/truncate-sliced", 2 * page);
    signals_and_stop(kernel);
    masked_writer(kernel);
    fork_and_count(kernel);
    sibling_exec(kernel);
#ifdef OK_HOST_PATH_METRICS
    CHECK(argc == 4);
    {
        Disk disk(read_image(argv[3]));
        disk.image.resize(131072 * 512);
        auto mount = std::make_unique<fs::FatFileSystem>();
        CHECK(mount->mount(disk));
        auto* root = mount->root();
        CHECK(root->create("ranges", fs::NodeType::regular));
        positioned_work(kernel, root->lookup("ranges"), &disk);
    }
    {
        auto& tree = kernel.vfs();
        CHECK(tree.create("/dev/shm/ranges", fs::NodeType::regular));
        positioned_work(kernel, tree.lookup("/dev/shm/ranges"), nullptr);
        CHECK(tree.unlink("/dev/shm/ranges"));
    }
#else
    CHECK(argc >= 3);
#endif
    checkpoints(kernel, argv[1], argv[2]);
    interrupt_service(kernel);
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("PASS split file calls, ownership, copies, signals, exec and exit (hosted)");
}
