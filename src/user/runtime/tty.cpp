// Terminals in the runtime: console ingress with echo, console output through
// OPOST, prepared console reads (a Linux one binds its wait for signals),
// terminal ioctls for the native personality, the job-control
// gate of every terminal call (SIGTTIN, SIGTTOU, TOSTOP; docs/modules/tty.md
// section 9.6), and the signal outboxes of the console and every PTY slave.
// The scheduler owns the terminal objects; this unit moves their bytes to the
// serial port and turns queued terminal signals into kernel-originated signals.
#include "ok/fs/terminal_node.hpp"
#include "ok/sched/child_exit.hpp"
#include "ok/sched/console_input_profile.hpp"
#include "ok/smp/gate.hpp"
#include "ok/user/native_job_control_profile.hpp"
#include "ok/user/native_pty_profile.hpp"
#include "ok/user/native_tty_profile.hpp"
#include "private.hpp"

#include <optional>

namespace ok::user::native
{
inline namespace runtime_detail
{
// The exported SDK markers (docs/modules/tty.md section 13) against the code
// they describe; the OS consumer pins the marker text line for line.
static_assert(
    native_sessions_module_abi == kernel_module_abi_version
    && native_console_control_module_abi == kernel_module_abi_version
    && native_group_signal_module_abi == kernel_module_abi_version && native_pty_module_abi == kernel_module_abi_version
    && native_tty_module_abi == kernel_module_abi_version && native_job_control_module_abi == kernel_module_abi_version
);
static_assert(
    native_sessions_version == OK_NATIVE_SESSIONS_VERSION
    && native_console_control_version == OK_NATIVE_CONSOLE_CONTROL_VERSION
    && native_tty_version == OK_NATIVE_TTY_VERSION && native_job_control_version == OK_NATIVE_JOB_CONTROL_VERSION
);
static_assert(
    native_sessions_process_capacity == sched::max_processes
    && native_group_signal_process_capacity == sched::max_processes
    && native_job_control_process_capacity == sched::max_processes
    && native_job_control_owed_kernel_records == sched::max_processes
);
static_assert(
    native_console_control_pid_bytes == 4 && native_sessions_controlling_tty == 1
    && native_group_signal_controlling_tty == 1 && native_console_control_pty == 1
    && native_console_control_termios == 1 && native_console_control_stop_continue == 1
    && native_console_control_job_control == 1 && native_console_control_background_eio == 0
    && native_console_control_force_steal == 0 && native_console_control_smp == 0
);
static_assert(native_sessions_pty == 1 && native_sessions_job_control == 1);
static_assert(
    native_group_signal_profile
    == "bootcpu-signed32-current-negative-pgid-probe-all-signals-stop-continue-orphan-hupcont-same-session-cont-"
       "partial-v3"
);
static_assert(
    native_group_signal_current_group == 1 && native_group_signal_negative_group == 1 && native_group_signal_probe == 1
    && native_group_signal_term == OK_SIGTERM && native_group_signal_kill == OK_SIGKILL
    && native_group_signal_deferred_fatal == 1 && native_group_signal_partial_success == 1
    && native_group_signal_broadcast == 0 && native_group_signal_stop_continue == 1
    && native_group_signal_job_control == 1
);
static_assert(
    sched::native_console_input_profile == "pid1-issued-epoch-fork-exec-leader-revoke-ntty-compat-default-v2"
);
static_assert(
    native_pty_pair_capacity == sched::private_pty::RawPtyTable<>::pair_capacity
    && native_pty_queue_capacity == sched::private_pty::RawPtyTable<>::queue_capacity
    && native_pty_canonical_capacity == sched::TerminalLdisc::read_capacity
    && native_pty_echo_capacity == sched::private_pty::pty_echo_capacity && native_pty_termios == 1
    && native_pty_devpts == 1 && native_pty_smp == 0
);
static_assert(
    native_tty_terminal_capacity == sched::SchedulerState::terminal_count && native_tty_pts_capacity == fs::pts_capacity
    && native_tty_pts_capacity == OK_PTS_CAPACITY && native_tty_pts_capacity == native_pty_pair_capacity
    && native_tty_pts_major == fs::pts_major && native_tty_pts_major == OK_PTS_MAJOR
    && native_tty_read_capacity == sched::TerminalLdisc::read_capacity
    && native_tty_echo_capacity == sched::TerminalLdisc::echo_capacity
    && native_tty_master_queue_capacity == native_pty_queue_capacity
    && native_tty_signal_outbox_capacity == sched::terminal_outbox_capacity
    && native_tty_native_termios_bytes == tty::NativeTermiosWire<false>::termios_bytes
    && native_tty_native_nccs == tty::nccs && native_tty_winsize_bytes == tty::WindowWire<false>::bytes
    && native_tty_pts_mode == fs::pts_default_mode && native_tty_smp == 0
);
static_assert(
    native_job_control_signal_max == OK_NATIVE_SIGNAL_MAX && native_job_control_sigaction_bytes == sizeof(ok_sigaction)
    && native_job_control_cld_stopped == static_cast<u32>(sched::ChildExitStatus::stopped(1).code())
    && native_job_control_cld_continued == static_cast<u32>(sched::ChildExitStatus::continued(1).code())
    && native_job_control_native_handlers == 0 && native_job_control_native_masks == 0 && native_job_control_smp == 0
);

namespace
{
// Bytes moved per copy: echo and output never need a buffer of the read size.
constexpr usize tty_chunk = 256;
// One console write or read call moves at most this much; a longer write is
// short, as a write to a terminal may be, and the caller writes the rest.
constexpr usize tty_console_write_limit = 64 * 1024;
constexpr usize tty_console_read_limit = sched::TerminalLdisc::read_capacity;
static_assert(native_tty_console_write_limit == tty_console_write_limit);

constinit smp::ServingGate<smp::LockRank::console_writer> console_writer{};

struct TtyEmitSink
{
    usize put(std::span<const std::byte> bytes)
    {
        emit({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        // User output is not diagnostic text: it reaches the console now,
        // even without a newline (a prompt), not at the step's end.
        flush_emit();
        return bytes.size();
    }
};

void tty_emit_echo(sched::SchedulerState& scheduler, sched::Terminal& terminal)
{
    TtyEmitSink sink;
    const sched::TtyLock::Guard tty(scheduler.tty_lock());
    static_cast<void>(terminal.ldisc.drain_echo(sink));
}

// Writes the pending echo unless a writer has the console. It never waits:
// input runs on CPU 0, whose kernel tasks a writer may depend on. Echo that
// finds the gate taken stays pending. Its holder looks here after it left:
// either that look sees the echo, or the look came first and the echo's own
// attempt, later under the same tty lock, sees the gate free.
void tty_flush_echo(sched::SchedulerState& scheduler)
{
    auto& terminal = scheduler.console_terminal();
    for (;;)
    {
        {
            const sched::TtyLock::Guard tty(scheduler.tty_lock());
            if (!terminal.ldisc.echo_pending())
            {
                return;
            }
        }
        if (!console_writer.try_enter())
        {
            return;
        }
        tty_emit_echo(scheduler, terminal);
        console_writer.leave();
    }
}

// The console held by one writer. Echo pending at the start goes out before
// the program's output (n_tty_write), echo that arrives meanwhile after it.
class ConsoleHold final
{
public:
    explicit ConsoleHold(sched::SchedulerState& scheduler)
        : scheduler_(scheduler)
    {
    }

    ~ConsoleHold()
    {
        leave();
    }

    ConsoleHold(const ConsoleHold&) = delete;
    ConsoleHold& operator=(const ConsoleHold&) = delete;

    [[nodiscard]] Status enter()
    {
        auto status = console_writer.enter();
        if (status)
        {
            held_ = true;
            tty_emit_echo(scheduler_, scheduler_.console_terminal());
        }
        return status;
    }

    void leave()
    {
        if (held_)
        {
            held_ = false;
            tty_emit_echo(scheduler_, scheduler_.console_terminal());
            console_writer.leave();
            tty_flush_echo(scheduler_);
        }
    }

private:
    sched::SchedulerState& scheduler_;
    bool held_{};
};

[[maybe_unused]] u32 tty_native_signal(tty::TerminalSignal signal)
{
    switch (signal)
    {
        case tty::TerminalSignal::hup:
            return job::native.hup;
        case tty::TerminalSignal::interrupt:
            return job::native.interrupt;
        case tty::TerminalSignal::quit:
            return job::native.quit;
        case tty::TerminalSignal::suspend:
            return job::native.tstp;
        case tty::TerminalSignal::cont:
            return job::native.cont;
        case tty::TerminalSignal::ttin:
            return job::native.ttin;
        case tty::TerminalSignal::ttou:
            return job::native.ttou;
        case tty::TerminalSignal::winch:
            return job::native.window;
    }
    return 0;
}

// Ranges of the first `limit` bytes of `vectors`; the bytes they cover.
Result<usize> tty_user_ranges(
    const hw::AddressSpace& space,
    std::span<const PipeVector> vectors,
    usize limit,
    bool write
)
{
    usize total = 0;
    for (const auto& vector : vectors)
    {
        const usize length = vector.length < limit - total ? vector.length : limit - total;
        if (!uaccess::user_range(space, vector.base, length, write))
        {
            return Status::fault();
        }
        total += length;
        if (total == limit)
        {
            break;
        }
    }
    return total;
}

// Linux job_control and n_tty_write skip a file opened through /dev/console
// (f_op->write_iter == redirected_tty_write). The boot stdio and /dev/tty
// descriptors are the console itself and are checked; ioctls always are.
bool tty_console_redirected(const sched::OpenFileDescription& description)
{
    return description.terminal_origin == fs::TerminalNodeKind::console;
}
} // namespace

TtyGate tty_check(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    TtyAccess access
)
{
    auto& scheduler = kernel.scheduler();
    // A park that ended (continue, foreground change) leaves its binding; it
    // goes before the call binds its next wait.
    if (process.resources().personality == Personality::linux)
    {
        if (const auto origin = syscall_origins.identity(process, thread); origin.capture)
        {
            syscall_origins.release_terminal(origin, thread.native_frame, true);
        }
    }
    const auto facts = scheduler.terminal_job_facts(process.pid(), ref);
    if ((access == TtyAccess::write && !facts.tostop) || !facts.is_ctty || !facts.has_foreground || facts.in_foreground)
    {
        return TtyGate::go;
    }
    // A background call sends a job-control signal or parks: signal state,
    // still under the kernel lock. A free call runs again under it (WP7a).
    if (smp::request_locked_retry())
    {
        return TtyGate::io_error;
    }
#ifdef OK_PRIVATE_POLL_MASK
    switch (private_terminal_background(
        kernel,
        process,
        thread,
        access == TtyAccess::read ? job::native.ttin : job::native.ttou
    ))
    {
        case BackgroundAccess::allowed:
            return TtyGate::go;
        case BackgroundAccess::io_error:
            return TtyGate::io_error;
        case BackgroundAccess::restart:
            break;
    }
    return TtyGate::park;
#else
    return TtyGate::io_error;
#endif
}

Status tty_park(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    i32 fd,
    bool& parked
)
{
#ifdef OK_PRIVATE_POLL_MASK
    bool complete = true;
    const auto result =
        private_job_control_park(kernel, process, thread, sched::SchedulerState::job_control_key(ref), fd, complete);
    tty_drain_outbox(kernel);
    if (!complete)
    {
        parked = true;
        return Status::would_block("terminal call parked by job control");
    }
    return result == -12 ? Status::no_memory("job-control park") : Status::invalid_argument("job-control park");
#else
    static_cast<void>(kernel);
    static_cast<void>(process);
    static_cast<void>(thread);
    static_cast<void>(ref);
    static_cast<void>(fd);
    static_cast<void>(parked);
    return Status::io_error("terminal call in the background");
#endif
}

Status tty_gate(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    TtyAccess access,
    i32 fd,
    bool& parked
)
{
    switch (tty_check(kernel, process, thread, ref, access))
    {
        case TtyGate::go:
            return {};
        case TtyGate::io_error:
            tty_drain_outbox(kernel);
            return Status::io_error("terminal call in the background");
        case TtyGate::park:
            break;
    }
    return tty_park(kernel, process, thread, ref, fd, parked);
}

bool tty_drain_outbox(Kernel& kernel)
{
    // A free caller drains after dropping its gates and description pin.
    if (smp::in_kernel_free() || !sched::terminal_outbox_pending.load(std::memory_order_acquire))
    {
        return false;
    }
#ifdef OK_SERVICE_POINT
    OK_SERVICE_POINT(tty);
#endif
    auto& scheduler = kernel.scheduler();
    static_assert(sched::SchedulerState::terminal_count <= 32);
    // Keep the mark through publication. A racing return must join the
    // drain even if the last entry has already been taken.
    const SignalHold signal_hold;
    u32 ready{};
    {
        const sched::TtyLock::Guard tty(scheduler.tty_lock());
        for (usize i = 0; i < sched::SchedulerState::terminal_count; ++i)
        {
            if (scheduler.terminal_storage(i).outbox_count)
            {
                ready |= 1u << i;
            }
        }
        if (!ready)
        {
            sched::terminal_outbox_pending.store(false, std::memory_order_release);
            return false;
        }
    }
    bool drained = false;
    for (usize index = 0; index < sched::SchedulerState::terminal_count; ++index)
    {
        if (!(ready & (1u << index)))
        {
            continue;
        }
        auto& terminal = scheduler.terminal_storage(index);
        // The master writer's wake (outbox room), owed from the first take
        // until the wake below returned (spec 4.10).
        const auto writer_key = sched::SchedulerState::pty_wait_key(
            {static_cast<u16>(index ? index - 1 : 0), 1, sched::private_pty::Side::master}
        );
        sched::OwedWakeBatch owed{scheduler.owed_wakes()};
        bool owing = false;
        // An entry is taken under tty and sent after it: a send may run exit
        // and stop paths that release descriptions (lower ranks).
        const auto take = [&]() -> std::optional<sched::TerminalOutboxEntry>
        {
            const sched::TtyLock::Guard tty(scheduler.tty_lock());
            if (!terminal.outbox_count)
            {
                return std::nullopt;
            }
            if (index && !owing)
            {
                owed.owe(static_cast<u8>(sched::ThreadWaitReason::pty_write), writer_key);
                owing = true;
            }
            return terminal.take_outbox();
        };
        auto entry = take();
        if (!entry)
        {
            continue;
        }
        drained = true;
#ifdef OK_PRIVATE_POLL_MASK
        // Each send may run exit and stop paths that queue again; stay bounded.
        for (usize sent = 0; entry && sent < 4 * sched::terminal_outbox_capacity; ++sent)
        {
            const auto signal = tty_native_signal(entry->signal);
            if (entry->group)
            {
                static_cast<void>(send_kernel_group_signal(kernel, entry->target, signal));
            }
            else
            {
                static_cast<void>(send_kernel_process_signal(kernel, entry->target, signal));
            }
            if (sent + 1 < 4 * sched::terminal_outbox_capacity)
            {
                entry = take();
            }
        }
#else
        while (entry)
        {
            entry = take();
        }
#endif
        // A master writer stopped at a full outbox (ISIG budget) may go on.
        if (index)
        {
            scheduler.wake_waiters(sched::ThreadWaitReason::pty_write, writer_key);
        }
    }
    {
        const sched::TtyLock::Guard tty(scheduler.tty_lock());
        for (usize i = 0; i < sched::SchedulerState::terminal_count; ++i)
        {
            if (scheduler.terminal_storage(i).outbox_count)
            {
                return drained;
            }
        }
        sched::terminal_outbox_pending.store(false, std::memory_order_release);
    }
    return drained;
}

void tty_console_input(Kernel& kernel, char value, sched::WakeSource source)
{
    static_cast<void>(kernel.scheduler().console_input(value, source));
    tty_flush_echo(kernel.scheduler());
    tty_drain_outbox(kernel);
}

i64 tty_console_write(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& caller,
    const sched::OpenFileDescription& description,
    std::span<const PipeVector> vectors,
    i32 fd,
    bool& complete
)
{
    auto& space = process.resources().native_space;
    const auto total = tty_user_ranges(space, vectors, tty_console_write_limit, false);
    if (!total)
    {
        return -14;
    }
    // n_tty_write under TOSTOP checks the writer at the start of the call.
    bool parked = false;
    if (!tty_console_redirected(description))
    {
        if (auto status = tty_gate(kernel, process, caller, sched::console_terminal_ref, TtyAccess::write, fd, parked);
            !status)
        {
            if (parked)
            {
                complete = false;
            }
            return error(status);
        }
    }
    auto& scheduler = kernel.scheduler();
    auto& terminal = scheduler.console_terminal();
    // Keep vector and copy boundaries invisible to other writers.
    ConsoleHold console(scheduler);
    if (auto status = console.enter(); !status)
    {
        return error(status);
    }
    std::array<std::byte, tty_chunk> input{};
    std::array<std::byte, 2 * tty_chunk> output{};
    usize written = 0;
    for (const auto& vector : vectors)
    {
        for (usize position = 0; position < vector.length && written < total.value();)
        {
            const usize remaining =
                total.value() - written < vector.length - position ? total.value() - written : vector.length - position;
            const usize count = remaining < input.size() ? remaining : input.size();
            // The range check made the pages present, so this copy only fails
            // when one changed since. Resolving it may wait for a module or
            // for mm: that happens without the gate, and other output may
            // then come between the parts of this write.
            if (!hw::copy_from_user(space, input.data(), vector.base + position, count))
            {
                console.leave();
                if (!uaccess::copy_from_user(space, input.data(), vector.base + position, count))
                {
                    return written ? static_cast<i64>(written) : i64{-14};
                }
                if (auto status = console.enter(); !status)
                {
                    return written ? static_cast<i64>(written) : error(status);
                }
            }
            std::span<const std::byte> pending{input.data(), count};
            // Output processing (column state) under tty, after the copy-in.
            const sched::TtyLock::Guard tty(scheduler.tty_lock());
            while (!pending.empty())
            {
                // A whole expansion (at most 8 bytes, XTABS) always fits the output chunk.
                const auto moved = terminal.ldisc.process_output(terminal.termios, pending, output);
                emit({reinterpret_cast<const char*>(output.data()), moved.produced});
                pending = pending.subspan(moved.consumed);
            }
            // User output reaches the console now (TtyEmitSink::put).
            flush_emit();
            position += count;
            written += count;
        }
    }
    return static_cast<i64>(written);
}

i64 tty_console_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& caller,
    const sched::OpenFileDescription& description,
    std::span<const PipeVector> vectors,
    bool& complete,
    const std::array<uptr, 6>& arguments,
    bool vectored
)
{
    if (!description.readable)
    {
        return -9;
    }
    auto& space = process.resources().native_space;
    // Linux n_tty_read runs its job check before copy_to_iter: only a range
    // that wraps faults first, the mappings are checked after the gate.
    for (const auto& vector : vectors)
    {
        if (vector.base > ~uptr{0} - vector.length)
        {
            return -14;
        }
    }
    auto& scheduler = kernel.scheduler();
    const auto generation = scheduler.wait_snapshot(process, caller).continue_generation;
    // The job check runs at the first entry and again when a continue ended
    // the wait (Linux restarts the read after the stop interrupted it).
    if (!tty_console_redirected(description) && (!caller.console_wait_epoch || caller.terminal_gate_mark != generation))
    {
        bool parked = false;
        if (auto status = tty_gate(
                kernel,
                process,
                caller,
                sched::console_terminal_ref,
                TtyAccess::read,
                static_cast<i32>(arguments[0]),
                parked
            );
            !status)
        {
            if (parked)
            {
                complete = false;
            }
            return error(status);
        }
    }
    const auto total = tty_user_ranges(space, vectors, tty_console_read_limit, true);
    if (!total)
    {
        return -14;
    }
    const auto epoch = caller.console_wait_epoch ? caller.console_wait_epoch : process.console_epoch();
    const bool nonblocking = description.flags & posix::o_NONBLOCK;
    // No input to read (yet): EAGAIN, or the console-read wait.
    const auto unready = [&](const Status& status) -> i64
    {
        if (status.code() != StatusCode::would_block || nonblocking)
        {
            return error(status);
        }
        caller.console_wait_epoch = epoch;
        caller.terminal_gate_mark = generation;
        auto ticket = register_terminal_wait(scheduler, sched::ThreadWaitReason::console_read, epoch);
        if (!ticket)
        {
            caller.console_wait_epoch = 0;
            return error(ticket.status());
        }
        // A Linux read binds each wait of its re-dispatched call, so a caught
        // signal can interrupt or restart it (terminal signal family).
        if (process.resources().personality == Personality::linux)
        {
            if (const auto origin = syscall_origins.identity(process, caller); origin.capture)
            {
                const SyscallOrigins::ConsoleReadBinding binding{
                    ticket.value(),
                    static_cast<i32>(arguments[0]),
                    arguments[1],
                    arguments[2],
                    epoch,
                    vectored,
                    total.value()
                };
                if (!syscall_origins.bind_console_read(origin, caller.native_frame, binding))
                {
                    syscall_origins.revoke(caller);
                }
            }
        }
        complete = false;
        return -11;
    };
    // prepare (tty lock), copy-out (no lock), commit (tty lock, revision): a
    // commit another reader or new input overtook is prepared again (spec
    // 4.13). The last attempt stages and consumes in one hold, so a steady
    // input stream cannot starve the read; its destination is checked again
    // first, so a bad buffer fails EFAULT with the input kept (WP7a). Only a
    // sibling thread unmapping it before the copy-out still loses the bytes,
    // as Linux's tty_read does through its kernel buffer.
    for (usize attempt = 0;; ++attempt)
    {
        if (attempt + 1 == sched::SchedulerState::pty_read_attempts)
        {
            if (!tty_user_ranges(space, vectors, total.value(), true))
            {
                return -14;
            }
            std::array<std::byte, tty_console_read_limit> staged{};
            const auto size = scheduler.stage_console_read(process.pid(), epoch, total.value(), nonblocking, staged);
            if (!size)
            {
                return unready(size.status());
            }
            usize offset = 0;
            for (const auto& vector : vectors)
            {
                if (offset == size.value())
                {
                    break;
                }
                const usize count = vector.length < size.value() - offset ? vector.length : size.value() - offset;
                if (!uaccess::copy_to_user(space, vector.base, staged.data() + offset, count))
                {
                    return -14;
                }
                offset += count;
            }
            return static_cast<i64>(size.value());
        }
        const auto plan = scheduler.prepare_console_read(process.pid(), epoch, total.value(), nonblocking);
        if (!plan)
        {
            return unready(plan.status());
        }
        // Copy out first and consume only after every copy worked: EFAULT keeps the input.
        std::array<std::byte, tty_chunk> chunk{};
        usize offset = 0;
        for (const auto& vector : vectors)
        {
            for (usize position = 0; position < vector.length && offset < plan.value().copy;)
            {
                const auto count = scheduler.preview_console_read(
                    plan.value(),
                    std::span<std::byte>{
                        chunk.data(),
                        vector.length - position < chunk.size() ? vector.length - position : chunk.size()
                    },
                    offset
                );
                if (!uaccess::copy_to_user(space, vector.base + position, chunk.data(), count))
                {
                    return -14;
                }
                position += count;
                offset += count;
            }
        }
        if (auto status = scheduler.commit_console_read(plan.value()); !status)
        {
            // Overtaken (busy): prepared again; the last attempt cannot be.
            if (status.code() == StatusCode::busy)
            {
                continue;
            }
            return error(status);
        }
        return static_cast<i64>(plan.value().copy);
    }
}

i64 tty_terminal_control(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool& complete
)
{
    auto& space = process.resources().native_space;
    using Codec = console_control::NativeTerminalCodec<std::endian::native == std::endian::big>;
    const auto fd = static_cast<i32>(a[0]);
    bool parked = false;
    const auto result = console_control::dispatch<Codec>(
        fd,
        console_control::native_operation(a[1]),
        a[2],
        [&](i32 descriptor) { return kernel.posix().terminal_descriptor(descriptor); },
        [&](const sched::TerminalSubject& subject, sched::ConsoleControlOperation operation)
        {
            if (auto status = kernel.posix().terminal_check(subject, operation); !status)
            {
                return status;
            }
            return terminal_request_gate(kernel, process.pid(), subject, operation, fd, parked);
        },
        [&](u64 address, std::span<u8> bytes)
        { return uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), bytes.size()); },
        [&](const sched::TerminalSubject& subject, const sched::TerminalRequest& request)
        { return kernel.posix().terminal_control(subject, request); },
        [&](u64 address, usize bytes) { return uaccess::user_range(space, static_cast<uptr>(address), bytes, true); },
        [&](u64 address, std::span<const u8> bytes)
        { return uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), bytes.size()); }
    );
    tty_drain_outbox(kernel);
    if (parked)
    {
        complete = false;
    }
    return result;
}
} // namespace runtime_detail

// Linux tty_check_change callers: set_termios (TCSETS, TCSETSW, TCSETSF) and
// tiocspgrp check the slave a master names (real_tty); TCSBRK, TCXONC and TCFLSH check
// the descriptor's own terminal, so a master's are never checked.
Status terminal_request_gate(
    Kernel& kernel,
    sched::ProcessId pid,
    const sched::TerminalSubject& subject,
    sched::ConsoleControlOperation operation,
    i32 fd,
    bool& parked
)
{
    using Op = sched::ConsoleControlOperation;
    // Requests that change or report a session's terminal association
    // (TIOCSCTTY, TIOCNOTTY, TIOCSPGRP, TIOCGSID, TIOCGPGRP) read and write
    // other processes' lineage, still under the kernel lock: a free call runs
    // again under it before anything changed (WP7a).
    if ((operation == Op::acquire || operation == Op::detach || operation == Op::set_foreground
         || operation == Op::get_session || operation == Op::get_foreground)
        && smp::request_locked_retry())
    {
        return Status::busy("terminal association request runs under the kernel lock");
    }
    const bool checked = operation == Op::set_now || operation == Op::set_drain || operation == Op::set_flush
                         || operation == Op::set_foreground
                         || (subject.side != sched::TerminalSide::pty_master
                             && (operation == Op::drain_break || operation == Op::flow || operation == Op::flush));
    auto* process = kernel.scheduler().find(pid);
    auto* thread = kernel.scheduler().current_thread();
    if (!checked || !process || !thread || thread->owner != pid)
    {
        return {};
    }
    auto status = tty_gate(kernel, *process, *thread, subject.terminal, TtyAccess::change, fd, parked);
    // Linux tiocspgrp turns the gate's EIO into ENOTTY.
    if (!status && !parked && status.code() == StatusCode::io_error && operation == Op::set_foreground)
    {
        return Status::not_terminal("background group cannot take the terminal");
    }
    return status;
}

void terminal_request_done(Kernel& kernel)
{
    tty_drain_outbox(kernel);
}
} // namespace ok::user::native
