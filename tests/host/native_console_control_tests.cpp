// Canonical scheduler and native/Linux dispatch with hosted checked-copy maps.
// The signal runtime is on, as in the kernel: background access is job-controlled.
#define OK_NATIVE_SIGNAL_RUNTIME 1
#include "native_clock_model.hpp"

namespace
{
using N = syscall::Number;
using Pid = sched::ProcessId;
constexpr uptr output = hw::user_begin + 128, vectors = hw::user_begin + 512, act_at = hw::user_begin + 1024,
               status_at = hw::user_begin + 1088;
usize checks{}, profile_calls{};

void activate(Kernel& kernel, Pid pid)
{
    auto* process = kernel.scheduler().find(pid);
    CHECK(process);
    if (process->state() == sched::ProcessState::created)
    {
        CHECK(kernel.scheduler().set_runnable(pid));
    }
    process->leader().native_active = true;
    CHECK(kernel.posix().activate(pid));
}

std::pair<i64, bool> invoke(Kernel& kernel, Pid pid, N number, std::array<uptr, 6> args = {})
{
    ++checks;
    activate(kernel, pid);
    auto* thread = kernel.scheduler().current_thread();
    bool done = true;
    const auto result = native::dispatch(kernel, pid, {static_cast<uptr>(number), args}, done);
    if (done)
    {
        thread->console_wait_epoch = 0;
    }
    return {result, done};
}

i64 call(Kernel& kernel, Pid pid, N number, std::array<uptr, 6> args = {})
{
    const auto [result, done] = invoke(kernel, pid, number, args);
    CHECK(done);
    return result;
}

i64 ioctl(Kernel& kernel, Pid pid, u64 command, uptr argument = 0, i32 fd = 0)
{
    return call(kernel, pid, N::ioctl, {static_cast<uptr>(fd), static_cast<uptr>(command), argument});
}

void store_pid(i32 pid)
{
    std::memcpy(mock::memory.data() + 128, &pid, sizeof(pid));
}

i32 loaded_pid()
{
    i32 result{};
    std::memcpy(&result, mock::memory.data() + 128, sizeof(result));
    return result;
}

Pid fork(Kernel& kernel, Pid parent)
{
    activate(kernel, parent);
    const auto child = kernel.scheduler().fork_process(parent);
    CHECK(child);
    return child.value();
}

// Native rt_sigaction with SIG_DFL or SIG_IGN (ok/uapi/job_control.h).
void disposition(Kernel& kernel, Pid pid, u32 signal, u64 handler)
{
    const ok_sigaction action{handler, 0, 0};
    std::memcpy(mock::memory.data() + (act_at - hw::user_begin), &action, sizeof(action));
    CHECK(call(kernel, pid, N::rt_sigaction, {signal, act_at, 0, 8}) == 0);
}

// The process is stopped by `signal` and its thread parks in job control
// under the console's key; its native parent sees the stop with WUNTRACED.
void stopped_by(Kernel& kernel, Pid parent, Pid pid, u32 signal)
{
    const auto* process = kernel.scheduler().find(pid);
    const auto& thread = process->leader();
    CHECK(process->job_control().stopped && process->job_control().stop_signal == signal);
    CHECK(
        thread.state == sched::ProcessState::blocked && thread.wait_reason == sched::ThreadWaitReason::job_control
        && thread.wait_key == 0
    );
    CHECK(call(kernel, parent, N::wait4, {pid, status_at, OK_WNOHANG | OK_WUNTRACED, 0}) == static_cast<i64>(pid));
    u32 status{};
    std::memcpy(&status, mock::memory.data() + (status_at - hw::user_begin), 4);
    CHECK(status == ((signal << 8) | 0x7f));
}

void cont(Kernel& kernel, Pid pid)
{
    CHECK(native::send_kernel_process_signal(kernel, pid, OK_SIGCONT) == native::KernelSignalSend::ignored);
    CHECK(!kernel.scheduler().find(pid)->job_control().stopped);
}

template <lu::Profile Profile>
hw::UserFrame linux_ioctl_frame(u64 fd, u64 command, u64 argument)
{
    using Codec = lu::Codec<Profile>;
    hw::UserFrame frame{};
    frame.registers.fill(~uptr{0});
    // x86 trap-frame slots differ from the generic profile register indices.
    constexpr usize number = Profile == lu::Profile::i386     ? 7
                             : Profile == lu::Profile::x86_64 ? 14
                                                              : Codec::profile.number_register;
    constexpr std::array<usize, 3> slots = Profile == lu::Profile::i386 ? std::array<usize, 3>{4, 6, 5}
                                           : Profile == lu::Profile::x86_64
                                               ? std::array<usize, 3>{9, 10, 11}
                                               : std::array<usize, 3>{
                                                     static_cast<usize>(Codec::profile.argument_registers[0]),
                                                     static_cast<usize>(Codec::profile.argument_registers[1]),
                                                     static_cast<usize>(Codec::profile.argument_registers[2])
                                                 };
    frame.registers[number] = *Codec::syscall_number(lu::Operation::ioctl);
    frame.registers[slots[0]] = fd;
    frame.registers[slots[1]] = command;
    frame.registers[slots[2]] = argument;
    return frame;
}

template <lu::Profile Profile>
void linux_profile(Kernel& kernel, Pid login, Pid peer)
{
    using Ioctl = lu::ConsoleIoctlCodec<Profile>;
    activate(kernel, login);
    auto* process = kernel.scheduler().find(login);
    process->resources().personality = sched::UserPersonality::linux;
    auto dispatch = [&](u64 fd, u64 command, u64 argument)
    {
        auto frame = linux_ioctl_frame<Profile>(fd, command, argument);
        bool done = true;
        ++profile_calls;
        const auto result = user::linux_bootstrap::dispatch<Profile>(
            kernel,
            login,
            frame,
            done,
            [&](hw::Syscall, bool&) -> i64
            {
                CHECK(false);
                return -5;
            }
        );
        CHECK(done);
        CHECK(user::linux_bootstrap::complete<Profile>(frame, result));
        const auto decoded = lu::NativeBridge<Profile>::decode_return(frame);
        CHECK(decoded);
        CHECK(decoded.value().error == (result < 0 ? static_cast<u32>(-result) : 0));
        return result;
    };
    // A foreign requested PID must fail before either checked-copy callback.
    for (const auto operation : {lu::ConsoleIoctlOperation::get_pgrp, lu::ConsoleIoctlOperation::set_pgrp})
    {
        auto frame = linux_ioctl_frame<Profile>(0, *Ioctl::number(operation), hw::user_end);
        const auto copies = mock::copies, outputs = mock::outputs;
        bool done = true;
        ++profile_calls;
        CHECK(
            user::linux_bootstrap::dispatch<Profile>(
                kernel,
                peer,
                frame,
                done,
                [&](hw::Syscall, bool&) -> i64
                {
                    CHECK(false);
                    return -5;
                }
            )
            == -22
        );
        CHECK(done && mock::copies == copies && mock::outputs == outputs);
    }
    constexpr u64 high = u64{0x12345678} << 32;
    CHECK(dispatch(high | 99, ~u64{0}, 0) == -9);
    CHECK(dispatch(high, ~u64{0}, 0) == -25);
    // Linux request truncation and scalar arg narrowing preserve the syscall ABI.
    CHECK(dispatch(high, high | *Ioctl::number(lu::ConsoleIoctlOperation::acquire), high) == 0);
    mock::memory.fill(std::byte{0xa5});
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_sid), output) == 0);
    std::array<u8, 4> expected{};
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(login)));
    for (usize index = 0; index < expected.size(); ++index)
    {
        CHECK(mock::memory[128 + index] == static_cast<std::byte>(expected[index]));
    }
    CHECK(mock::memory[127] == std::byte{0xa5} && mock::memory[132] == std::byte{0xa5});
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(peer)));
    std::memcpy(mock::memory.data() + 128, expected.data(), expected.size());
    const u64 setter = *Ioctl::number(lu::ConsoleIoctlOperation::set_pgrp);
    CHECK(dispatch(0, setter | high, output) == 0);
    if (setter & 0x80000000U)
    {
        CHECK(dispatch(0, setter | 0xffffffff00000000ULL, output) == 0);
    }
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_pgrp), hw::user_end) == -14);
    // A PID wire value is exactly four bytes, including on LP64 profiles.
    constexpr uptr endpoint = hw::user_begin + mock::memory.size() - 4;
    constexpr usize tail = mock::memory.size() - 4;
    mock::memory[tail - 1] = std::byte{0xa5};
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_pgrp), endpoint) == 0);
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(peer)));
    for (usize index = 0; index < expected.size(); ++index)
    {
        CHECK(mock::memory[tail + index] == static_cast<std::byte>(expected[index]));
    }
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_sid), endpoint) == 0);
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(login)));
    for (usize index = 0; index < expected.size(); ++index)
    {
        CHECK(mock::memory[tail + index] == static_cast<std::byte>(expected[index]));
    }
    CHECK(mock::memory[tail - 1] == std::byte{0xa5});
    const auto boundary_outputs = mock::outputs;
    const auto boundary_bytes = mock::memory;
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_sid), endpoint + 1) == -14);
    CHECK(mock::outputs == boundary_outputs && mock::memory == boundary_bytes);
    mock::write_forbidden = endpoint + 3;
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_pgrp), endpoint) == -14);
    CHECK(mock::outputs == boundary_outputs && mock::memory == boundary_bytes);
    mock::write_forbidden = 0;
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(peer)));
    std::memcpy(mock::memory.data() + tail, expected.data(), expected.size());
    CHECK(dispatch(0, setter, endpoint) == 0);
    CHECK(mock::last_input == endpoint && mock::last_input_size == 4);
    CHECK(dispatch(0, setter, endpoint + 1) == -14);
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_pgrp), output) == 0);
    for (usize index = 0; index < expected.size(); ++index)
    {
        CHECK(mock::memory[128 + index] == static_cast<std::byte>(expected[index]));
    }
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(login)));
    std::memcpy(mock::memory.data() + 128, expected.data(), expected.size());
    mock::forbidden = output + 3;
    CHECK(dispatch(0, setter, output) == -14);
    CHECK(mock::last_input == output && mock::last_input_size == 4);
    mock::forbidden = 0;
    CHECK(dispatch(0, *Ioctl::number(lu::ConsoleIoctlOperation::get_pgrp), output) == 0);
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(peer)));
    for (usize index = 0; index < expected.size(); ++index)
    {
        CHECK(mock::memory[128 + index] == static_cast<std::byte>(expected[index]));
    }
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(login)));
    std::memcpy(mock::memory.data() + 128, expected.data(), expected.size());
    CHECK(dispatch(0, setter, output) == 0);
    // Terminal requests copy exactly the profile's kernel struct sizes.
    using Tty = lu::TtyIoctlCodec<Profile>;
    using T = lu::TerminalIoctl;
    mock::memory.fill(std::byte{0xa5});
    CHECK(dispatch(0, *Tty::number(T::get_attributes), output) == 0);
    CHECK(mock::memory[127] == std::byte{0xa5} && mock::memory[128 + Tty::termios_bytes] == std::byte{0xa5});
    tty::Termios termios{};
    tty::ForeignResidue residue{};
    CHECK(
        Tty::decode_termios(
            {reinterpret_cast<const u8*>(mock::memory.data()) + 128, Tty::termios_bytes},
            termios,
            residue
        )
    );
    CHECK(termios == tty::console_compat_termios());
    CHECK(dispatch(0, *Tty::number(T::set_now), output) == 0 && mock::last_input_size == Tty::termios_bytes);
    CHECK(dispatch(0, *Tty::number(T::set_drain) | high, output) == 0);
    CHECK(dispatch(0, *Tty::number(T::set_flush), endpoint) == -14);
    CHECK(kernel.scheduler().console_terminal().termios == tty::console_compat_termios());
    mock::memory.fill(std::byte{0xa5});
    CHECK(dispatch(0, *Tty::number(T::get_window), output) == 0);
    tty::WinSize window{};
    CHECK(Tty::decode_window({reinterpret_cast<const u8*>(mock::memory.data()) + 128, 8}, window));
    CHECK(window == tty::console_window() && mock::memory[136] == std::byte{0xa5});
    CHECK(dispatch(0, *Tty::number(T::set_window), output) == 0); // Unchanged: no SIGWINCH.
    CHECK(dispatch(0, *Tty::number(T::input_pending), output) == 0);
    CHECK(Tty::decode_int({reinterpret_cast<const u8*>(mock::memory.data()) + 128, 4}).value() == 0);
    CHECK(dispatch(0, *Tty::number(T::drain_break), 1) == 0);
    // The TCFLSH selector is the whole word: high bits are EINVAL and flush nothing.
    constexpr bool wide = lu::Codec<Profile>::profile.word_bytes == 8;
    auto& console = kernel.scheduler().console_terminal();
    const std::array<std::byte, 1> pending{std::byte{'z'}};
    static_cast<void>(console.ldisc.receive(console.termios, pending, 0, true));
    CHECK(dispatch(0, *Tty::number(T::flush), high | 2) == (wide ? -22 : 0));
    CHECK(console.ldisc.buffered() == (wide ? 1u : 0u));
    CHECK(dispatch(0, *Tty::number(T::flush), 2) == 0 && !console.ldisc.buffered());
    CHECK(dispatch(0, *Tty::number(T::flush), 3) == -22);
    // TIOCNOTTY now acts (the login shell would hang its own console up);
    // the PTY-only requests stay refused on the console.
    for (const auto refused : {T::get_pty_number, T::set_pty_lock})
    {
        CHECK(dispatch(0, *Tty::number(refused), output) == -25);
    }
    CHECK(Ioctl::encode_pid(expected, static_cast<i32>(login)));
    std::memcpy(mock::memory.data() + 128, expected.data(), expected.size());
    process->resources().personality = sched::UserPersonality::native;
}

// struct ok_termios, ok_winsize and int on the console (native wire).
void terminal_rows(Kernel& kernel, Pid login, Pid peer)
{
    auto& console = kernel.scheduler().console_terminal();
    mock::memory.fill(std::byte{0xa5});
    CHECK(ioctl(kernel, login, OK_TCGETS, output) == 0 && mock::memory[128 + 36] == std::byte{0xa5});
    tty::Termios termios{};
    tty::ForeignResidue residue{};
    using Wire = tty::NativeTermiosWire<std::endian::native == std::endian::big>;
    const auto stored = [&] { return std::span<const u8>{reinterpret_cast<const u8*>(mock::memory.data()) + 128, 36}; };
    CHECK(Wire::decode(stored(), termios, residue) && termios == tty::console_compat_termios());
    // A caller outside the lease reads attributes and window only; the
    // association check precedes the copy-in.
    CHECK(ioctl(kernel, 1, OK_TCGETS, output) == 0 && ioctl(kernel, 1, OK_TIOCGWINSZ, output, 1) == 0);
    for (const u64 request :
         {OK_TCSETS,
          OK_TCSETSW,
          OK_TCSETSF,
          OK_TCSBRK,
          OK_TCFLSH,
          OK_TIOCSWINSZ,
          OK_FIONREAD,
          OK_TIOCSPGRP,
          OK_TIOCGPGRP,
          OK_TIOCSCTTY})
    {
        CHECK(ioctl(kernel, 1, request, hw::user_end) == -25);
    }
    CHECK(ioctl(kernel, login, OK_TCSETS, hw::user_end) == -14);
    CHECK(ioctl(kernel, 1, OK_TIOCNOTTY) == -25 && ioctl(kernel, login, 0x80045430U, output) == -25);
    // Cooked mode: ICANON holds input until a line ends; FIONREAD counts complete lines.
    auto cooked = tty::console_compat_termios();
    cooked.lflag |= tty::lflag::icanon;
    std::array<u8, 36> bytes{};
    CHECK(Wire::encode(cooked, {}, bytes));
    std::memcpy(mock::memory.data() + 128, bytes.data(), bytes.size());
    CHECK(ioctl(kernel, login, OK_TCSETS, output) == 0 && console.termios == cooked);
    native::input('h');
    native::input('i');
    CHECK(ioctl(kernel, login, OK_FIONREAD, output) == 0 && loaded_pid() == 0);
    CHECK(invoke(kernel, login, N::read, {0, output, 8}) == std::pair(i64{-11}, false));
    native::input('\r');
    CHECK(ioctl(kernel, login, OK_FIONREAD, output) == 0 && loaded_pid() == 3);
    CHECK(call(kernel, login, N::read, {0, output, 8}) == 3 && std::memcmp(mock::memory.data() + 128, "hi\n", 3) == 0);
    // TCSETSF and TCFLSH discard input; TCSETSW and TCSBRK complete at once.
    native::input('x');
    native::input('\n');
    std::memcpy(mock::memory.data() + 128, bytes.data(), bytes.size());
    CHECK(ioctl(kernel, login, OK_TCSETSF, output) == 0 && !console.ldisc.buffered());
    native::input('y');
    native::input('\n');
    CHECK(ioctl(kernel, login, OK_TCFLSH, 1) == 0 && console.ldisc.buffered() == 2);
    constexpr bool wide = sizeof(uptr) == 8; // The native selector is the whole word too.
    CHECK(ioctl(kernel, login, OK_TCFLSH, static_cast<uptr>(u64{1} << 32)) == (wide ? -22 : 0));
    CHECK(console.ldisc.buffered() == (wide ? 2u : 0u));
    CHECK(ioctl(kernel, login, OK_TCFLSH, 3) == -22 && ioctl(kernel, login, OK_TCFLSH, 0) == 0);
    CHECK(!console.ldisc.buffered() && ioctl(kernel, login, OK_TCSBRK, 1) == 0);
    std::memcpy(mock::memory.data() + 128, bytes.data(), bytes.size());
    CHECK(ioctl(kernel, login, OK_TCSETSW, output) == 0);
    // ICANON off with a partial line makes it readable (n_tty_set_termios).
    native::input('p');
    CHECK(Wire::encode(tty::console_compat_termios(), {}, bytes));
    std::memcpy(mock::memory.data() + 128, bytes.data(), bytes.size());
    CHECK(ioctl(kernel, login, OK_TCSETS, output) == 0 && console.termios == tty::console_compat_termios());
    CHECK(call(kernel, login, N::read, {0, output, 8}) == 1 && mock::memory[128] == std::byte{'p'});
    // Window: 24x80 by default; a change queues SIGWINCH for the foreground group.
    CHECK(ioctl(kernel, login, OK_TIOCGWINSZ, output) == 0);
    std::array<u16, 4> window{};
    std::memcpy(window.data(), mock::memory.data() + 128, sizeof(window));
    CHECK(window[0] == 24 && window[1] == 80 && window[2] == 0 && window[3] == 0);
    window = {50, 132, 0, 0};
    std::memcpy(mock::memory.data() + 128, window.data(), sizeof(window));
    CHECK(ioctl(kernel, peer, OK_TIOCSWINSZ, output) == 0 && console.window == (tty::WinSize{50, 132, 0, 0}));
    CHECK(!console.outbox_count); // Drained by the native ioctl path.
    window = {24, 80, 0, 0};
    std::memcpy(mock::memory.data() + 128, window.data(), sizeof(window));
    CHECK(ioctl(kernel, login, OK_TIOCSWINSZ, output) == 0 && console.window == tty::console_window());
}

void readiness_handoff(Kernel& kernel, Pid login, Pid peer)
{
    auto& scheduler = kernel.scheduler();
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    // Rounds 2 to 4 are the poll audit (spec 4.10): the poll's channel entry
    // is dropped before the input, as a missing wake site would leave it. In
    // round 2 the wake is lost and the audit counts it. In rounds 3 and 4 a
    // producer owes the channel its wake (its mark, as between its commit and
    // its wake_waiters): audits that find the readiness then defer and the
    // poll stays parked. In round 3 the mark settles with no wake (lost after
    // all) and the next audit counts it; in round 4 the wake completes the
    // poll and nothing is counted.
    for (const int round : {0, 1, 2, 3, 4})
    {
        const bool select = round == 1, audited = round >= 2, owing = round >= 3, woken = round == 4;
        store_pid(static_cast<i32>(login));
        CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
        activate(kernel, login);
        const auto tid = scheduler.current_thread()->tid;
        const auto description = scheduler.find(login)->fd_table().entry(0)->description;
        const auto references = scheduler.open_description(description)->references;
        const auto live_objects = native::poll_objects.accounting().live_objects;
        mock::memory.fill(std::byte{0xa5});
        bool done = true;
        const std::array<ok_pollfd, 1> fds{{{0, OK_POLLIN, 0}}};
        if (select)
        {
            native::SelectRequest request{};
            request.sets = {{output + 32, output + 48, output + 64}, {1, 0, 1}, 1, 8};
            CHECK(native::begin_select(kernel, login, request, done) == 0 && !done);
        }
        else
        {
            std::memcpy(mock::memory.data() + 160, fds.data(), sizeof(fds));
            native::PollRequest request{};
            request.output = output + 32;
            request.descriptors = fds;
            CHECK(native::begin_poll(kernel, login, request, done) == 0 && !done);
        }
        auto* waiter = scheduler.find_thread(login, tid);
        CHECK(waiter);
        const auto ticket = waiter->wait_registration.ticket();
        const auto object = native::poll_object(login, tid);
        CHECK(waiter->state == sched::ProcessState::blocked && waiter->wait_reason == sched::ThreadWaitReason::poll);
        CHECK(waiter->wait_registration.pending(ticket) && native::poll_objects.resolve(object));
        CHECK(native::poll_objects.accounting().live_objects == live_objects + 1);
        CHECK(scheduler.open_description(description)->references == references + 1);
        // Direct admission above models the saved syscall; the result is
        // produced by the owner's runtime step, followed by one synthetic timer.
        const auto original_frame = waiter->native_frame;
        waiter->native_frame = hw::initial_frame(hw::user_begin + 1024, hw::user_begin + 4096);
        waiter->native_frame.registers[0] = 99;
        waiter->syscall_pending = true;
        CHECK(native::prepare_native_thread(*waiter));
        const auto outputs = mock::outputs;
        store_pid(static_cast<i32>(peer));
        CHECK(ioctl(kernel, peer, OK_TIOCSPGRP, output) == 0);
        CHECK(waiter->state == sched::ProcessState::blocked && waiter->syscall_pending);
        CHECK(waiter->wait_registration.pending(ticket) && mock::outputs == outputs);
        const char nonce = select ? 'S' : woken ? 'W' : owing ? 'O' : audited ? 'A' : 'P';
        if (audited)
        {
            scheduler.release_wait_links(*scheduler.find(login), *waiter);
        }
        std::optional<sched::OwedWakeBatch> owed;
        sched::WaitTicket poll_ticket{};
        if (owing)
        {
            auto resolved_wait = native::poll_objects.resolve(object);
            CHECK(resolved_wait);
            poll_ticket = resolved_wait.value()->ticket;
            owed.emplace(scheduler.owed_wakes());
            owed->owe(static_cast<u8>(sched::ThreadWaitReason::console_read), resolved_wait.value()->console_epoch);
            CHECK(scheduler.wake_owed(sched::ThreadWaitReason::console_read, resolved_wait.value()->console_epoch));
        }
        native::input(nonce);
        if (audited)
        {
            // No wake reached it: still blocked, with readable input.
            CHECK(waiter->state == sched::ProcessState::blocked && waiter->syscall_pending);
            CHECK(waiter->wait_registration.pending(ticket) && mock::outputs == outputs);
        }
        else
        {
            // The console wake completes the poll through its channel entry
            // (spec 4.3); the owner's step produces the result (spec 4.4).
            CHECK(waiter->state == sched::ProcessState::runnable && waiter->syscall_pending);
            CHECK(!waiter->wait_registration.pending(ticket) && mock::outputs == outputs);
            CHECK(waiter->wait_registration.completion() == sched::WaitCompletion::ready);
        }

        struct ActiveThread
        {
            Pid pid{};
            sched::ThreadId tid{};
            bool active{};
        };

        std::array<ActiveThread, sched::max_processes * sched::max_threads_per_process> saved{};
        usize saved_count{};
        for (auto& process : scheduler.processes())
        {
            for (auto& thread : process.thread_records())
            {
                if (process.pid() != login || thread.tid != tid)
                {
                    CHECK(saved_count < saved.size());
                    saved[saved_count++] = {process.pid(), thread.tid, thread.native_active};
                    thread.native_active = false;
                }
            }
        }
        const auto started = native::started;
        const auto entries = mock::entries;
        native::started = true;
        const auto audit_ready = smp::check_total(smp::KernelCheck::poll_audit_ready);
        if (audited)
        {
            // Every 4th audit (each 256th CPU 0 step) probes the parked poll.
            // Its probed pick finds the readiness although no signal
            // interrupts the wait, counts it once and completes the poll.
            usize passes = 0;
            if (owing)
            {
                // Two probed picks find the readiness while the wake is owed:
                // both defer, the poll stays parked and nothing is counted.
                const auto probes = smp::evidence_total(&smp::EvidenceCpu::probes);
                for (; passes <= 12 * 256 && smp::evidence_total(&smp::EvidenceCpu::probes) < probes + 2; ++passes)
                {
                    static_cast<void>(native::step(kernel));
                }
                CHECK(smp::evidence_total(&smp::EvidenceCpu::probes) >= probes + 2);
                const auto* parked = scheduler.find_thread(login, tid);
                CHECK(parked);
                CHECK(parked->syscall_pending && parked->state == sched::ProcessState::blocked);
                CHECK(parked->wait_registration.pending(ticket));
                CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == audit_ready);
                // Round 4: the producer's wake arrives (its entry was dropped,
                // so it completes the ticket directly), then its mark settles.
                if (woken)
                {
                    CHECK(
                        scheduler.complete_wait(poll_ticket, sched::WaitCompletion::ready, sched::WakeSource::thread)
                    );
                }
                owed.reset();
                CHECK(scheduler.owed_wakes().outstanding() == 0);
            }
            for (; passes <= 16 * 256 && scheduler.find_thread(login, tid)->syscall_pending; ++passes)
            {
                static_cast<void>(native::step(kernel));
            }
            CHECK(passes > 1 && smp::check_total(smp::KernelCheck::poll_audit_ready) == audit_ready + (woken ? 0 : 1));
        }
        else
        {
            CHECK(native::step(kernel));
            CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == audit_ready);
        }
        CHECK(native::runtime_status() && mock::entries == entries + 1);
        waiter = scheduler.find_thread(login, tid);
        CHECK(waiter);
        CHECK(!waiter->syscall_pending && !waiter->wait_registration.pending(ticket));
        CHECK(waiter->wait_registration.completion() == sched::WaitCompletion::ready);
        CHECK(waiter->native_frame.registers[0] == 1);
        CHECK(!native::poll_objects.resolve(object));
        CHECK(native::poll_objects.accounting().live_objects == live_objects);
        CHECK(scheduler.open_description(description)->references == references);
        if (select)
        {
            std::array<u64, 3> observed{};
            for (usize index = 0; index < observed.size(); ++index)
            {
                std::memcpy(&observed[index], mock::memory.data() + 160 + index * 16, sizeof(u64));
            }
            CHECK(observed[0] == 1 && observed[1] == 0 && observed[2] == 0);
        }
        else
        {
            ok_pollfd observed{};
            std::memcpy(&observed, mock::memory.data() + 160, sizeof(observed));
            // A background member sees readiness (no POLLERR); its read is checked.
            CHECK(observed.fd == 0 && observed.events == OK_POLLIN && observed.revents == OK_POLLIN);
        }
        CHECK(native::retire_native_thread(*waiter));
        waiter->native_frame = original_frame;
        for (usize index = 0; index < saved_count; ++index)
        {
            auto* thread = scheduler.find_thread(saved[index].pid, saved[index].tid);
            CHECK(thread);
            thread->native_active = saved[index].active;
        }
        native::started = started;
        CHECK(call(kernel, login, N::read, {0, output, 1}) == -5);
        CHECK(call(kernel, peer, N::read, {0, output, 1}) == 1 && mock::memory[128] == static_cast<std::byte>(nonce));
        CHECK(invoke(kernel, peer, N::read, {0, output, 1}) == std::pair(i64{-11}, false));
        store_pid(static_cast<i32>(login));
        CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
        // A reader already blocked keeps its wait across a foreground change
        // (Linux checks at entry) and takes the next input.
        const auto& blocked = scheduler.find(peer)->leader();
        CHECK(
            blocked.state == sched::ProcessState::blocked
            && blocked.wait_reason == sched::ThreadWaitReason::console_read
        );
        native::input('k');
        CHECK(
            invoke(kernel, peer, N::read, {0, output, 1}) == std::pair(i64{1}, true)
            && mock::memory[128] == std::byte{'k'}
        );
    }
}

void foreground_group_lifetime(Kernel& kernel, Pid login)
{
    auto& scheduler = kernel.scheduler();
    const auto leader = fork(kernel, login);
    CHECK(call(kernel, login, N::setpgid, {leader, leader}) == 0);
    const auto member = fork(kernel, leader);
    store_pid(static_cast<i32>(leader));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    native::input('r');
    CHECK(scheduler.exit_process(leader, 0));
    CHECK(scheduler.find(leader)->state() == sched::ProcessState::zombie);
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(leader));
    CHECK(scheduler.console_authorized(login) && scheduler.console_authorized(member));
    CHECK(call(kernel, member, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'r'});
    CHECK(scheduler.reap_process(leader) && !scheduler.find(leader));
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(leader));
    native::input('s');
    CHECK(call(kernel, member, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'s'});
    CHECK(scheduler.exit_process(member, 0));
    // A retained zombie still names the group; reaping its final member removes
    // membership, but never silently replaces the stored foreground PGID.
    store_pid(static_cast<i32>(leader));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    native::input('t');
    CHECK(call(kernel, login, N::read, {0, output, 1}) == -5);
    CHECK(scheduler.reap_process(member) && !scheduler.find(member));
    CHECK(scheduler.console_authorized(login));
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(leader));
    store_pid(static_cast<i32>(leader));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == -3);
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(leader));
    CHECK(call(kernel, login, N::read, {0, output, 1}) == -5);
    store_pid(static_cast<i32>(login));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    CHECK(call(kernel, login, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'t'});
}

void lifecycle(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    const auto init = scheduler.create_init_process(context);
    CHECK(init && init.value() == 1);
    const auto login = fork(kernel, 1);
    const auto epoch = call(kernel, 1, N::console_claim, {login});
    CHECK(epoch > 0);
    CHECK(ioctl(kernel, login, ~u64{0}, hw::user_end, 99) == -9);
    CHECK(ioctl(kernel, login, ~u64{0}, hw::user_end) == -25);
    CHECK(ioctl(kernel, login, OK_TIOCGSID, output) == -25);
    // TIOCSCTTY needs a session leader whatever its argument (no -95 any more).
    CHECK(ioctl(kernel, login, OK_TIOCSCTTY, 1) == -1);
    CHECK(ioctl(kernel, login, OK_TIOCSCTTY) == -1);
    native::runtime_kernel = &kernel;
    native::input('p');
    CHECK(call(kernel, login, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'p'});
    CHECK(call(kernel, login, N::setsid) == static_cast<i64>(login));
    CHECK(ioctl(kernel, login, OK_TIOCSCTTY, 0, 1) == -1); // stdout is not readable.
    CHECK(ioctl(kernel, login, OK_TIOCSCTTY, 1) == 0);     // Forced on an unowned console.
    CHECK(ioctl(kernel, login, OK_TIOCSCTTY) == 0);        // Already the controlling terminal.
    mock::memory.fill(std::byte{0xa5});
    CHECK(ioctl(kernel, login, OK_TIOCGSID, output) == 0 && loaded_pid() == static_cast<i32>(login));
    CHECK(mock::memory[127] == std::byte{0xa5} && mock::memory[132] == std::byte{0xa5});
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(login));
    activate(kernel, login);
    const auto duplicate = kernel.posix().duplicate(0);
    CHECK(duplicate);
    CHECK(ioctl(kernel, login, OK_TIOCGSID, output, duplicate.value()) == 0);
    const auto pipe = kernel.posix().pipe();
    CHECK(pipe);
    CHECK(ioctl(kernel, login, OK_TIOCGSID, output, pipe.value()[0]) == -25);
    const auto peer = fork(kernel, login);
    // Like an interactive shell, the login shell ignores the job-control
    // stops; the peer keeps SIG_DFL (forked before).
    for (const u32 signal : {u32{OK_SIGTTIN}, u32{OK_SIGTTOU}, u32{OK_SIGTSTP}})
    {
        disposition(kernel, login, signal, OK_SIG_IGN);
    }
    CHECK(call(kernel, login, N::setpgid, {peer, peer}) == 0);
    native::input('a');
    // A background read (tty.md section 9.6): the SIG_DFL peer stops with its
    // group and parks; a continue re-runs the check; under SIG_IGN it is EIO.
    CHECK(invoke(kernel, peer, N::read, {0, output, 1}) == std::pair(i64{-11}, false));
    stopped_by(kernel, login, peer, OK_SIGTTIN);
    cont(kernel, peer);
    CHECK(invoke(kernel, peer, N::read, {0, output, 1}) == std::pair(i64{-11}, false));
    stopped_by(kernel, login, peer, OK_SIGTTIN);
    cont(kernel, peer);
    disposition(kernel, peer, OK_SIGTTIN, OK_SIG_IGN);
    CHECK(call(kernel, peer, N::read, {0, output, 1}) == -5);
    CHECK(call(kernel, login, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'a'});
    for (const auto& [target, error] : std::array<std::pair<i32, i64>, 4>{{{-1, -22}, {0, -3}, {999999, -3}, {1, -1}}})
    {
        store_pid(target);
        CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == error);
        CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(login));
    }
    store_pid(static_cast<i32>(peer));
    mock::forbidden = output;
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == -14);
    mock::forbidden = 0;
    CHECK(ioctl(kernel, login, OK_TIOCGPGRP, output) == 0 && loaded_pid() == static_cast<i32>(login));
    // A background TIOCSPGRP gets SIGTTOU (the SIG_DFL peer stops); under
    // SIG_IGN it goes ahead.
    store_pid(static_cast<i32>(peer));
    CHECK(invoke(kernel, peer, N::ioctl, {0, OK_TIOCSPGRP, output}) == std::pair(i64{-11}, false));
    stopped_by(kernel, login, peer, OK_SIGTTOU);
    cont(kernel, peer);
    disposition(kernel, peer, OK_SIGTTOU, OK_SIG_IGN);
    CHECK(invoke(kernel, login, N::read, {0, output, 1}) == std::pair(i64{-11}, false));
    store_pid(static_cast<i32>(peer));
    CHECK(ioctl(kernel, peer, OK_TIOCSPGRP, output) == 0);
    CHECK(scheduler.console_authorized(login) && scheduler.console_authorized(peer));
    // The login shell's blocked read keeps its wait (Linux checks at entry and
    // never re-checks a sleeping reader) and takes the next input.
    const auto& reader = scheduler.find(login)->leader();
    CHECK(reader.state == sched::ProcessState::blocked && reader.wait_reason == sched::ThreadWaitReason::console_read);
    native::input('b');
    CHECK(scheduler.console_authorized(peer)); // Ingress never revokes a background shell.
    CHECK(
        invoke(kernel, login, N::read, {0, output, 1}) == std::pair(i64{1}, true) && mock::memory[128] == std::byte{'b'}
    );
    native::input('c');
    CHECK(call(kernel, peer, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'c'});
    // Readiness has no foreground-based POLLERR; the background read is
    // checked (EIO: the login shell ignores SIGTTIN).
    native::input('d');
    activate(kernel, login);
    bool done = true;
    const std::array<ok_pollfd, 1> fds{{{0, OK_POLLIN, 0}}};
    CHECK(native::begin_poll(kernel, login, {output + 32, fds, 0, false, false}, done) == 1 && done);
    ok_pollfd observed{};
    std::memcpy(&observed, mock::memory.data() + 160, sizeof(observed));
    CHECK(observed.revents == OK_POLLIN);
    CHECK(call(kernel, login, N::read, {0, output, 1}) == -5);
    CHECK(call(kernel, peer, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'d'});
    const std::array<native::PipeVector, 2> iov{{{output, 1}, {output + 8, 1}}};
    std::memcpy(mock::memory.data() + 512, iov.data(), sizeof(iov));
    CHECK(invoke(kernel, peer, N::readv, {0, vectors, 2}) == std::pair(i64{-11}, false));
    store_pid(static_cast<i32>(login));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    CHECK(scheduler.find(peer)->leader().wait_reason == sched::ThreadWaitReason::console_read);
    native::input('e');
    CHECK(
        invoke(kernel, peer, N::readv, {0, vectors, 2}) == std::pair(i64{1}, true)
        && mock::memory[128] == std::byte{'e'}
    );
    // A new background readv is checked (EIO under SIG_IGN).
    CHECK(invoke(kernel, peer, N::readv, {0, vectors, 2}) == std::pair(i64{-5}, true));
    // A member of the login shell's own group: init, the group's only outside
    // parent, is in another session, so the group is orphaned. EIO without a
    // signal, and ENOTTY for TIOCSPGRP.
    const auto orphan = fork(kernel, login);
    for (const u32 signal : {u32{OK_SIGTTIN}, u32{OK_SIGTTOU}})
    {
        disposition(kernel, orphan, signal, OK_SIG_DFL);
    }
    CHECK(scheduler.process_group_orphaned(login));
    store_pid(static_cast<i32>(peer));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    native::input('o');
    CHECK(call(kernel, orphan, N::read, {0, output, 1}) == -5);
    store_pid(static_cast<i32>(orphan));
    CHECK(ioctl(kernel, orphan, OK_TIOCSPGRP, output) == -25);
    CHECK(!scheduler.find(orphan)->job_control().stopped);
    CHECK(call(kernel, peer, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'o'});
    store_pid(static_cast<i32>(login));
    CHECK(ioctl(kernel, login, OK_TIOCSPGRP, output) == 0);
    CHECK(scheduler.exit_process(orphan, 0) && scheduler.reap_process(orphan));
    // A lease member in another session is not job-controlled: it reads.
    const auto detached = fork(kernel, login);
    CHECK(call(kernel, detached, N::setsid) == static_cast<i64>(detached));
    CHECK(scheduler.console_authorized(detached));
    native::input('f');
    CHECK(call(kernel, detached, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'f'});
    CHECK(ioctl(kernel, detached, OK_TIOCGSID, output) == -25);
    CHECK(ioctl(kernel, detached, OK_TIOCSCTTY) == -1);
    CHECK(ioctl(kernel, detached, OK_TIOCSCTTY, 1) == -1); // Forced on an owned console: no capabilities.
    CHECK(scheduler.console_authorized(login));
    // Same-session ordinary users may hand foreground authority back to the shell.
    scheduler.find(peer)->set_credentials(
        {.uid = 1000, .gid = 1000, .euid = 1000, .egid = 1000, .suid = 1000, .sgid = 1000}
    );
    store_pid(static_cast<i32>(peer));
    CHECK(ioctl(kernel, peer, OK_TIOCSPGRP, output) == 0);
    store_pid(static_cast<i32>(login));
    CHECK(ioctl(kernel, peer, OK_TIOCSPGRP, output) == 0);
    linux_profile<lu::Profile::i386>(kernel, login, peer);
    linux_profile<lu::Profile::x86_64>(kernel, login, peer);
    linux_profile<lu::Profile::aarch64>(kernel, login, peer);
    linux_profile<lu::Profile::arm32>(kernel, login, peer);
    linux_profile<lu::Profile::rv64>(kernel, login, peer);
    linux_profile<lu::Profile::rv32>(kernel, login, peer);
    linux_profile<lu::Profile::loongarch64>(kernel, login, peer);
    linux_profile<lu::Profile::mips>(kernel, login, peer);
    linux_profile<lu::Profile::mips64>(kernel, login, peer);
    linux_profile<lu::Profile::ppc>(kernel, login, peer);
    terminal_rows(kernel, login, peer);
    readiness_handoff(kernel, login, peer);
    foreground_group_lifetime(kernel, login);
    CHECK(call(kernel, 1, N::console_revoke, {static_cast<uptr>(epoch)}) == 0);
    // The revoke hangs the console up: SIGHUP then SIGCONT to its session leader.
    const auto& console = scheduler.console_terminal();
    CHECK(
        console.outbox_count == 2 && console.outbox[0].target == login
        && console.outbox[0].signal == tty::TerminalSignal::hup && console.outbox[1].signal == tty::TerminalSignal::cont
        && !console.outbox[1].group
    );
    CHECK(call(kernel, login, N::read, {0, output, 1}) == -13);
    CHECK(ioctl(kernel, login, OK_TIOCGSID, output) == -25);
    CHECK(!console.outbox_count && native::private_signal_find(login)->deferred_fatal == OK_SIGHUP);
    const auto next = fork(kernel, 1);
    CHECK(call(kernel, 1, N::console_claim, {next}) > epoch);
    CHECK(call(kernel, next, N::setsid) == static_cast<i64>(next));
    CHECK(ioctl(kernel, next, OK_TIOCSCTTY) == 0);
    native::input('n');
    CHECK(call(kernel, login, N::read, {0, output, 1}) == -13);
    CHECK(call(kernel, next, N::read, {0, output, 1}) == 1 && mock::memory[128] == std::byte{'n'});
    CHECK(scheduler.exit_process(next, 0));
    CHECK(!scheduler.console_authorized(next));
    native::runtime_kernel = nullptr;
}
} // namespace

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    lifecycle(kernel);
    CHECK(native::poll_objects.accounting().live_objects == 0);
    std::printf(
        "NATIVE_CONSOLE_CONTROL_RUNTIME_PASS native_calls=%zu linux_calls=%zu profiles=10 hosted=1 guest=0\n",
        checks,
        profile_calls
    );
}
