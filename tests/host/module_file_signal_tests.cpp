// Signals interrupting native module file calls (docs/modules/module-files.md
// "Signals") in the actual runtime: a Linux process's blocking read parked on
// a module file and interrupted by a caught signal (EINTR, and the SA_RESTART
// restart through the captured syscall origin, end to end through step());
// the module's wake racing the signal (the data stays with the module and the
// next read gets it); a module's in-place waits inside ioctl ended by a
// pending signal (a completion and a wait queue return -ERESTARTSYS, which
// restarts or fails with EINTR; an interruptible mutex returns EINTR in both
// cases), a signal that arrives during the wait, a blocked signal and an
// uninterruptible wait that do not interrupt, a pending exit ending a native
// process's wait, and the module's state (completion count, queue, mutex
// owner) left as it was. The restart family classification (module_call) on
// all ten profiles. Hosted trap, copy and mapping backends; no guest
// execution (scope=model).
#define OK_NATIVE_MODEL_MEMORY_BYTES 32768
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_ENABLE_TEST_POINTS 1
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/fs/devfs.hpp"

namespace ok::user::native
{
struct SharedMemoryFilesFaultProbe
{
    static void fail_after(usize count)
    {
        shared_files.refuse_allocation_after_ = count;
    }
};
} // namespace ok::user::native

namespace
{
using N = syscall::Number;
constexpr uptr read_at = hw::user_begin + 0x2800;
constexpr u64 sa_restart = 0x10000000;
constexpr u64 linux_read = 0, linux_ioctl = 16, linux_readv = 19;
constexpr u32 wait_completion = 0x4d20, lock_mutex = 0x4d21, wait_queue = 0x4d22, wait_uninterruptible = 0x4d23;
usize linux_calls{};

std::byte* user(uptr address)
{
    return mock::memory.data() + (address - hw::user_begin);
}

sched::ThreadControlBlock& thread_of(Kernel& kernel, u64 pid, u64 tid)
{
    return *kernel.scheduler().find_thread(pid, tid);
}

Kernel* kernel_ptr{};
void enqueue(Kernel& kernel, u64 pid, u64 tid, u32 signal);

// The test module's device: a byte queue a blocking read waits for, and
// ioctls that wait in place on a completion, a mutex and a wait queue. A wait
// queue's condition may raise a signal on a given pass (one that arrives while
// the module waits) and hold on a given pass.
struct Device final : ModuleFileOperations
{
    std::array<u8, 32> queue{};
    usize queued{};
    Completion done{};
    KernelMutex mutex{};
    TaskWaitQueue waiters{};
    ModuleFile* file{};
    u32 waits{}, successes{}, interrupted{};
    int passes{}, signal_on_pass{}, ready_on_pass{};
    u64 signal_pid{};
    u32 signal{};
    unsigned restart_read{};
    bool wake_read{};
    sched::RecordLock relock{};
    sched::WaitTicket contender{};
    bool sleep_first{};  // The call sleeps in its service before anything else.
    bool signal_first{}; // The signal arrives after the call entered, before the wait.

    Status open(ModuleFile& opened, const ModuleCall&) override
    {
        file = &opened;
        opened.private_data = this;
        return Status::success();
    }

    void release(ModuleFile&) override
    {
        if (relock.owner)
        {
            CHECK(!kernel_ptr->scheduler().wait_pending(contender));
            CHECK(kernel_ptr->scheduler().record_lock(relock, false, false));
            relock = {};
        }
    }

    static bool condition(void* data)
    {
        auto& device = *static_cast<Device*>(data);
        ++device.passes;
        if (device.passes == device.signal_on_pass)
        {
            enqueue(*kernel_ptr, device.signal_pid, device.signal_pid, device.signal);
        }
        return device.ready_on_pass && device.passes >= device.ready_on_pass;
    }

    i64 ioctl(ModuleFile&, const ModuleCall&, u32 command, uptr) override
    {
        ++waits;
        if (std::exchange(sleep_first, false))
        {
            return ModuleCallParking::parks - 3;
        }
        if (std::exchange(signal_first, false))
        {
            enqueue(*kernel_ptr, signal_pid, signal_pid, signal);
        }
        Status status;
        switch (command)
        {
            case wait_completion:
                status = native_module_wait_for_completion(done, sched::WaitMode::interruptible);
                break;
            case lock_mutex:
                status = native_module_mutex_lock(mutex, sched::WaitMode::interruptible);
                if (status)
                {
                    CHECK(native_module_mutex_unlock(mutex));
                }
                break;
            case wait_queue:
                status = native_module_wait_event(waiters, &condition, this, sched::WaitMode::interruptible);
                break;
            case wait_uninterruptible:
                status = native_module_wait_event(waiters, &condition, this, sched::WaitMode::uninterruptible);
                break;
            default:
                return -25;
        }
        if (status)
        {
            ++successes;
            return 0;
        }
        if (status.code() != StatusCode::interrupted)
        {
            return -22;
        }
        ++interrupted;
        // Linux: mutex_lock_interruptible is -EINTR, the waits -ERESTARTSYS.
        return command == lock_mutex ? -4 : module_restart_syscall;
    }

    i64 read(ModuleFile&, const ModuleCall& call, uptr buffer, usize size, u64&) override
    {
        if (restart_read && !--restart_read)
        {
            if (wake_read)
            {
                native_module_file_wake(file);
            }
            enqueue(*kernel_ptr, signal_pid, signal_pid, 10);
            return module_restart_syscall;
        }
        if (!queued)
        {
            return -11;
        }
        const usize count = size < queued ? size : queued;
        if (!native_module_copy_to_user(call, buffer, queue.data(), count))
        {
            return -14;
        }
        std::memmove(queue.data(), queue.data() + count, queued - count);
        queued -= count;
        return static_cast<i64>(count);
    }

    void fill(std::string_view text)
    {
        std::memcpy(queue.data() + queued, text.data(), text.size());
        queued += text.size();
        native_module_file_wake(file);
    }
} device;

// One step() that enters (pid, tid), the others set aside (as the terminal
// signal model does).
bool step_into(Kernel& kernel, u64 pid, u64 tid)
{
    CHECK(kernel.posix().activate(0));
    std::array<sched::ThreadRef, sched::max_processes * sched::max_threads_per_process> aside{};
    usize count{};
    const auto& target = thread_of(kernel, pid, tid);
    bool chosen = target.state == sched::ProcessState::blocked && target.probe && target.queued_cpu != sched::no_cpu;
    while (const auto next = kernel.scheduler().dequeue_thread(0))
    {
        if (next->pid == pid && next->tid == tid)
        {
            chosen = true;
        }
        else
        {
            aside[count++] = *next;
        }
    }
    if (chosen)
    {
        CHECK(kernel.scheduler().enqueue_thread(pid, tid));
    }
    const auto stepped = native::step(kernel);
    for (usize index = 0; index < count; ++index)
    {
        static_cast<void>(kernel.scheduler().enqueue_thread(aside[index].pid, aside[index].tid));
    }
    return stepped;
}

// The Linux x86_64 syscall instruction at `site`, entered through step().
void enter(Kernel& kernel, u64 pid, u64 tid, u64 number, u64 a0, u64 a1, u64 a2, u64 a3 = 0)
{
    auto& thread = thread_of(kernel, pid, tid);
    frame(thread);
    thread.native_frame.pc = site + 2;
    thread.native_frame.registers[14] = number;
    thread.native_frame.registers[9] = a0;
    thread.native_frame.registers[10] = a1;
    thread.native_frame.registers[11] = a2;
    thread.native_frame.registers[5] = a3;
    *user(site) = std::byte{0x0f};
    *user(site + 1) = std::byte{0x05};
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    expect(step_into(kernel, pid, tid));
    ++linux_calls;
}

// One step that resumes the chosen thread.
void resume(Kernel& kernel, u64 pid, u64 tid)
{
    mock::entry_trap = {hw::TrapKind::timer};
    static_cast<void>(step_into(kernel, pid, tid));
}

i64 result_of(Kernel& kernel, u64 pid, u64 tid)
{
    return static_cast<i64>(thread_of(kernel, pid, tid).native_frame.registers[14]);
}

void caught(Kernel& kernel, u64 pid, u32 signal, bool restart)
{
    auto* entry = native::private_signal_table(kernel, pid)->find(signal);
    CHECK(entry);
    *entry = {};
    entry->handler = handler;
    entry->restorer = handler + 4;
    entry->flags = 0x04000004 | (restart ? sa_restart : 0);
}

void enqueue(Kernel& kernel, u64 pid, u64 tid, u32 signal)
{
    auto* queue = native::private_signal_queue(thread_of(kernel, pid, tid));
    CHECK(queue);
    expect(queue->enqueue({signal, -6, static_cast<u32>(pid), 0}) == native::PrivateSignalQueue::Enqueue::queued);
    native::private_signal_probe(kernel, *kernel.scheduler().find(pid));
}

// A Linux process with the module's node open (descriptor returned).
i32 open_node(Kernel& kernel, u64 pid)
{
    activate(kernel, pid, pid);
    const auto fd = kernel.posix().open("/dev/dri/card0", OK_O_RDWR);
    CHECK(fd);
    return fd.value();
}

bool bound(Kernel& kernel, u64 pid)
{
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    const auto origin = native::syscall_origins.identity(process, thread);
    const auto binding = native::syscall_origins.bound_module_call(origin, thread.native_frame);
    return binding && binding->ticket == thread.wait_registration.ticket() && binding->key
           && thread.wait_reason == sched::ThreadWaitReason::device_read;
}

void batch_signal(Kernel& kernel, bool timed)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = process.leader();
    auto& udp = kernel.native_udp();
    const auto endpoint = udp.open();
    CHECK(endpoint && udp.bind(endpoint.value(), {127, 0, 0, 1}, 7202));
    if (timed)
    {
        CHECK(udp.set_options(endpoint.value(), {.receive_timeout_us = 5000}));
    }
    const auto fd = kernel.posix().install_native_udp(endpoint.value(), false, false);
    CHECK(fd);
    const u64 message[]{0, 0, read_at + 64, 1, 0, 0, 0, 0, read_at + 80, 4};
    std::memcpy(user(read_at), message, sizeof(message));
    caught(kernel, pid, 10, true);
    enter(kernel, pid, pid, lu::batch_numbers<lu::Profile::x86_64>.receive, fd.value(), read_at, 1);
    expect(thread.syscall_pending && bound(kernel, pid));
    enqueue(kernel, pid, pid, 10);
    expect(native::private_terminal_signal_complete(kernel, process, thread));
    expect(!thread.syscall_pending && thread.native_frame.pc == (timed ? site + 2 : site));
    if (timed)
    {
        expect(result_of(kernel, pid, pid) == -4);
    }
    release(kernel, pid);
}

void inotify_signal(Kernel& kernel, bool restart)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    const auto fd = native::inotify_init(kernel, 0, false, false, false);
    CHECK(fd >= 3);
    caught(kernel, pid, 10, restart);
    enter(kernel, pid, pid, linux_read, fd, read_at, 16);
    auto& thread = thread_of(kernel, pid, pid);
    auto& process = *kernel.scheduler().find(pid);
    expect(thread.syscall_pending && bound(kernel, pid));
    expect(thread.wait_key != sched::record_wait_key(thread.wait_key));
    expect(native::private_signal_admit_blocked(kernel, process, thread));
    enqueue(kernel, pid, pid, 10);
    expect(native::private_terminal_signal_complete(kernel, process, thread));
    expect(!thread.syscall_pending && thread.native_frame.pc == (restart ? site : site + 2));
    expect(result_of(kernel, pid, pid) == (restart ? 0 : -4));
    release(kernel, pid);
}

void unix_ready_before_binding(Kernel& kernel, bool peek)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(pid);
    auto pair = scheduler.create_unix_socketpair(process.resources());
    CHECK(pair);
    const auto fd = pair.value()[0];
    caught(kernel, pid, 10, true);
    enter(kernel, pid, pid, 45, fd, read_at, 16, peek ? 2 : 0); // recvfrom
    auto& thread = thread_of(kernel, pid, pid);
    const auto origin = native::syscall_origins.identity(process, thread);
    const auto ticket = thread.wait_registration.ticket();
    const auto key = thread.wait_key;
    CHECK(thread.wait_registration.pending(ticket) && thread.wait_reason == sched::ThreadWaitReason::pipe_read);
    CHECK(origin.capture);
    if (peek)
    {
        native::syscall_origins.release_terminal(origin, thread.native_frame, false);
    }
    CHECK(scheduler.complete_wait(ticket, sched::WaitCompletion::ready));
    enqueue(kernel, pid, pid, 10);
    if (peek)
    {
        native::bind_descriptor_wait(kernel, process, thread);
        const auto binding = native::syscall_origins.bound_module_call(origin, thread.native_frame);
        expect(
            binding && binding->ticket == ticket && binding->key == key
            && binding->reason == sched::ThreadWaitReason::pipe_read
        );
        expect(native::private_terminal_signal_complete(kernel, process, thread));
    }
    else
    {
        expect(native::private_pipe_signal_complete(kernel, process, thread));
    }
    expect(!thread.syscall_pending && thread.native_frame.pc == site);
    release(kernel, pid);
}

void resume_parked_connect(Kernel& kernel, bool reinstall)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(pid);
    const auto socket = [&]
    {
        const auto fd = scheduler.create_unix_socket(process.resources());
        CHECK(fd);
        return fd.value();
    };
    const auto id = [&](i32 fd) { return process.fd_table().entry(fd)->description; };
    const sched::UnixPeerCredentials peer{pid, 0, 0};
    const std::string_view first{"\0a", 2}, second{"\0b", 2};
    const auto listener = id(socket()), other = id(socket());
    CHECK(scheduler.bind_unix_abstract(listener, first));
    CHECK(scheduler.bind_unix_abstract(other, second));
    CHECK(scheduler.listen_unix_socket(listener, 1, peer));
    CHECK(scheduler.listen_unix_socket(other, 1, peer));
    CHECK(scheduler.connect_unix_socket(id(socket()), nullptr, peer, first));
    const auto fd = socket();
    const auto alias = kernel.posix().duplicate(fd);
    CHECK(alias);
    const auto replacement = reinstall ? id(alias.value()) : id(socket());
    std::memcpy(user(read_at), "\1\0\0a", 4);
    enter(kernel, pid, pid, 42, fd, read_at, 4); // connect
    auto& thread = process.leader();
    CHECK(thread.syscall_pending && thread.wait_registration.active());
    CHECK(scheduler.install_descriptor(process.resources(), fd, replacement));
    if (!reinstall)
    {
        CHECK(scheduler.connect_unix_socket(id(alias.value()), nullptr, peer, second));
        CHECK(!thread.wait_registration.active());
    }
    CHECK(scheduler.listen_unix_socket(listener, 2, peer));
    resume(kernel, pid, pid);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == -9);
    expect(!scheduler.unix_name(replacement, true));
    // A new call can use the replacement and the room left in the queue.
    enter(kernel, pid, pid, 42, fd, read_at, 4);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == 0);
    release(kernel, pid);
}

// File locks share the descriptor wait binding and its signal decision.
#include "linux_sysv_runtime.hpp"

void parked_lock(Kernel& kernel, bool record, bool restart, bool ofd = false)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto pipe = kernel.posix().pipe();
    CHECK(pipe);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    const auto fd = pipe.value()[1];
    const auto id = process.fd_table().entry(pipe.value()[0])->description;
    const auto key = sched::lock_file_key(id, *kernel.scheduler().open_description(id));
    static sched::ProcessResources other;
    sched::RecordLock blocker{key, pid + 1, &other, 0, 99, 1};
    if (record)
    {
        expect(kernel.scheduler().record_lock(blocker, false, false).ok());
        std::memset(user(read_at), 0, 32);
        *user(read_at) = std::byte{1};
    }
    else
    {
        expect(kernel.scheduler().flock(key, id, 2, false).ok());
    }
    caught(kernel, pid, 10, restart);
    enter(kernel, pid, pid, record ? 72 : 73, fd, ofd ? 38 : record ? 7 : 1, record ? read_at : 0);
    expect(thread.syscall_pending && thread.state == sched::ProcessState::blocked && bound(kernel, pid));
    const auto target = process.fd_table().entry(fd)->description;
    const auto original_ticket = thread.wait_registration.ticket();
    expect(kernel.scheduler().open_description(target)->references == 2);
    enqueue(kernel, pid, pid, 10);
    expect(native::private_terminal_signal_ready(kernel, process, thread));
    if (!restart)
    {
        // The unlock wins after signal selection, before signal completion.
        const auto ticket = thread.wait_registration.ticket();
        if (record)
        {
            blocker.type = 2;
            CHECK(kernel.scheduler().record_lock(blocker, false, false));
        }
        else
        {
            CHECK(kernel.scheduler().flock(key, id, 8, false));
        }
        expect(thread.wait_registration.completion() == sched::WaitCompletion::ready);
        expect(kernel.scheduler().signal_wait(ticket) == sched::SchedulerState::WaitClaim::completed);
    }
    if (restart)
    {
        resume(kernel, pid, pid);
        expect(!thread.syscall_pending && thread.native_frame.pc == handler);
    }
    else
    {
        expect(native::private_terminal_signal_complete(kernel, process, thread));
        expect(!thread.syscall_pending && thread.native_frame.pc == site + 2 && result_of(kernel, pid, pid) == -4);
        expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    }
    expect(kernel.scheduler().open_description(target)->references == 1);
    if (record)
    {
        blocker.type = 2;
        expect(kernel.scheduler().record_lock(blocker, false, false).ok());
    }
    if (restart && ofd)
    {
        // Model handler return and a fresh syscall instruction.
        enter(kernel, pid, pid, 72, fd, 38, read_at);
        CHECK(!thread.syscall_pending && result_of(kernel, pid, pid) == 0);
        CHECK(!kernel.scheduler().complete_wait(original_ticket, sched::WaitCompletion::ready));
        blocker.type = 1;
        CHECK(kernel.scheduler().record_lock(blocker, true, false) && blocker.pid == sched::RecordLock::ofd_pid);
    }
    release(kernel, pid);
}

// A sibling can replace the descriptor or change the shared offset while the caller sleeps.
void resume_parked_lock(Kernel& kernel, bool record, bool replace, bool ofd = false)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& s = kernel.scheduler();
    auto& process = *s.find(pid);
    auto& thread = process.leader();
    auto pair = kernel.posix().pipe();
    auto other = kernel.posix().pipe();
    CHECK(pair && other);
    const auto fd = pair.value()[1];
    const auto id = process.fd_table().entry(fd)->description;
    const auto reader = process.fd_table().entry(pair.value()[0])->description;
    const auto replacement = process.fd_table().entry(other.value()[1])->description;
    const auto key = sched::lock_file_key(id, *s.open_description(id));
    static sched::ProcessResources holder;
    sched::RecordLock conflict{key, pid + 1, &holder, 0, 99, 1};
    auto alias = kernel.posix().duplicate(fd);
    CHECK(alias);
    if (record)
    {
        CHECK(s.record_lock(conflict, false, false));
        s.open_description(id)->offset = 23;
        std::memset(user(read_at), 0, 32);
        *user(read_at) = std::byte{1};
        *user(read_at + 2) = std::byte{1}; // SEEK_CUR
        *user(read_at + 8) = std::byte{2};
        *user(read_at + 16) = std::byte{5};
    }
    else
    {
        CHECK(s.flock(key, reader, 2, false));
    }
    enter(kernel, pid, pid, record ? 72 : 73, fd, ofd ? 38 : record ? 7 : 2, record ? read_at : 0);
    expect(thread.syscall_pending && bound(kernel, pid));
    if (replace)
    {
        CHECK(s.install_descriptor(process.resources(), fd, replacement));
    }
    if (record)
    {
        s.open_description(id)->offset = 250;
        std::memset(user(read_at), 0xff, 32);
        if (!replace)
        {
            // A wake that loses the race for the lock has to rearm.
            s.wake_waiters(sched::ThreadWaitReason::device_read, sched::record_wait_key(key));
            resume(kernel, pid, pid);
            expect(thread.syscall_pending && bound(kernel, pid));
        }
        conflict.type = 2;
        CHECK(s.record_lock(conflict, false, false));
    }
    else
    {
        CHECK(s.flock(key, reader, 8, false));
    }
    resume(kernel, pid, pid);
    const bool stale = record && replace && !ofd;
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == (stale ? -9 : 0));
    expect(s.open_description(id)->references == (replace ? 1u : 2u));
    if (record)
    {
        conflict.type = 1;
        CHECK(s.record_lock(conflict, true, false));
        expect(
            stale ? !conflict.owner
                  : (ofd ? conflict.owner == s.open_description(id) && conflict.pid == ~u64{}
                         : conflict.owner == &process.resources())
                        && conflict.first == 25 && conflict.last == 29
        );
    }
    else
    {
        expect(s.flock(key, reader, 2, false).code() == StatusCode::would_block);
        CHECK(s.flock(key, id, 8, false));
        expect(s.flock_count() == 0);
    }
    release(kernel, pid);
}

// Release of the first descriptor runs after the entire batch was detached.
// A sibling using the remaining alias may already have taken a new lock.
void close_and_relock(Kernel& kernel)
{
    const auto pid = create(kernel);
    const auto first = open_node(kernel, pid);
    auto& service = kernel.posix();
    auto& s = kernel.scheduler();
    auto& files = s.find(pid)->resources();
    auto pipe = service.pipe();
    CHECK(pipe);
    const auto reader = pipe.value()[0], writer = pipe.value()[1];
    const auto id = files.files.entry(writer)->description;
    const auto key = sched::lock_file_key(id, *s.open_description(id));
    sched::RecordLock held{key, pid, &files, 0, 9, 1};
    CHECK(s.record_lock(held, false, false, &files, writer, id));
    const auto other = create(kernel);
    activate(kernel, other, other);
    sched::RecordLock waiting{key, other, &s.find(other)->resources(), 0, 9, 1};
    CHECK(s.record_lock(waiting, false, true).code() == StatusCode::would_block);
    device.contender = s.current_thread()->wait_registration.ticket();
    activate(kernel, pid, pid);
    device.relock = {key, pid, &files, 20, 29, 1};
    CHECK(service.close_range(first, reader) && !device.relock.owner);
    sched::RecordLock query{key, pid + 1, &device, 0, 29, 1};
    CHECK(s.record_lock(query, true, false) && query.owner == &files && query.first == 20);
    release(kernel, other);
    release(kernel, pid);
}

void inherited_lock(Kernel& kernel)
{
    const auto parent = create(kernel);
    activate(kernel, parent, parent);
    auto& service = kernel.posix();
    auto& s = kernel.scheduler();
    auto file = service.open("/inherited-lock", posix::o_RDWR | posix::o_CREAT, 0600);
    CHECK(file);
    const auto fd = file.value();
    auto alias = service.duplicate(fd, 0, posix::o_CLOEXEC);
    auto pair = service.unix_socketpair();
    CHECK(alias && pair);
    const auto id = s.find(parent)->fd_table().entry(fd)->description;
    const auto key = sched::lock_file_key(id, *s.open_description(id));
    std::memset(user(read_at), 0, 32);
    *user(read_at) = std::byte{1};
    enter(kernel, parent, parent, 72, fd, 37, read_at);
    CHECK(result_of(kernel, parent, parent) == 0);
    const auto child = fork(kernel, parent);
    auto& inherited = s.find(child)->resources();
    CHECK(service.close(fd) && service.close(alias.value()));
    CHECK(s.close_on_exec_descriptors(inherited));
    CHECK(!inherited.files.contains(alias.value()) && inherited.files.entry(fd)->description == id);
    activate(kernel, child, child);
    std::array<std::byte, 1> byte{};
    CHECK(service.send_unix_rights(pair.value()[0], byte, std::array{fd}));
    CHECK(service.close(fd));
    CHECK(s.open_description(id)->references == 1 && s.open_description(id)->unix_queue_references == 1);
    auto blocked = [&]
    {
        sched::RecordLock query{key, parent, &s.find(parent)->resources(), 0, 10, 1};
        CHECK(s.record_lock(query, true, false));
        return query.owner && query.pid == sched::RecordLock::ofd_pid;
    };
    CHECK(blocked());
    activate(kernel, parent, parent);
    auto received = service.prepare_unix_receive(pair.value()[1], byte, 1);
    CHECK(received);
    const auto received_fd = received.value().descriptors()[0];
    CHECK(received.value().commit() && s.find(parent)->fd_table().entry(received_fd)->description == id);
    enter(kernel, parent, parent, 72, received_fd, 36, read_at);
    CHECK(result_of(kernel, parent, parent) == 0 && *user(read_at) == std::byte{2} && blocked());
    activate(kernel, parent, parent);
    CHECK(service.close(received_fd) && !blocked() && !s.open_description(id));
    release(kernel, child);
    release(kernel, parent);
}

enum class LockExit
{
    kill_blocked,
    kill_ready,
    exhausted
};

void finish_lock_waiter(Kernel& kernel, bool ofd, LockExit end)
{
    const auto sender = create(kernel), pid = create(kernel);
    activate(kernel, pid, pid);
    auto& s = kernel.scheduler();
    auto& files = s.find(pid)->resources();
    auto pair = kernel.posix().pipe();
    CHECK(pair);
    const auto fd = pair.value()[1];
    const auto id = files.files.entry(fd)->description;
    const auto reader = files.files.entry(pair.value()[0])->description;
    const auto key = sched::lock_file_key(id, *s.open_description(id));
    sched::RecordLock held{key, sender, &s.find(sender)->resources(), 0, 99, 1};
    CHECK(ofd ? s.record_lock(held, false, false) : s.flock(key, reader, 2, false));
    std::memset(user(read_at), 0, 32);
    *user(read_at) = std::byte{1};
    enter(kernel, pid, pid, ofd ? 72 : 73, fd, ofd ? 38 : 2, read_at);
    CHECK(bound(kernel, pid));
    const auto ticket = s.find(pid)->leader().wait_registration.ticket();
    CHECK(s.close_descriptor(files, fd) && s.open_description(id)->references == 1);
    held.type = 2;
    if (end != LockExit::kill_blocked)
    {
        CHECK(ofd ? s.record_lock(held, false, false) : s.flock(key, reader, 8, false));
        CHECK(!s.wait_pending(ticket));
    }
    if (end == LockExit::exhausted)
    {
        // A different task can fill the table between wake and grant.
        const usize limit = ofd ? sched::RecordLocks::limit : sched::max_flock_entries;
        for (usize i = 0; i < limit; ++i)
        {
            const auto other = s.allocate_description({.writable = true});
            CHECK(other && s.install_descriptor(files, 10 + i, other.value()));
            const auto other_key = sched::lock_file_key(other.value(), *s.open_description(other.value()));
            sched::RecordLock fill{other_key, pid, &files, 0, 1, 1};
            CHECK(ofd ? s.record_lock(fill, false, false) : s.flock(other_key, other.value(), 2, false));
        }
        resume(kernel, pid, pid);
        CHECK(!s.find(pid)->leader().syscall_pending && result_of(kernel, pid, pid) == -37);
    }
    else
    {
        CHECK(native::private_process_kill(kernel, *s.find(sender), pid, 9) == 0);
        CHECK(s.exit_pending(pid) && native::deliver_pending_exit(kernel, pid));
        CHECK(s.find(pid)->wait_status() == 9);
    }
    CHECK(!s.open_description(id));
    release(kernel, pid);
    CHECK(!s.flock_count() && !s.complete_wait(ticket, sched::WaitCompletion::ready));
    if (ofd)
    {
        CHECK(s.record_lock(held, false, false));
        held.type = 1;
        CHECK(s.record_lock(held, true, false) && !held.owner);
    }
    release(kernel, sender);
}

void retire_parked_lock(Kernel& kernel, bool exec)
{
    const auto pid = create(kernel);
    activate(kernel, pid, pid);
    auto& s = kernel.scheduler();
    auto& process = *s.find(pid);
    auto pair = kernel.posix().pipe();
    CHECK(pair);
    const auto fd = pair.value()[1];
    const auto id = process.fd_table().entry(fd)->description;
    const auto reader = process.fd_table().entry(pair.value()[0])->description;
    const auto key = sched::lock_file_key(id, *s.open_description(id));
    CHECK(s.flock(key, reader, 2, false));
    enter(kernel, pid, pid, 73, fd, 2, 0);
    CHECK(bound(kernel, pid));
    CHECK(s.close_descriptor(process.resources(), fd));
    CHECK(s.open_description(id) && s.open_description(id)->references == 1);
    if (exec)
    {
        native::ExecRetirement retirement(process, pid);
        retirement.consume(kernel, process);
        CHECK(!s.open_description(id));
    }
    release(kernel, pid);
    CHECK(!s.open_description(id));
}

// A post-link interruption needs a fresh ticket even if the first was woken.
void restart_after_link(Kernel& kernel, bool wake)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 10, true);
    device.signal_pid = pid;
    device.restart_read = 2;
    device.wake_read = wake;
    enter(kernel, pid, pid, linux_read, fd, read_at, 16);
    auto& thread = thread_of(kernel, pid, pid);
    expect(thread.syscall_pending && bound(kernel, pid) && !device.restart_read);
    expect(native::private_terminal_signal_complete(kernel, *kernel.scheduler().find(pid), thread));
    expect(!thread.syscall_pending && thread.native_frame.pc == site && result_of(kernel, pid, pid) == linux_read);
    release(kernel, pid);
}

// A blocking read parks; a caught signal interrupts it. Without SA_RESTART
// EINTR (completed through the family); with it, end to end through step():
// the restart publication, then the handler frame, then the restarted read
// gets the data. The module's queue is untouched by the interruption.
void parked_read(Kernel& kernel, bool restart, bool vectored)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 10, restart);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    const auto read = [&]
    {
        if (vectored)
        {
            // The last vector sees EAGAIN after the five bytes have moved.
            constexpr uptr at = read_at + 64;
            const native::PipeVector vectors[]{{0, 0}, {read_at, 5}, {read_at + 5, 1}};
            std::memcpy(user(at), vectors, sizeof(vectors));
            enter(kernel, pid, pid, linux_readv, static_cast<u64>(fd), at, 3);
        }
        else
        {
            enter(kernel, pid, pid, linux_read, static_cast<u64>(fd), read_at, 16);
        }
    };
    read();
    expect(thread.syscall_pending && thread.state == sched::ProcessState::blocked && bound(kernel, pid));
    expect(native::private_signal_admit_blocked(kernel, process, thread));
    expect(!native::private_terminal_signal_ready(kernel, process, thread));
    enqueue(kernel, pid, pid, 10);
    expect(native::private_terminal_signal_ready(kernel, process, thread));
    if (!restart)
    {
        expect(native::private_terminal_signal_complete(kernel, process, thread));
        expect(!thread.syscall_pending && thread.state != sched::ProcessState::blocked);
        expect(thread.native_frame.pc == site + 2 && result_of(kernel, pid, pid) == -4);
        expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    }
    else
    {
        // The probe queued the thread: its pick restarts the call and enters the handler.
        resume(kernel, pid, pid);
        expect(!thread.syscall_pending && thread.native_frame.pc == handler);
        // The handler returned (sigreturn): the restarted read waits again, then the data.
        read();
        expect(thread.syscall_pending && bound(kernel, pid));
        device.fill("again");
        resume(kernel, pid, pid);
        expect(
            !thread.syscall_pending && result_of(kernel, pid, pid) == 5 && std::memcmp(user(read_at), "again", 5) == 0
        );
    }
    expect(device.queued == 0);
    release(kernel, pid);
}

// The module's wake and the signal land together: the signal wins (no module
// code runs under the signal gate), the bytes stay queued and the next read
// returns them at once. Nothing is lost.
void wake_and_signal(Kernel& kernel)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 12, false);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    enter(kernel, pid, pid, linux_read, static_cast<u64>(fd), read_at, 16);
    expect(bound(kernel, pid));
    device.fill("raced");
    expect(!thread.wait_registration.active() && thread.wait_registration.completion() == sched::WaitCompletion::ready);
    enqueue(kernel, pid, pid, 12);
    expect(native::private_terminal_signal_ready(kernel, process, thread));
    expect(native::private_terminal_signal_complete(kernel, process, thread));
    expect(result_of(kernel, pid, pid) == -4 && device.queued == 5);
    expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    enter(kernel, pid, pid, linux_read, static_cast<u64>(fd), read_at, 16);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == 5 && std::memcmp(user(read_at), "raced", 5) == 0);
    release(kernel, pid);
}

// An ioctl that waits in place on a completion with a signal pending: the
// module returns -ERESTARTSYS, the call parks bound to its origin, and the
// resume restarts it under SA_RESTART (the restarted ioctl then takes the
// completion) or fails it with EINTR. The completion count is untouched.
// With `slept` the call has slept in its service before, on another key.
void completion_wait(Kernel& kernel, bool restart, bool slept = false)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 10, restart);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    const u32 waits = device.waits, interrupted = device.interrupted, successes = device.successes;
    if (slept)
    {
        fs::module_call_parking.due = [](u32) { return false; };
        device.sleep_first = true;
        enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_completion, 0);
        expect(thread.syscall_pending && thread.wait_key == (ModuleCallParking::key | 3) && bound(kernel, pid));
        CHECK(kernel.scheduler().complete_wait(thread.wait_registration.ticket(), sched::WaitCompletion::ready));
    }
    device.signal_first = true;
    device.signal_pid = pid;
    device.signal = 10;
    if (slept)
    {
        // The signal finds the call at its next look, not in its sleep.
        resume(kernel, pid, pid);
        --device.waits;
    }
    else
    {
        enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_completion, 0);
    }
    expect(device.waits == waits + 1 && device.interrupted == interrupted + 1 && device.done.done == 0);
    expect(thread.syscall_pending && thread.state == sched::ProcessState::blocked && bound(kernel, pid));
    if (restart)
    {
        const auto ticket = thread.wait_registration.ticket();
        const auto key = thread.wait_key;
        CHECK(kernel.scheduler().complete_wait(ticket, sched::WaitCompletion::ready));
        expect(native::arm_module_retry(kernel.scheduler(), process, thread, ticket, key, mock::now));
        auto stale = ticket;
        ++stale.generation;
        expect(!native::arm_module_retry(kernel.scheduler(), process, thread, stale, key, mock::now));
    }
    expect(native::private_terminal_signal_ready(kernel, process, thread));
    expect(native::private_terminal_signal_complete(kernel, process, thread));
    expect(!thread.syscall_pending);
    expect(thread.native_frame.pc == (restart ? site : site + 2));
    expect(thread.native_frame.registers[14] == (restart ? linux_ioctl : static_cast<u64>(-4)));
    expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    if (restart)
    {
        // Completed meanwhile: the restarted ioctl consumes it without waiting.
        native_module_complete(device.done);
        enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_completion, 0);
        expect(!thread.syscall_pending && result_of(kernel, pid, pid) == 0 && device.done.done == 0);
        expect(device.successes == successes + 1);
    }
    release(kernel, pid);
}

// An interruptible mutex a holder keeps: -EINTR with or without SA_RESTART
// (Linux mutex_lock_interruptible), and the holder still owns it.
void mutex_wait(Kernel& kernel, bool restart)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 10, restart);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    static int holder{};
    device.mutex.owner = &holder;
    const auto interrupted = device.interrupted;
    device.signal_first = true;
    device.signal_pid = pid;
    device.signal = 10;
    enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), lock_mutex, 0);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == -4 && device.interrupted == interrupted + 1);
    expect(device.mutex.owner == &holder);
    resume(kernel, pid, pid);
    expect(thread.native_frame.pc == handler);
    device.mutex.owner = nullptr;
    static_cast<void>(process);
    release(kernel, pid);
}

// A signal that arrives while the module waits on its queue (raised by the
// condition's second pass) ends the wait; a blocked signal does not, nor does
// any signal end an uninterruptible wait: both hold until their condition.
void queue_waits(Kernel& kernel)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    caught(kernel, pid, 10, false);
    caught(kernel, pid, 12, false);
    auto& process = *kernel.scheduler().find(pid);
    auto& thread = thread_of(kernel, pid, pid);
    device.passes = 0;
    device.signal_on_pass = 2;
    device.ready_on_pass = 0;
    device.signal_pid = pid;
    device.signal = 10;
    enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_queue, 0);
    expect(device.passes == 2 && bound(kernel, pid));
    expect(native::private_terminal_signal_ready(kernel, process, thread));
    expect(native::private_terminal_signal_complete(kernel, process, thread));
    expect(result_of(kernel, pid, pid) == -4);
    expect(native::private_signal_deliver(kernel, process, thread) && thread.native_frame.pc == handler);
    // Signal 12 blocked: the wait holds until the condition (third pass).
    thread.native_signal_mask.set(12);
    device.signal_first = true;
    device.signal = 12;
    device.passes = 0;
    device.signal_on_pass = 0;
    device.ready_on_pass = 3;
    enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_queue, 0);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == 0 && device.passes == 3);
    // An uninterruptible wait with an unblocked signal pending holds too.
    device.passes = 0;
    device.ready_on_pass = 4;
    device.signal_first = true;
    device.signal = 10;
    enter(kernel, pid, pid, linux_ioctl, static_cast<u64>(fd), wait_uninterruptible, 0);
    expect(!thread.syscall_pending && result_of(kernel, pid, pid) == 0 && device.passes == 4);
    device.ready_on_pass = 0;
    release(kernel, pid);
}

// The native personality has no caught handler: a pending exit (a fatal
// signal) ends the in-place wait and the call gets EINTR, which the exiting
// thread never sees. Outside a module call the platform reports nothing.
void native_exit(Kernel& kernel)
{
    const auto pid = create(kernel);
    const auto fd = open_node(kernel, pid);
    auto& process = *kernel.scheduler().find(pid);
    process.resources().personality = sched::UserPersonality::native;
    expect(!sched::module_call_interrupted());
    static_cast<void>(kernel.scheduler().request_group_exit(pid, {0, 15}));
    activate(kernel, pid, pid);
    bool complete = true;
    const auto interrupted = device.interrupted;
    const auto result =
        native::dispatch(kernel, pid, {OK_SYS_IOCTL, {static_cast<uptr>(fd), wait_completion, 0, 0, 0, 0}}, complete);
    expect(complete && result == -4 && device.interrupted == interrupted + 1 && device.done.done == 0);
    expect(!sched::module_call_interrupted());
    release(kernel, pid);
}

// The restart family of the origin table: every ioctl request but the
// terminal requests job control restarts, pread64 and pwrite64 are
// module_call; read and readv stay pipe_read.
template <lu::Profile P>
usize family_rows(usize number_slot, std::array<int, 3> slots)
{
    using A = native::RestartAdapter<P>;
    using C = lu::Codec<P>;
    const auto frame_of = [&](lu::Operation operation, u64 a1)
    {
        hw::UserFrame frame{};
        frame.registers[number_slot] = *C::syscall_number(operation);
        frame.registers[slots[0]] = 3;
        frame.registers[slots[1]] = static_cast<uptr>(a1);
        frame.registers[slots[2]] = 0;
        return frame;
    };
    auto lock = frame_of(lu::Operation::ioctl, 1);
    lock.registers[number_slot] = lu::DesktopCodec<P>::flock;
    expect(A::family(lock) == A::Family::module_call);
    const auto command = native::RecordLockCodec<P>::narrow ? native::RecordLockCodec<P>::get64 + 2 : 7;
    const auto fcntl = C::syscall_number(lu::Operation::fcntl64) ? lu::Operation::fcntl64 : lu::Operation::fcntl;
    expect(A::family(frame_of(fcntl, command)) == A::Family::module_call);
    expect(A::family(frame_of(fcntl, 38)) == A::Family::module_call);
    expect(A::family(frame_of(lu::Operation::ioctl, 0xc0106443)) == A::Family::module_call);
    expect(
        A::family(frame_of(
            lu::Operation::ioctl,
            *abi::linux_user::TtyIoctlCodec<P>::number(abi::linux_user::TerminalIoctl::set_now)
        ))
        == A::Family::terminal_control
    );
    if (C::syscall_number(lu::Operation::pread64))
    {
        expect(A::family(frame_of(lu::Operation::pread64, 0)) == A::Family::module_call);
        expect(A::family(frame_of(lu::Operation::pwrite64, 0)) == A::Family::module_call);
    }
    expect(A::family(frame_of(lu::Operation::read, 0)) == A::Family::pipe_read);
    return 1;
}
} // namespace

int main()
{
    static Kernel kernel;
    kernel_ptr = &kernel;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    mock::spaces_enabled = true;
    static fs::DeviceFileSystem devfs;
    CHECK(kernel.vfs().mount("/dev", devfs.root()));
    auto region = fs::kernel_module_files.register_region(0, 226, 0, 1, "drm", device, nullptr);
    CHECK(region);
    CHECK(fs::kernel_module_files.add_node(0, region.value(), 0, "dri/card0", 0666));
    const usize profiles =
        family_rows<lu::Profile::i386>(7, {4, 6, 5}) + family_rows<lu::Profile::x86_64>(14, {9, 10, 11})
        + family_rows<lu::Profile::aarch64>(8, {0, 1, 2}) + family_rows<lu::Profile::arm32>(7, {0, 1, 2})
        + family_rows<lu::Profile::rv64>(17, {10, 11, 12}) + family_rows<lu::Profile::rv32>(17, {10, 11, 12})
        + family_rows<lu::Profile::loongarch64>(11, {4, 5, 6}) + family_rows<lu::Profile::mips>(2, {4, 5, 6})
        + family_rows<lu::Profile::mips64>(2, {4, 5, 6}) + family_rows<lu::Profile::ppc>(0, {3, 4, 5});
    sysv_runtime(kernel);
    close_and_relock(kernel);
    inherited_lock(kernel);
    for (bool record : {false, true})
    {
        for (auto end : {LockExit::kill_blocked, LockExit::kill_ready, LockExit::exhausted})
        {
            finish_lock_waiter(kernel, record, end);
        }
        parked_lock(kernel, record, false);
        parked_lock(kernel, record, true);
        resume_parked_lock(kernel, record, true);
        resume_parked_lock(kernel, record, false);
    }
    for (bool restart : {false, true})
    {
        parked_lock(kernel, true, restart, true);
        resume_parked_lock(kernel, true, restart, true);
    }
    retire_parked_lock(kernel, true);
    retire_parked_lock(kernel, false);
    batch_signal(kernel, false);
    batch_signal(kernel, true);
    inotify_signal(kernel, false);
    inotify_signal(kernel, true);
    unix_ready_before_binding(kernel, true);
    unix_ready_before_binding(kernel, false);
    resume_parked_connect(kernel, false);
    resume_parked_connect(kernel, true);
    restart_after_link(kernel, false);
    restart_after_link(kernel, true);
    for (bool vectored : {false, true})
    {
        parked_read(kernel, false, vectored);
        parked_read(kernel, true, vectored);
    }
    wake_and_signal(kernel);
    completion_wait(kernel, false);
    completion_wait(kernel, true);
    completion_wait(kernel, false, true);
    completion_wait(kernel, true, true);
    mutex_wait(kernel, false);
    mutex_wait(kernel, true);
    queue_waits(kernel);
    native_exit(kernel);
    expect(native::runtime_status().ok());
    expect(fs::kernel_module_files.statistics().files == 0);
    std::printf(
        "MODULE_FILE_SIGNALS_RUNTIME_PASS linux_calls=%zu profiles=%zu parked_read=1 restart=1 race=1 "
        "completion=1 mutex=1 queue=1 native_exit=1 interrupted=%u hosted=1 guest=0\n",
        linux_calls,
        profiles,
        device.interrupted
    );
}
