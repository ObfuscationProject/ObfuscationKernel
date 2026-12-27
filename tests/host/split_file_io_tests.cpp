// Hosted entry, scheduler and user-copy model. No guest execution.
#define OK_NATIVE_MODEL_MEMORY_BYTES 65536
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_FILE_IRQ_MODEL 1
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
    bool active{}, delayed{}, refuse_writes{}, fail_journal{}, fail_inode{}, failed_read{}, fail_after_write{};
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

std::vector<std::byte> read_image(const char* path)
{
    std::vector<std::byte> image(8 * 1024 * 1024);
    auto* input_file = std::fopen(path, "rb");
    CHECK(input_file && std::fread(image.data(), 1, image.size(), input_file) == image.size());
    std::fclose(input_file);
    return image;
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
            CHECK(full.failed_read && open->offset == 0 && target->metadata().size == 2 * page - 1);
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
        CHECK(fs::run_storage_housekeeping(1) && fs::run_storage_housekeeping(6'000'000'001) && disk.active);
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
    CHECK(argc == 3);
    checkpoints(kernel, argv[1], argv[2]);
    interrupt_service(kernel);
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("PASS split file calls, ownership, copies, signals, exec and exit (hosted)");
}
