// Actual private x86 runtime and scheduler; synthetic trap/copy backends only.
#define OK_ENABLE_TEST_POINTS 1
#define OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#include "native_clock_model.hpp"

#include <barrier>
#include <source_location>
#include <string>

#ifdef OK_HOSTED_LOCK_MODEL
namespace
{
std::string console_bytes;
bool recording{};
std::atomic<bool> between_copies{}, peer_finished{}, writer_waits{};
uptr boundary{};
} // namespace

extern "C" void ok_platform_console_write_char(char value)
{
    if (recording)
    {
        console_bytes += value;
    }
}
#endif

namespace
{
usize checks{};

void expect(bool value, std::source_location at = std::source_location::current())
{
    ++checks;
    if (!value)
    {
        std::fprintf(stderr, "PIPE_SIGNAL_MODEL_FAIL line=%u checks=%zu\n", at.line(), checks);
        std::abort();
    }
}

constexpr uptr output = hw::user_begin + 128, site = hw::user_begin + 1024, handler = hw::user_begin + 2048;

struct Group
{
    sched::ProcessId pid{};
    sched::ThreadId reader{};
};

Group create(Kernel& kernel, bool single = false)
{
    auto made = kernel.scheduler().create_user_process(
        "pipe-signal-model",
        kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 8192})
    );
    CHECK(made);
    auto* p = kernel.scheduler().find(made.value());
    p->resources().personality = sched::UserPersonality::linux;
    p->resources().native_space = {0x100000 + made.value() * 4096, static_cast<u32>(made.value() % 16), 1};
    CHECK(native::allocate(p->resources().native_pages, hw::user_begin, hw::page_read | hw::page_execute));
    sched::ThreadId reader = p->pid();
    if (!single)
    {
        auto peer = kernel.scheduler().create_thread(p->pid(), p->leader().context);
        CHECK(peer);
        reader = peer.value();
    }
    for (auto& thread : p->thread_records())
    {
        CHECK(native::prepare_native_thread(thread));
        thread.native_active = true;
    }
    p->leader().native_active = single;
    CHECK(kernel.scheduler().set_runnable(p->pid()));
    CHECK(kernel.scheduler().activate_thread(p->pid(), p->pid()));
    CHECK(kernel.posix().activate(p->pid()));
    native::runtime_kernel = &kernel;
    native::started = true;
    return {p->pid(), reader};
}

void leader(Kernel& kernel, Group group)
{
    CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
    CHECK(kernel.posix().activate(group.pid));
}

void retire(Kernel& kernel, Group group)
{
    native::release_process(kernel, group.pid);
    CHECK(kernel.scheduler().exit_process(group.pid, 0));
    CHECK(kernel.scheduler().reap_orphans());
    expect(native::pipe_read_objects.accounting().live_objects == 0);
    expect(native::runtime_status().ok());
}

void frame(Kernel& kernel, Group group, i32 fd)
{
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    auto& f = thread->native_frame;
    f = {};
    f.flags = 0x202;
    f.sp = hw::user_begin + 8192;
    f.pc = site + 2;
    const auto fp = native::X86SignalFrame::reset_fp();
    for (usize i = 0; i < fp.size(); ++i)
    {
        f.fp_state[i] = static_cast<u8>(fp[i]);
    }
    f.registers[9] = fd;
    f.registers[10] = output;
    f.registers[11] = 3;
    mock::memory[site - hw::user_begin] = std::byte{0x0f};
    mock::memory[site - hw::user_begin + 1] = std::byte{0x05};
    mock::entry_trap = {hw::TrapKind::syscall, 256};
}

void arm(Kernel& kernel, Group group, i32 fd)
{
    frame(kernel, group, fd);
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    expect(native::step(kernel));
    expect(thread->syscall_pending && thread->wait_reason == sched::ThreadWaitReason::pipe_read);
    expect(
        native::syscall_origins.live(native::syscall_origins.identity(*kernel.scheduler().find(group.pid), *thread))
    );
}

void caught(Kernel& kernel, Group group, bool restart, u32 signal = 10)
{
    auto* actions = native::private_signal_table(kernel, group.pid);
    CHECK(actions);
    auto& action = *actions->find(signal);
    action.handler = handler;
    action.restorer = handler + 4;
    action.flags = 0x04000004 | (restart ? 0x10000000 : 0);
}

void enqueue(Kernel& kernel, Group group, u32 signal = 10)
{
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    auto* queue = native::private_signal_queue(*thread);
    CHECK(queue);
    expect(queue->enqueue({signal, -6, static_cast<u32>(group.pid), 0}) == native::PrivateSignalQueue::Enqueue::queued);
    // Generation probes the waits a queued signal may interrupt (spec 4.7).
    native::private_signal_probe(kernel, *kernel.scheduler().find(group.pid));
}

void publication(Kernel& kernel, bool restart, bool already_ready, bool fd_reused)
{
    auto group = create(kernel);
    auto pipes = kernel.posix().pipe(0);
    CHECK(pipes);
    auto other = kernel.posix().pipe(0);
    CHECK(other);
    arm(kernel, group, pipes.value()[0]);
    caught(kernel, group, !restart);
    enqueue(kernel, group);
    caught(kernel, group, restart); // Recipient must observe the current action.
    auto* p = kernel.scheduler().find(group.pid);
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    const auto object = native::pipe_read_object(group.pid, group.reader);
    const auto wait = *native::pipe_read_objects.resolve(object).value();
    const auto origin = native::syscall_origins.identity(*p, *thread);
    const auto frame = thread->native_frame;
    if (fd_reused)
    {
        leader(kernel, group);
        CHECK(kernel.posix().duplicate_to(other.value()[0], pipes.value()[0]));
    }
    else if (already_ready)
    {
        CHECK(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
    }
    expect(native::private_pipe_signal_ready(kernel, *p, *thread));
    expect(native::private_pipe_signal_complete(kernel, *p, *thread));
    expect(!thread->syscall_pending && !native::pipe_read_object(group.pid, group.reader).pool);
    expect(!native::syscall_origins.live(origin) && !native::pipe_read_objects.resolve(object));
    expect(thread->native_frame.pc == (restart ? site : site + 2));
    expect(thread->native_frame.registers[14] == (restart ? 0 : static_cast<u64>(-4)));
    expect(thread->native_frame.registers[9] == frame.registers[9]);
    expect(thread->native_frame.registers[10] == frame.registers[10]);
    expect(thread->native_frame.registers[11] == frame.registers[11]);
    const auto* description = kernel.scheduler().open_description(wait.description);
    expect(fd_reused ? description == nullptr : description && description->references == 1);
    expect(!native::private_pipe_signal_complete(kernel, *p, *thread));
    expect(native::private_signal_deliver(kernel, *p, *thread));
    expect(thread->native_frame.pc == handler && thread->native_frame.registers[9] == 10);
    expect(!native::private_signal_queue(*thread)->pending_mask().contains(10));
    retire(kernel, group);
}

void eligibility(Kernel& kernel, unsigned mode)
{
    auto group = create(kernel);
    auto pipes = kernel.posix().pipe(0);
    CHECK(pipes);
    arm(kernel, group, pipes.value()[0]);
    caught(kernel, group, true);
    enqueue(kernel, group);
    auto* p = kernel.scheduler().find(group.pid);
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    const auto before = thread->native_frame;
    const auto object = native::pipe_read_object(group.pid, group.reader);
    const auto wait = *native::pipe_read_objects.resolve(object).value();
    if (mode == 0)
    {
        thread->native_signal_mask.set(10);
    }
    if (mode == 1)
    {
        native::private_signal_table(kernel, group.pid)->find(10)->handler = 1;
    }
    if (mode == 2)
    {
        native::syscall_origins.revoke(*thread);
    }
    if (mode == 3)
    {
        ++thread->native_frame.registers[7];
    }
    if (mode == 4)
    {
        leader(kernel, group);
        const std::array<std::byte, 1> byte{std::byte{'R'}};
        CHECK(kernel.posix().write(pipes.value()[1], byte));
    }
    if (mode == 5)
    {
        leader(kernel, group);
        CHECK(kernel.posix().close(pipes.value()[1]));
    }
    if (mode == 6)
    {
        CHECK(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
    }
    if (mode == 7)
    {
        CHECK(native::entry_stacks.activate_entry(thread->entry_stack, {group.pid, group.reader}, 0));
        CHECK(native::entry_stacks.deactivate_entry(thread->entry_stack, {group.pid, group.reader}, 0));
    }
    if (mode == 8)
    {
        CHECK(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
        CHECK(kernel.scheduler().activate_thread(group.pid, group.reader));
        CHECK(kernel.scheduler().register_current_wait(sched::ThreadWaitReason::deadline, 909));
    }
    expect(!native::private_pipe_signal_ready(kernel, *p, *thread));
    expect(!native::private_pipe_signal_complete(kernel, *p, *thread));
    expect(native::pipe_read_objects.resolve(object).ok() && thread->syscall_pending);
    expect(thread->native_frame.pc == before.pc && thread->native_frame.registers[14] == before.registers[14]);
    expect(native::private_signal_queue(*thread)->pending_mask().contains(10));
    retire(kernel, group);
}

void ignored_before_caught(Kernel& kernel)
{
    auto group = create(kernel);
    auto pipes = kernel.posix().pipe(0);
    CHECK(pipes);
    arm(kernel, group, pipes.value()[0]);
    caught(kernel, group, false);
    enqueue(kernel, group);
    native::private_signal_table(kernel, group.pid)->find(4)->handler = 1;
    enqueue(kernel, group, 4);
    auto* p = kernel.scheduler().find(group.pid);
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    expect(native::private_pipe_signal_complete(kernel, *p, *thread));
    expect(native::private_signal_deliver(kernel, *p, *thread));
    expect(thread->native_frame.pc == handler && thread->native_frame.registers[9] == 10);
    expect(!native::private_signal_queue(*thread)->pending_mask().contains(4));
    retire(kernel, group);
}

void recipient_step(Kernel& kernel, unsigned mode)
{
    auto group = create(kernel);
    auto pipes = kernel.posix().pipe(0);
    CHECK(pipes);
    arm(kernel, group, pipes.value()[0]);
    caught(kernel, group, true);
    enqueue(kernel, group);
    auto* p = kernel.scheduler().find(group.pid);
    auto* thread = kernel.scheduler().find_thread(group.pid, group.reader);
    const auto ticket = thread->wait_registration.ticket();
    if (mode == 1)
    {
        CHECK(kernel.scheduler().complete_wait(ticket, sched::WaitCompletion::ready));
    }
    if (mode == 2)
    {
        native::private_signal_table(kernel, group.pid)->find(10)->handler = 0;
    }
    mock::entry_trap = {hw::TrapKind::timer};
    const auto before = mock::entries;
    expect(native::step(kernel));
    expect(!native::pipe_read_object(group.pid, group.reader).pool);
    if (mode == 2)
    {
        expect(mock::entries == before && !thread->native_active);
        CHECK(kernel.scheduler().reap_orphans());
        expect(!kernel.scheduler().find(group.pid));
    }
    else
    {
        expect(mock::entries == before + 1 && mock::last_frame.pc == handler);
        std::array<std::byte, native::X86SignalFrame::prefix_bytes> saved{};
        CHECK(hw::copy_from_user(p->resources().native_space, saved.data(), mock::last_frame.sp, saved.size()));
        expect(native::X86SignalFrame::get(saved, native::X86SignalFrame::context_offset + 128, 8) == site);
        expect(native::X86SignalFrame::get(saved, native::X86SignalFrame::context_offset + 104, 8) == 0);
        expect(!thread->syscall_pending);
        retire(kernel, group);
    }
}
#ifdef OK_HOSTED_LOCK_MODEL
// CPU 1 skips the boot CPU's unrelated housekeeping. For a new trap the
// hosted step takes one lock before mock entry. Count from entry onwards.
uptr acquired{};

void free_step(Kernel& kernel, bool trapping = false)
{
    const auto cpu = smp::current_cpu();
    const auto bails = smp::free_cpus[cpu].bail_outs.load();
    acquired = smp::bkl_cpus[cpu].acquired.load();
    if (trapping)
    {
        mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&)
        { acquired = smp::bkl_cpus[smp::current_cpu()].acquired.load(); };
    }
    smp::arm_bkl_checks();
    CHECK(native::step(kernel));
    smp::bkl_checks_armed.store(false);
    mock::owned_hook = nullptr;
    CHECK(smp::bkl_cpus[cpu].acquired == acquired);
    CHECK(smp::free_cpus[cpu].bail_outs == bails);
    CHECK(!smp::kernel_cpus[cpu].bkl_asserts);
}

template <typename Owner, typename Peer>
void race(Owner owner, Peer peer)
{
    std::barrier start(2);
    std::thread other(
        [&]
        {
            smp::ScopedHostedCpu cpu(0);
            start.arrive_and_wait();
            peer();
        }
    );
    start.arrive_and_wait();
    owner();
    other.join();
}

enum class Event
{
    arm,
    wake,
    rearm,
    timeout,
    close,
    broken,
    signal,
    restart,
    signal_ready,
    frame_fault,
    stream_room,
    vector,
    socket
};

void transfer(Kernel& kernel, bool stream, bool writing, Event event)
{
    auto group = create(kernel, true);
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(group.pid);
    auto& thread = process.leader();
    const auto pair = stream ? scheduler.create_unix_socketpair(process.resources()) : kernel.posix().pipe(0);
    CHECK(pair);
    const auto fd = pair.value()[writing];
    const auto peer = pair.value()[!writing];
    const auto description = process.fd_table().entry(fd)->description;
    const auto* open = scheduler.open_description(description);
    const auto pipe = stream && writing ? open->unix_write_pipe : open->pipe;
    const bool partial = writing && (event == Event::restart || event == Event::close || event == Event::timeout);
    if (writing && !partial)
    {
        std::array<std::byte, sched::pipe_capacity> bytes{};
        CHECK(kernel.posix().write(fd, bytes));
        if (!stream)
        {
            // Leave the last three bytes in the only slot. The racing read
            // must retire the slot to make a pipe writer runnable.
            auto prefix = scheduler.read_pipe(pipe, {bytes.data(), bytes.size() - 3}, true);
            CHECK(prefix && prefix.value() == bytes.size() - 3);
        }
    }
    frame(kernel, group, fd);
    thread.native_frame.registers[14] = writing ? 1 : 0;
    thread.native_frame.registers[11] = partial ? sched::pipe_capacity + 3 : 3;
    if (event == Event::vector)
    {
        const native::PipeVector part{output + 64, 3};
        std::memcpy(mock::memory.data() + output - hw::user_begin, &part, sizeof(part));
        thread.native_frame.registers[14] = writing ? 20 : 19;
        thread.native_frame.registers[11] = 1;
    }
    if (event == Event::socket)
    {
        thread.native_frame.registers[14] = writing ? 44 : 45;
    }
    CHECK(kernel.posix().activate(0));
    const auto change = [&]
    {
        std::array<std::byte, 3> bytes{std::byte{'a'}};
        if (event == Event::close || event == Event::broken)
        {
            CHECK(scheduler.close_descriptor(process.resources(), peer));
        }
        else if (writing)
        {
            CHECK(scheduler.read_pipe(pipe, {bytes.data(), event == Event::stream_room ? 1u : 3u}, true));
        }
        else
        {
            CHECK(scheduler.write_pipe(pipe, bytes, true));
        }
    };
    const auto family = static_cast<usize>(
        event == Event::vector ? smp::KernelFamily::fd
        : stream               ? smp::KernelFamily::unix_socket
                               : smp::KernelFamily::pipe
    );
    const auto before = smp::free_cpus[1].free_families[family].load();
    if (event == Event::arm)
    {
        race([&] { free_step(kernel, true); }, change);
    }
    else
    {
        free_step(kernel, true);
    }
    CHECK(smp::free_cpus[1].free_families[family] == before + 1);
    const auto call = native::pipe_continuation(thread);
    mock::entry_trap = {hw::TrapKind::timer};
    if (event != Event::arm)
    {
        CHECK(call.object.pool && call.writing == writing && call.stream == stream);
        const auto wait = scheduler.wait_snapshot(process, thread);
        CHECK(wait.view == sched::SchedulerState::WaitView::parked && wait.ticket == call.ticket);
        CHECK(wait.wait_class == sched::WaitClass::interruptible);
        CHECK(open->references == 2);
        if (event == Event::rearm)
        {
            // A signal may be gone by the time its probe runs.
            CHECK(scheduler.probe_wait(call.ticket));
            free_step(kernel);
            const auto quiet = scheduler.wait_snapshot(process, thread);
            CHECK(quiet.view == sched::SchedulerState::WaitView::parked && !quiet.probed);
            CHECK(quiet.ticket == call.ticket && thread.queued_cpu == sched::no_cpu);
            CHECK(scheduler.complete_wait(call.ticket, sched::WaitCompletion::ready));
            race([&] { free_step(kernel); }, [&] { native::prune_pipe_waits(kernel); });
            const auto next = native::pipe_continuation(thread);
            CHECK(next.object == call.object && next.ticket.generation > call.ticket.generation);
            CHECK(!scheduler.complete_wait(call.ticket, sched::WaitCompletion::timeout));
        }
        if (event == Event::timeout)
        {
            CHECK(scheduler.arm_wait_deadline(call.ticket, mock::now + 1));
            ++mock::now;
            if (stream)
            {
                // A due process timer must survive a failed housekeeping turn.
                const auto slot = process.process_slot();
                scheduler.set_process_deadline(slot, mock::now);
                std::barrier rendezvous(2);
                race(
                    [&]
                    {
                        rendezvous.arrive_and_wait();
                        native::StepLock lock;
                        CHECK(native::housekeeping(kernel, lock, 1, mock::now) && !lock.held());
                        rendezvous.arrive_and_wait();
                    },
                    [&]
                    {
                        const smp::BklGuard guard;
                        rendezvous.arrive_and_wait();
                        rendezvous.arrive_and_wait();
                    }
                );
                CHECK(scheduler.wait_snapshot(process, thread).completion == sched::WaitCompletion::timeout);
                CHECK(scheduler.earliest_deadline() <= mock::now);
                scheduler.set_process_deadline(slot, sched::DeadlineHeap<sched::deadline_keys>::never);
            }
        }
        else if (
            event == Event::signal || event == Event::restart || event == Event::signal_ready
            || event == Event::stream_room || event == Event::frame_fault
        )
        {
            const native::SignalHold signals;
            caught(kernel, group, event == Event::restart);
            enqueue(kernel, group);
            if (event == Event::frame_fault)
            {
                mock::partial_output = 1;
            }
            if (event == Event::stream_room)
            {
                change();
                CHECK(!native::private_pipe_write_signal_ready(kernel, process, thread));
            }
        }
        else
        {
            race([&] { native::prune_pipe_waits(kernel); }, change);
        }
    }
    if (event == Event::signal_ready)
    {
        race([&] { free_step(kernel); }, change);
        if (thread.syscall_pending)
        {
            // The data arrived after the probe had looked: the call is queued, not lost.
            CHECK(thread.queued_cpu == 1);
            CHECK(scheduler.wait_snapshot(process, thread).completion == sched::WaitCompletion::ready);
            free_step(kernel);
        }
    }
    else if (thread.syscall_pending)
    {
        race([&] { free_step(kernel); }, [&] { native::prune_pipe_waits(kernel); });
    }
    if (event == Event::stream_room)
    {
        CHECK(native::pipe_continuation(thread).ticket != call.ticket);
        free_step(kernel);
    }
    CHECK(!native::pipe_continuation(thread).object.pool && !thread.syscall_pending);
    CHECK(open->references == 1);
    if (event == Event::frame_fault)
    {
        mock::partial_output = 0;
        const auto exit = scheduler.pending_exit(group.pid);
        CHECK(exit && exit->signal == 11);
        CHECK(native::step(kernel));
        CHECK(scheduler.reap_orphans());
        CHECK(!scheduler.find(group.pid));
        return;
    }
    const auto ready = scheduler.pipe_readiness(pipe);
    CHECK(ready);
    if (thread.native_frame.pc == handler)
    {
        CHECK(
            event == Event::signal || event == Event::restart || event == Event::signal_ready
            || event == Event::stream_room
        );
        using F = native::X86SignalFrame;
        std::array<std::byte, F::prefix_bytes> saved{};
        CHECK(hw::copy_from_user(process.resources().native_space, saved.data(), thread.native_frame.sp, saved.size()));
        const bool restart = event == Event::restart && !partial;
        CHECK(F::get(saved, F::context_offset + 128, 8) == (restart ? site : site + 2));
        CHECK(
            F::get(saved, F::context_offset + 104, 8)
            == (partial                       ? sched::pipe_capacity
                : restart                     ? 0
                : event == Event::stream_room ? 1
                                              : static_cast<u64>(-4))
        );
        if (event == Event::signal_ready)
        {
            CHECK(ready.value().buffered == (writing ? (stream ? sched::pipe_capacity - 3 : 0) : 3));
        }
    }
    else
    {
        CHECK(event != Event::signal && event != Event::restart && event != Event::stream_room);
        const i64 expected = partial                   ? static_cast<i64>(sched::pipe_capacity)
                             : event == Event::timeout ? -11
                             : event == Event::close   ? 0
                             : event == Event::broken  ? -32
                                                       : 3;
        CHECK(static_cast<i64>(thread.native_frame.registers[14]) == expected);
        if (expected == 3)
        {
            CHECK(ready.value().buffered == (writing ? (stream ? sched::pipe_capacity : 3) : 0));
        }
    }
    CHECK(!native::pipe_write_objects.accounting().live_objects);
    retire(kernel, group);
}

void retire_race(Kernel& kernel, bool exec)
{
    auto group = create(kernel);
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(group.pid);
    const auto pair = kernel.posix().pipe(0);
    CHECK(pair);
    arm(kernel, group, pair.value()[0]);
    const auto call = native::pipe_continuation(*scheduler.find_thread(group.pid, group.reader));
    leader(kernel, group);
    CHECK(kernel.posix().close(pair.value()[0]));
    race(
        [&]
        {
            const smp::BklGuard guard;
            if (exec)
            {
                native::ExecRetirement retirement{process, group.pid};
                const auto replaced = native::replace_entry_stacks(
                    native::entry_stacks,
                    process,
                    [&] { return kernel.posix().exec(group.pid, process.leader().context, process.resources().memory); }
                );
                CHECK(replaced && replaced.committed);
                retirement.consume(kernel, process);
            }
            else
            {
                CHECK(native::retire_native_thread(*scheduler.find_thread(group.pid, group.reader)));
                CHECK(scheduler.exit_thread(group.pid, group.reader));
            }
        },
        [&]
        {
            static_cast<void>(scheduler.complete_wait(call.ticket, sched::WaitCompletion::ready));
            native::prune_pipe_waits(kernel);
        }
    );
    native::prune_pipe_waits(kernel);
    CHECK(scheduler.run_queue(0).empty() && scheduler.run_queue(1).empty());
    CHECK(!native::pipe_read_objects.resolve(call.object));
    CHECK(!scheduler.complete_wait(call.ticket, sched::WaitCompletion::ready));
    retire(kernel, group);
}

void console_writes(Kernel& kernel, bool vectored)
{
    auto a = create(kernel, true);
    auto b = create(kernel, true);
    auto& s = kernel.scheduler();
    auto& first = *s.find(a.pid);
    auto& second = *s.find(b.pid);
    sched::OpenFileDescription console{.writable = true};
    console.terminal_origin = fs::TerminalNodeKind::console;
    const usize prefix = vectored ? 2 : 256;
    const std::string request = vectored ? "\x1b[31mred\x1b[0m" : std::string(500, 'x');
    std::memcpy(mock::memory.data() + output - hw::user_begin, request.data(), request.size());
    mock::memory[output - hw::user_begin + 600] = std::byte{'!'};
    boundary = output + prefix;
    const native::PipeVector parts[]{{output, vectored ? prefix : request.size()}, {boundary, request.size() - prefix}};
    const native::PipeVector other{output + 600, 1};
    between_copies = false;
    peer_finished = false;
    native::flush_emit();
    console_bytes.clear();
    recording = true;
    // Give the peer the whole gap. Only the writer gate can keep it out.
    mock::before_input = [](uptr address)
    {
        CHECK(!native::runtime_kernel->scheduler().tty_lock().owned_by_current_cpu());
        if (address == boundary)
        {
            between_copies.store(true);
            while (!peer_finished.load() && !(smp::cpu_mode(0) & smp::cpu_mode_spinning))
            {
                std::this_thread::yield();
            }
        }
    };
    race(
        [&]
        {
            bool complete = true;
            CHECK(
                native::tty_console_write(
                    kernel,
                    first,
                    first.leader(),
                    console,
                    {parts, vectored ? 2u : 1u},
                    1,
                    complete
                )
                == static_cast<i64>(request.size())
            );
            CHECK(complete);
        },
        [&]
        {
            while (!between_copies.load())
            {
                std::this_thread::yield();
            }
            bool complete = true;
            CHECK(native::tty_console_write(kernel, second, second.leader(), console, {&other, 1}, 1, complete) == 1);
            CHECK(complete);
            peer_finished.store(true);
        }
    );
    recording = false;
    mock::before_input = nullptr;
    CHECK(console_bytes == request + "!");
    retire(kernel, b);
    retire(kernel, a);
}

// Whether the peer on CPU 0 finished; false when it waits for a lock instead.
bool peer_returns()
{
    while (!peer_finished.load())
    {
        if (smp::cpu_mode(0) & smp::cpu_mode_spinning)
        {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

// A key on CPU 0 while CPU 1 is inside a write: the key is delivered at once
// and its echo follows the whole write.
void console_echo_during_write(Kernel& kernel, Group group)
{
    auto& process = *kernel.scheduler().find(group.pid);
    auto& ldisc = kernel.scheduler().console_terminal().ldisc;
    sched::OpenFileDescription console{.writable = true};
    console.terminal_origin = fs::TerminalNodeKind::console;
    const std::string request(300, 'x');
    std::memcpy(mock::memory.data() + output - hw::user_begin, request.data(), request.size());
    boundary = output + 256;
    between_copies = false;
    peer_finished = false;
    console_bytes.clear();
    recording = true;
    mock::before_input = [](uptr address)
    {
        if (address == boundary)
        {
            between_copies.store(true);
            CHECK(peer_returns());
        }
    };
    const auto buffered = ldisc.buffered();
    const native::PipeVector part{output, request.size()};
    race(
        [&]
        {
            bool complete = true;
            CHECK(
                native::tty_console_write(kernel, process, process.leader(), console, {&part, 1}, 1, complete)
                == static_cast<i64>(request.size())
            );
        },
        [&]
        {
            while (!between_copies.load())
            {
                std::this_thread::yield();
            }
            native::tty_console_input(kernel, 'e', sched::WakeSource::interrupt);
            native::tty_console_input(kernel, 'f', sched::WakeSource::interrupt);
            CHECK(ldisc.buffered() == buffered + 2 && ldisc.echo_pending() == 2);
            peer_finished.store(true);
        }
    );
    recording = false;
    mock::before_input = nullptr;
    CHECK(console_bytes == request + "ef" && !ldisc.echo_pending());
}

// A page of the writer's buffer goes away after the range check and comes back
// only after CPU 0 wrote to the console: the wait for it leaves the console free.
void console_write_page_wait(Kernel& kernel, Group group, Group other)
{
    auto& first = *kernel.scheduler().find(group.pid);
    auto& second = *kernel.scheduler().find(other.pid);
    sched::OpenFileDescription console{.writable = true};
    console.terminal_origin = fs::TerminalNodeKind::console;
    const std::string request = std::string(256, 'x') + std::string(44, 'y');
    std::memcpy(mock::memory.data() + output - hw::user_begin, request.data(), request.size());
    mock::memory[output - hw::user_begin + 600] = std::byte{'!'};
    boundary = output + 256;
    between_copies = false;
    peer_finished = false;
    writer_waits = false;
    console_bytes.clear();
    recording = true;
    mock::before_input = [](uptr address)
    {
        if (address == boundary && !between_copies.load())
        {
            mock::forbidden = boundary;
            between_copies.store(true);
        }
    };
    // CPU 1 spins only for the page. Announced from there, its failed copies
    // are over when the peer starts.
    smp::spin_service = []()
    {
        if (smp::current_cpu() == 1 && between_copies.load())
        {
            writer_waits.store(true);
        }
    };
    const native::PipeVector part{output, request.size()}, mark{output + 600, 1};
    std::atomic<bool> page_held{};
    bool returned{};
    // The page's provider: its lock is what the writer waits for.
    std::thread provider(
        [&]
        {
            smp::ScopedHostedCpu cpu(2);
            const sched::AddressSpaceGate::Hold hold(first.resources().mm);
            page_held.store(true);
            while (!writer_waits.load())
            {
                std::this_thread::yield();
            }
            returned = peer_returns();
            mock::forbidden = 0;
        }
    );
    while (!page_held.load())
    {
        std::this_thread::yield();
    }
    race(
        [&]
        {
            bool complete = true;
            CHECK(
                native::tty_console_write(kernel, first, first.leader(), console, {&part, 1}, 1, complete)
                == static_cast<i64>(request.size())
            );
        },
        [&]
        {
            while (!writer_waits.load())
            {
                std::this_thread::yield();
            }
            bool complete = true;
            CHECK(native::tty_console_write(kernel, second, second.leader(), console, {&mark, 1}, 1, complete) == 1);
            peer_finished.store(true);
        }
    );
    provider.join();
    smp::spin_service = nullptr;
    recording = false;
    mock::before_input = nullptr;
    CHECK(returned);
    CHECK(console_bytes == std::string(256, 'x') + "!" + std::string(44, 'y'));
}

// A key that arrives between the writer's last echo and its leaving the gate
// finds the gate taken. The writer's look after leaving writes the echo.
void console_echo_at_leave(Kernel& kernel, Group group)
{
    auto& process = *kernel.scheduler().find(group.pid);
    auto& ldisc = kernel.scheduler().console_terminal().ldisc;
    sched::OpenFileDescription console{.writable = true};
    console.terminal_origin = fs::TerminalNodeKind::console;
    mock::memory[output - hw::user_begin] = std::byte{'x'};
    const native::PipeVector part{output, 1};
    console_bytes.clear();
    recording = true;
    smp::detail::hosted_gate_leaving = [](smp::LockRank rank)
    {
        if (rank != smp::LockRank::console_writer)
        {
            return;
        }
        smp::detail::hosted_gate_leaving = nullptr;
        smp::ScopedHostedCpu cpu(0);
        auto& target = *native::runtime_kernel;
        native::tty_console_input(target, 'z', sched::WakeSource::interrupt);
        CHECK(target.scheduler().console_terminal().ldisc.echo_pending() == 1);
    };
    bool complete = true;
    CHECK(native::tty_console_write(kernel, process, process.leader(), console, {&part, 1}, 1, complete) == 1);
    recording = false;
    CHECK(!smp::detail::hosted_gate_leaving);
    CHECK(!ldisc.echo_pending() && console_bytes == "xz");
}

void console_echo()
{
    // Its own kernel: only pid 1 may lease the console.
    static Kernel kernel;
    CHECK(kernel.boot({}));
    auto& s = kernel.scheduler();
    CHECK(s.configure_cpus(3));
    CHECK(s.set_online_cpus(7));
    smp::ScopedHostedCpu cpu(1);
    const auto init = s.create_init_process(kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 8192}));
    CHECK(init);
    auto writer = create(kernel, true);
    auto other = create(kernel, true);
    s.find(init.value())->leader().native_active = true;
    CHECK(s.set_runnable(init.value()));
    CHECK(s.activate_thread(init.value(), init.value()));
    s.find(writer.pid)->set_parent(init.value());
    CHECK(s.find(init.value())->add_child(writer.pid));
    CHECK(s.claim_console(writer.pid));
    s.console_terminal().termios.lflag |= tty::lflag::echo;
    native::flush_emit();
    console_echo_during_write(kernel, writer);
    console_write_page_wait(kernel, writer, other);
    console_echo_at_leave(kernel, writer);
    for (smp::CpuId id : {0, 1, 2})
    {
        CHECK(!smp::lock_violation_count(id));
    }
    leader(kernel, other);
    retire(kernel, other);
    // The lease holder is init's child: init reaps it.
    leader(kernel, writer);
    native::release_process(kernel, writer.pid);
    CHECK(s.exit_process(writer.pid, 0));
    CHECK(s.activate_thread(init.value(), init.value()));
    CHECK(kernel.posix().activate(init.value()));
    CHECK(kernel.posix().wait(init.value(), writer.pid));
    expect(native::runtime_status().ok());
}

void task_observation(Kernel& kernel)
{
    auto group = create(kernel, true);
    auto& s = kernel.scheduler();
    auto& p = *s.find(group.pid);
    auto& thread = p.leader();
    auto pin = s.pin(group.pid);
    // Force each observer against a task transition on the other CPU.
    const auto serialized = [&](auto observe)
    {
        std::atomic<bool> done{};
        std::thread reader;
        {
            sched::TaskGuard guard{*pin.slot()};
            reader = std::thread(
                [&]
                {
                    const smp::ScopedHostedCpu cpu{0};
                    observe();
                    done.store(true);
                }
            );
            while (!done.load() && !(smp::cpu_mode(0) & smp::cpu_mode_spinning))
            {
                std::this_thread::yield();
            }
            CHECK(!done.load());
        }
        reader.join();
    };
    frame(kernel, group, 1);
    for (const auto syscall : {1, 20, 11})
    {
        thread.native_frame.registers[14] = syscall;
        serialized(
            [&]
            {
                const auto before = smp::lock_stat_total(smp::LockStat::task, false);
                CHECK(native::route_linux<lu::Profile::x86_64>(kernel, p, thread).free);
                CHECK(smp::lock_stat_total(smp::LockStat::task, false) == before + 1);
            }
        );
    }
    serialized([&] { CHECK(p.state() == sched::ProcessState::running); });
    // A native change checks for siblings before it refuses kernel credentials.
    const auto keep = [](auto, std::span<const u8>) { return Status::success(); };
    const auto linux_ids = user::linux_credentials::select<lu::Profile::x86_64>(117);
    const auto native_ids = user::native_credentials::select(syscall::Number::setresuid);
    CHECK(linux_ids && native_ids);
    std::array<u64, 6> unchanged{};
    unchanged.fill(~u64{0});
    // Its caller has frozen the siblings (linux_credentials::freeze).
    CHECK(user::linux_credentials::dispatch<lu::Profile::x86_64>(p, *linux_ids, unchanged, keep) == -1);
    serialized([&] { CHECK(user::native_credentials::dispatch(p, *native_ids, unchanged, keep) == -1); });
    const auto observes = [](smp::LockStat stat, auto work)
    {
        const auto before = smp::lock_stat_total(stat, false);
        work();
        CHECK(smp::lock_stat_total(stat, false) > before);
    };
    observes(
        smp::LockStat::files,
        [&]
        {
            thread.native_frame.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(lu::Operation::ioctl);
            const auto route = native::route_linux<lu::Profile::x86_64>(kernel, p, thread);
            CHECK(!route.free && route.bail_out && !route.pinned);
        }
    );
    observes(smp::LockStat::task, [&] { native::audit_probed_poll(kernel, {group.pid, group.reader}); });
    observes(smp::LockStat::ofd_table, [&] { CHECK(kernel.posix().ready_events(1, posix::ReadyEvents::writable)); });
    observes(smp::LockStat::ofd_table, [&] { CHECK(native::desktop_target(kernel, p, 1).description); });
    native::PosixTimer timer{.thread = group.reader};
    serialized([&] { CHECK(!native::target_gone(kernel, group.pid, timer)); });
    serialized([&] { static_cast<void>(native::record_queued(kernel, group.pid, timer)); });
    auto* timers = native::acquire_timers(group.pid);
    CHECK(timers);
    const auto before = smp::lock_stat_total(smp::LockStat::task, false);
    CHECK(native::service_timers(kernel, *timers, mock::now));
    CHECK(smp::lock_stat_total(smp::LockStat::task, false) == before);
    *timers = {};
    const auto pair = kernel.posix().pipe(0);
    CHECK(pair);
    arm(kernel, group, pair.value()[0]);
    serialized([&] { CHECK(!native::resume_needs_lock(kernel, {}, p, thread)); });
    const auto sibling = s.create_thread(group.pid, thread.context);
    CHECK(sibling && native::resume_needs_lock(kernel, {}, p, thread));
    CHECK(s.exit_thread(group.pid, sibling.value()));
    pin.release();
    retire(kernel, group);
}

void reuse_before_prune(Kernel& kernel)
{
    auto group = create(kernel);
    auto& s = kernel.scheduler();
    auto& p = *s.find(group.pid);
    const auto pair = kernel.posix().pipe(0);
    CHECK(pair);
    arm(kernel, group, pair.value()[0]);
    auto* old = s.find_thread(group.pid, group.reader);
    const auto lease = old->entry_stack;
    const auto call = native::pipe_continuation(*old);
    leader(kernel, group);
    CHECK(kernel.posix().close(pair.value()[0]));
    CHECK(native::retire_native_thread(*old));
    CHECK(s.exit_thread(group.pid, group.reader));
    const auto next = s.create_thread_prepared(group.pid, p.leader().context, native::prepare_native_thread);
    CHECK(next && next.value() != group.reader);
    auto* worker = s.find_thread(group.pid, next.value());
    CHECK(worker == old && worker->entry_stack.slot == lease.slot && worker->entry_stack != lease);
    CHECK(!native::vacant_pipe_slot(*worker));
    native::prune_pipe_waits(kernel);
    CHECK(native::vacant_pipe_slot(*worker));
    CHECK(!native::pipe_read_objects.resolve(call.object));
    CHECK(!s.pipe_readiness(call.pipe).value().readers);
    CHECK(native::retire_native_thread(*worker));
    CHECK(s.exit_thread(group.pid, next.value()));
    retire(kernel, group);
}

void free_pipe_races(Kernel& kernel)
{
    CHECK(kernel.scheduler().configure_cpus(2));
    CHECK(kernel.scheduler().set_online_cpus(3));
    smp::ScopedHostedCpu cpu(1);
    smp::runs_thread = [](u64 pid, u64 tid) noexcept
    {
        const auto& slot = native::runtime_kernel->scheduler().cpu_slot(smp::current_cpu());
        return slot.pid == pid && slot.tid == tid;
    };
    task_observation(kernel);
    reuse_before_prune(kernel);
    for (bool vector : {false, true})
    {
        console_writes(kernel, vector);
        auto group = create(kernel, true);
        frame(kernel, group, 1);
        auto& thread = kernel.scheduler().find(group.pid)->leader();
        const native::PipeVector part{output + 64, 3};
        std::memcpy(mock::memory.data() + output - hw::user_begin, &part, sizeof(part));
        thread.native_frame.registers[14] = vector ? 20 : 1;
        thread.native_frame.registers[11] = vector ? 1 : 3;
        CHECK(kernel.posix().activate(0));
        free_step(kernel, true);
        CHECK(thread.native_frame.registers[14] == 3);
        retire(kernel, group);
    }
    for (usize round = 0; round < 4; ++round)
    {
        for (bool stream : {false, true})
        {
            transfer(kernel, stream, true, Event::broken);
            for (bool writing : {false, true})
            {
                for (auto event :
                     {Event::arm,
                      Event::wake,
                      Event::vector,
                      Event::rearm,
                      Event::timeout,
                      Event::close,
                      Event::signal,
                      Event::restart,
                      Event::signal_ready})
                {
                    transfer(kernel, stream, writing, event);
                }
            }
        }
        transfer(kernel, false, false, Event::frame_fault);
        transfer(kernel, true, true, Event::stream_room);
        transfer(kernel, true, true, Event::socket);
        transfer(kernel, true, false, Event::socket);
        retire_race(kernel, false);
        retire_race(kernel, true);
    }
    for (smp::CpuId id : {0, 1})
    {
        CHECK(!smp::lock_violation_count(id));
        CHECK(!smp::kernel_cpus[id].bkl_asserts);
    }
    for (usize i = 0; i < smp::kernel_check_count; ++i)
    {
        CHECK(!smp::check_total(static_cast<smp::KernelCheck>(i)));
    }
    std::printf("PIPE_WAIT_RACES_PASS scope=model guest=0 hardware_smp=0\n");
}
#endif
} // namespace

int main()
{
    static_assert(lu::configured_native_profile() == lu::Profile::x86_64);
    static Kernel kernel;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    for (bool restart : {false, true})
    {
        for (unsigned wake = 0; wake < 3; ++wake)
        {
            publication(kernel, restart, wake == 1, wake == 2);
        }
    }
    for (unsigned mode = 0; mode < 9; ++mode)
    {
        eligibility(kernel, mode);
    }
    ignored_before_caught(kernel);
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        recipient_step(kernel, mode);
    }
#ifdef OK_HOSTED_LOCK_MODEL
    free_pipe_races(kernel);
    console_echo();
#endif
    expect(native::entry_stacks.accounting().leased_slots == 0);
    std::printf("PIPE_SIGNAL_MODEL_PASS hosted=1 native=0 checks=%zu\n", checks);
}
