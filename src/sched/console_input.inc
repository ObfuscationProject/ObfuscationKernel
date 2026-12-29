ProcessControlBlock *SchedulerState::console_caller()
{
    auto *process = find(current_pid());
    auto *thread = current_thread();
    if (!process || !thread || thread->owner != process->pid() || !thread->native_active ||
        thread->state != ProcessState::running || process->state() != ProcessState::running ||
        process->execution() != ProcessExecution::user_process)
        return nullptr;
    return process;
}

// Claim, revoke and retirement start a fresh console terminal (Linux
// tty_init_termios on the first open after the last close).
void SchedulerState::reset_console_terminal()
{
    console_terminal_.reset(tty::console_compat_termios(), tty::console_window());
}

Result<u32> SchedulerState::claim_console(ProcessId target)
{
    auto *caller = console_caller();
    if (!caller || !console_input_.manager(caller->pid()))
        return Status::denied("console claim requires the running boot init");
    auto *child = find(target);
    if (!child || child->parent_pid() != caller->pid() || child->console_epoch_
        || child->execution() != ProcessExecution::user_process || child->departed() || !child->children().empty())
    {
        return Status::denied("console claim requires a new direct user child");
    }
    if (child->live_count() != 1)
    {
        return Status::denied("console claim requires one live child thread");
    }
    const TtyLock::Guard tty(tty_lock_);
    auto issued = console_input_.claim(caller->pid(), target);
    if (issued)
    {
        child->console_epoch_ = issued.value();
        reset_console_terminal();
    }
    return issued;
}

Status SchedulerState::revoke_console(u32 expected_epoch)
{
    auto *caller = console_caller();
    if (!caller) return Status::denied("console revoke requires a running user owner");
    // The console channel's wake (lost authority), owed from the revoke
    // until cancel_console_epoch woke it (spec 4.10).
    OwedWakeBatch owed{owed_wakes_};
    const auto status = [&] {
        const TtyLock::Guard tty(tty_lock_);
        auto revoked = console_input_.revoke(caller->pid(), expected_epoch);
        if (revoked) owed.owe(static_cast<u8>(ThreadWaitReason::console_read), expected_epoch);
        return revoked;
    }();
    if (status)
    {
        hangup_console(expected_epoch);
        cancel_console_epoch(expected_epoch);
    }
    return status;
}

Status SchedulerState::flush_console(u32 expected_epoch)
{
    auto *caller = console_caller();
    if (!caller) return Status::denied("console flush requires a running user owner");
    const TtyLock::Guard tty(tty_lock_);
    auto status = console_input_.flush(caller->pid(), caller->console_epoch_, expected_epoch);
    // A cooked line typed before the prompt must not survive the flush.
    if (status) console_terminal_.ldisc.flush_input();
    return status;
}

bool SchedulerState::console_authorized(ProcessId pid, u32 expected_epoch) const
{
    const auto live = [](const ProcessControlBlock* process)
    {
        return process && process->execution() == ProcessExecution::user_process && !process->departed()
               && process->live_count();
    };
    const auto *process = find(pid);
    return live(process) && live(find(console_input_.leader())) &&
        console_input_.authorized(pid, process->console_epoch_, expected_epoch);
}

// The console treats VTIME as 0 (docs/modules/tty.md section 14, item 7).
tty::Termios SchedulerState::console_read_termios() const
{
    auto termios = console_terminal_.termios;
    termios[tty::Cc::time] = 0;
    return termios;
}

bool SchedulerState::console_readable(ProcessId pid, u32 expected_epoch) const
{
    if (!console_read_authority(pid, expected_epoch).ok()) return false;
    const TtyLock::Guard tty(tty_lock_);
    return console_terminal_.ldisc.poll_readable(console_read_termios());
}

// The read plan, not poll readability: a read below VMIN completes with
// min(VMIN, count) bytes (n_tty_read).
bool SchedulerState::console_read_ready(ProcessId pid, u32 expected_epoch, usize count) const
{
    if (!console_read_authority(pid, expected_epoch).ok()) return false;
    const TtyLock::Guard tty(tty_lock_);
    return console_terminal_.ldisc.plan_read(console_read_termios(), count, false, false).wait ==
        TerminalLdisc::ReadWait::none;
}

// Lease membership only: background readers of a controlling console are
// stopped or refused by the job-control gate before they read (section 9.6).
Status SchedulerState::console_read_authority(ProcessId pid, u32 expected_epoch) const
{
    if (!console_authorized(pid, expected_epoch))
        return Status::denied("console read has no current lease authority");
    return {};
}

Terminal *SchedulerState::terminal(TerminalRef ref)
{
    if (ref == console_terminal_ref) return &console_terminal_;
    if (!ref.valid() || !ref.index) return nullptr;
    return pty_transport_.terminal(static_cast<u16>(ref.index - 1), ref.generation);
}

const Terminal *SchedulerState::terminal(TerminalRef ref) const
{
    return const_cast<SchedulerState *>(this)->terminal(ref);
}

Terminal &SchedulerState::terminal_storage(usize index)
{
    return index ? pty_transport_.terminal_storage(static_cast<u16>(index - 1)) : console_terminal_;
}

Result<TerminalSubject> SchedulerState::terminal_subject(u16 description) const
{
    const auto *open = open_description(description);
    if (!open || !open->used) return Status::bad_descriptor("bad terminal descriptor");
    if (const auto endpoint = open->pty_endpoint)
    {
        // A master names its slave's terminal (Linux real_tty).
        const TerminalRef ref{static_cast<u16>(endpoint.slot + 1), endpoint.generation};
        return TerminalSubject{description, ref,
                               endpoint.side == private_pty::Side::master ? TerminalSide::pty_master
                                                                          : TerminalSide::pty_slave};
    }
    if (!open->console && !open->input_console)
        return Status::not_terminal("descriptor is not a terminal description");
    return TerminalSubject{description, console_terminal_ref, TerminalSide::console};
}

std::optional<TerminalRef> SchedulerState::controlling_terminal(const ProcessControlBlock &process) const
{
    if (process.ctty_detached_ || !process.session_id()) return std::nullopt;
    // Every terminal's session under tty (WP7a: free terminal calls and
    // opens ask without the kernel lock).
    std::optional<TtyLock::Guard> tty;
    if (!tty_lock_.owned_by_current_cpu()) tty.emplace(tty_lock_);
    if (console_terminal_.session == process.session_id() && console_terminal_.console_epoch &&
        console_terminal_.console_epoch == console_input_.epoch() && console_input_.active())
        return console_terminal_ref;
    for (u16 slot = 0; slot < private_pty::RawPtyTable<>::pair_capacity; ++slot)
    {
        const TerminalRef ref{static_cast<u16>(slot + 1), pty_transport_.live_generation(slot)};
        if (const auto *candidate = terminal(ref); candidate && candidate->session == process.session_id()) return ref;
    }
    return std::nullopt;
}

TerminalJobFacts SchedulerState::terminal_job_facts(ProcessId pid, TerminalRef ref) const
{
    // setpgid changes the caller's group under the task table.
    const TtyLock::Guard tty(tty_lock_);
    const TableHold table{task_table_};
    const auto* process = find(pid);
    const auto *target = terminal(ref);
    if (!process || !target) return {};
    const auto ctty = controlling_terminal(*process);
    TerminalJobFacts facts{};
    facts.tostop = (target->termios.lflag & tty::lflag::tostop) != 0;
    facts.is_ctty = ctty && *ctty == ref;
    facts.has_foreground = target->foreground != 0;
    facts.pgrp = process->process_group_id();
    facts.in_foreground = facts.has_foreground && facts.pgrp == target->foreground;
    return facts;
}

// TIOCSCTTY (Linux tiocsctty without capabilities): the argument matters only
// for a terminal owned by another session, which is refused either way.
Status SchedulerState::acquire_terminal(TerminalRef ref, ProcessControlBlock &caller, bool readable, AcquireMode mode)
{
    auto *target = terminal(ref);
    if (!target) return Status::not_terminal("terminal is not available");
    const auto ctty = controlling_terminal(caller);
    const bool leader = caller.session_id() == caller.pid();
    if (leader && ctty && *ctty == ref) return {};
    if (!leader || ctty) return Status::permission("only a session leader without a terminal may acquire one");
    const bool owned = ref == console_terminal_ref
        ? console_terminal_.console_epoch && console_terminal_.console_epoch == console_input_.epoch()
        : target->session != 0;
    if (owned) return Status::permission("terminal already belongs to another session");
    if (!readable && mode == AcquireMode::ioctl) return Status::permission("terminal acquisition needs a readable descriptor");
    {
        PtyNotification notice;
        const TtyLock::Guard tty(tty_lock_);
        if (ref == console_terminal_ref)
        {
            if (console_input_.leader() != caller.pid())
                return Status::permission("only the console lease leader may acquire it");
            target->console_epoch = console_input_.epoch();
        }
        revoke_pty(ref, notice);
        target->session = caller.session_id();
        target->foreground = caller.process_group_id();
        // Linux __proc_set_tty drops tty_old_pgrp.
        caller.hangup_old_foreground_ = 0;
        caller.hangup_terminal_ = 0;
    }
    wake_waiters(ThreadWaitReason::job_control, job_control_key(ref));
    return {};
}

// The terminal no longer belongs to a session; callers parked by job control
// re-run their check.
void SchedulerState::clear_association(TerminalRef ref, Terminal& target, PtyNotification& notice)
{
    revoke_pty(ref, notice);
    target.session = target.foreground = 0;
    target.console_epoch = 0;
    wake_waiters(ThreadWaitReason::job_control, job_control_key(ref));
}

// Linux disassociate_ctty(1): a session leader's exit sends SIGHUP to its
// terminal's foreground group (no SIGCONT) and clears the association. The
// console gets no vhangup (section 14, item 7). A leader whose terminal was
// hung up before sends SIGHUP then SIGCONT to the foreground group of that
// hangup (tty_old_pgrp), through the hung-up terminal's outbox.
void SchedulerState::hangup_exiting_leader(ProcessControlBlock &process)
{
    if (process.session_id() != process.pid()) return;
    PtyNotification notice;
    const TtyLock::Guard tty(tty_lock_);
    const auto ctty = controlling_terminal(process);
    auto* target = ctty ? terminal(*ctty) : nullptr;
    const auto old = std::exchange(process.hangup_old_foreground_, ProcessId{});
    if (!target)
    {
        auto &storage = terminal_storage(process.hangup_terminal_);
        static_cast<void>(storage.owe(old, tty::TerminalSignal::hup, true));
        static_cast<void>(storage.owe(old, tty::TerminalSignal::cont, true));
        return;
    }
    static_cast<void>(target->owe(target->foreground, tty::TerminalSignal::hup, true));
    clear_association(*ctty, *target, notice);
}

// Linux tty_signal_session_leader: the leader of a hung-up session keeps its
// terminal's foreground group (tty_old_pgrp) for its exit.
// The hangup record is terminal state: written and read under tty. The
// leader is another process, so it is pinned while its record changes
// (WP7a: a free close reaches here).
void SchedulerState::remember_hangup(ProcessId leader, ProcessId foreground, u16 terminal)
{
    smp::check_held(tty_lock_, "SchedulerState::remember_hangup");
    if (!leader || !foreground) return;
    const auto pinned = pin(leader);
    auto *process = pinned.get();
    if (!process) return;
    const TaskGuard task{*pinned.slot()};
    if (process->session_id() != leader || process->state() == ProcessState::zombie ||
        process->state() == ProcessState::exited) return;
    process->hangup_old_foreground_ = foreground;
    process->hangup_terminal_ = terminal;
}

// Lease revoke or retirement hangs the console up: SIGHUP then SIGCONT to the
// session leader of its association through the outbox, then a fresh terminal.
void SchedulerState::hangup_console(u32 epoch)
{
    {
        const TtyLock::Guard tty(tty_lock_);
        auto &console = console_terminal_;
        if (console.session && console.console_epoch && console.console_epoch == epoch)
        {
            static_cast<void>(console.owe(console.session, tty::TerminalSignal::hup, false));
            static_cast<void>(console.owe(console.session, tty::TerminalSignal::cont, false));
            remember_hangup(console.session, console.foreground, 0);
        }
        reset_console_terminal();
    }
    wake_waiters(ThreadWaitReason::job_control, job_control_key(console_terminal_ref));
}

// Association checks touch no user memory and precede every copy-in. A
// caller outside the console lease may only read the attributes and window.
Status SchedulerState::terminal_check(const TerminalSubject &subject, ConsoleControlOperation operation)
{
    using Op = ConsoleControlOperation;
    // Terminal fields under tty (WP7a); terminal_control checks again inside
    // its own hold.
    std::optional<TtyLock::Guard> tty;
    if (!tty_lock_.owned_by_current_cpu()) tty.emplace(tty_lock_);
    if (subject.terminal != console_terminal_ref) return pty_terminal_check(subject, operation);
    switch (operation)
    {
    case Op::get_pty_number: case Op::set_pty_lock: case Op::count:
        return Status::not_terminal("terminal request is not available on the console");
    default:
        break;
    }
    if (operation == Op::get_attributes || operation == Op::get_window) return {};
    auto *caller = console_caller();
    if (!caller || !console_authorized(caller->pid(), caller->console_epoch_))
        return Status::not_terminal("caller has no current console association");
    if (operation == Op::get_session || operation == Op::get_foreground || operation == Op::detach)
        if (const auto ctty = controlling_terminal(*caller); !ctty || *ctty != console_terminal_ref)
            return Status::not_terminal("console is not the caller's controlling terminal");
    return {};
}

// PTY descriptors (docs/modules/tty.md sections 4, 5 and 8). A hung-up ptmx
// slave refuses everything with EIO but TIOCSPGRP (ENOTTY), as Linux
// hung_up_tty_ioctl. A master is never a controlling terminal (deviation 10);
// TIOCGPTN and TIOCSPTLCK need a ptmx master (raw masters are not in /dev/pts).
Status SchedulerState::pty_terminal_check(const TerminalSubject &subject, ConsoleControlOperation operation)
{
    using Op = ConsoleControlOperation;
    const auto *target = terminal(subject.terminal);
    const auto *open = open_description(subject.description);
    if (!target || !open || !open->pty_endpoint) return Status::not_terminal("terminal is not available");
    const bool master = subject.side == TerminalSide::pty_master;
    if (!master && target->hung_up)
        return operation == Op::set_foreground ? Status::not_terminal("terminal was hung up")
                                               : Status::io_error("terminal was hung up");
    switch (operation)
    {
    case Op::count:
        return Status::not_terminal("terminal request is not available");
    case Op::acquire: case Op::detach:
        if (master) return Status::not_terminal("a PTY master is not a controlling terminal");
        break;
    case Op::get_pty_number: case Op::set_pty_lock:
        if (const auto index = pty_transport_.index(open->pty_endpoint); !index) return index.status();
        return {};
    default:
        break;
    }
    const bool owner_check = !master && (operation == Op::get_session || operation == Op::get_foreground ||
                                         operation == Op::detach);
    const bool needs_caller = operation == Op::acquire || operation == Op::set_foreground || owner_check;
    auto *caller = console_caller();
    if (needs_caller && !caller) return Status::not_terminal("terminal request has no running caller");
    if (owner_check)
        if (const auto ctty = controlling_terminal(*caller); !ctty || *ctty != subject.terminal)
            return Status::not_terminal("terminal is not the caller's controlling terminal");
    if (operation == Op::get_session && !target->session) return Status::not_terminal("terminal has no session");
    // v1 raw-pair contract (OS native_pty_transport.c): a raw master whose slave
    // has no session answers TIOCGPGRP with ENOTTY; Linux would report 0.
    if (master && operation == Op::get_foreground && !target->session && !pty_transport_.index(open->pty_endpoint))
        return Status::not_terminal("raw PTY slave has no session");
    return {};
}

void SchedulerState::terminal_changed(TerminalRef ref)
{
    // Linux n_tty_set_termios and flushes wake readers and writers unconditionally.
    if (ref == console_terminal_ref)
        wake_waiters(ThreadWaitReason::console_read, console_input_.epoch());
    else
        wake_pty({static_cast<u16>(ref.index - 1), ref.generation, private_pty::Side::slave},
                 private_pty::wake_slave_read | private_pty::wake_slave_write | private_pty::wake_master_write);
}

Result<TerminalReply> SchedulerState::terminal_control(const TerminalSubject &subject, const TerminalRequest &request)
{
    using Op = ConsoleControlOperation;
    if (auto status = terminal_check(subject, request.operation); !status) return status;
    auto *target = terminal(subject.terminal);
    if (!target) return Status::not_terminal("terminal is not available");
    auto &tty = *target;
    const bool console = subject.terminal == console_terminal_ref;
    const auto *open = open_description(subject.description);
    const auto endpoint = open ? open->pty_endpoint : private_pty::Handle{};
    TerminalReply reply{};
    if (request.operation == Op::acquire)
    {
        auto *caller = console_caller();
        if (auto status = acquire_terminal(subject.terminal, *caller, open && open->readable, AcquireMode::ioctl); !status)
            return status;
        return reply;
    }
    if (request.operation == Op::set_pty_lock) // One path with the scheduler API: the PTY table and /dev/pts stay in step.
    {
        if (auto status = set_pty_lock(subject.description, request.scalar != 0); !status) return status;
        return reply;
    }
    PtyNotification notice;
    OwedWakeBatch owed{owed_wakes_};
    std::optional<TtyLock::Guard> guard{std::in_place, tty_lock_};
    const auto set_attributes = [&] {
        const auto old = tty.termios;
        // Another way of reading is another question to the user.
        if ((old.lflag ^ request.termios.lflag) & (tty::lflag::icanon | tty::lflag::echo))
        {
            revoke_pty(subject.terminal, notice);
        }
        tty.termios = request.termios;
        tty.residue = request.residue;
        // Like n_tty_set_termios, wake readers and writers on every change:
        // readers re-plan (the console under console_read_termios(), which the
        // ldisc's readability ignores) and re-block when still unmet.
        static_cast<void>(tty.ldisc.set_termios(old, request.termios));
        // Epoll announcements take ofd_table below tty.
        if (console)
        {
            owed.owe(static_cast<u8>(ThreadWaitReason::console_read), console_input_.epoch());
        }
        else
        {
            owe_pty(
                owed,
                endpoint,
                private_pty::wake_slave_read | private_pty::wake_slave_write | private_pty::wake_master_write
            );
        }
        guard.reset();
        terminal_changed(subject.terminal);
    };
    switch (request.operation)
    {
    case Op::get_attributes:
        reply.termios = tty.termios;
        reply.residue = tty.residue;
        return reply;
    case Op::get_window:
        reply.window = tty.window;
        return reply;
    case Op::get_session:
        reply.value = static_cast<i64>(tty.session);
        return reply;
    case Op::get_foreground:
        reply.value = static_cast<i64>(tty.foreground);
        return reply;
    case Op::set_foreground:
    {
        // Linux tiocspgrp order: EINVAL, ENOTTY, ESRCH, EPERM.
        const auto value = request.scalar;
        if (value < 0) return Status::invalid_argument("foreground group is negative");
        auto *caller = console_caller();
        if (const auto ctty = controlling_terminal(*caller); !ctty || *ctty != subject.terminal)
            return Status::not_terminal("terminal is not the caller's controlling terminal");
        bool group = false, same_session = false;
        // Retained zombie membership reserves a PGID until normal reap.
        for (const auto &member : process_range())
            if (member.process_group_id() == static_cast<ProcessId>(value))
            {
                group = true;
                same_session |= member.session_id() == tty.session;
            }
        // Linux also accepts a live PID without a PGID of its own.
        if (!group && value && caller->resources().personality == UserPersonality::linux)
            if (const auto *member = find(static_cast<ProcessId>(value)))
            {
                group = true;
                same_session = member->session_id() == tty.session;
            }
        if (!value || !group) return Status::no_process("foreground group does not exist");
        if (!same_session) return Status::permission("foreground group belongs to another session");
        // Background callers were gated before the copy-in (SIGTTOU). Blocked
        // readers keep their wait (Linux checks at entry); parked ones re-check.
        if (tty.foreground != static_cast<ProcessId>(value))
        {
            revoke_pty(subject.terminal, notice);
        }
        tty.foreground = static_cast<ProcessId>(value);
        wake_waiters(ThreadWaitReason::job_control, job_control_key(subject.terminal));
        return reply;
    }
    case Op::detach:
    {
        // TIOCNOTTY: the session leader hangs up the foreground group (Linux
        // disassociate_ctty(0)); another member only drops its own terminal.
        auto *caller = console_caller();
        if (caller->session_id() == caller->pid())
        {
            static_cast<void>(tty.owe(tty.foreground, tty::TerminalSignal::hup, true));
            static_cast<void>(tty.owe(tty.foreground, tty::TerminalSignal::cont, true));
            clear_association(subject.terminal, tty, notice);
        }
        else
            caller->ctty_detached_ = true;
        return reply;
    }
    case Op::set_flush:
        tty.ldisc.flush_input();
        set_attributes();
        return reply;
    case Op::set_now:
    case Op::set_drain: // Terminal output is never held back for the drain to wait on.
        set_attributes();
        return reply;
    case Op::drain_break:
        return reply;
    case Op::flow:
    {
        if (request.scalar < 0 || request.scalar > 3) return Status::invalid_argument("TCXONC action");
        if (console) return Status::not_terminal("console has no flow-controlled transport");
        const auto change = pty_transport_.flow(endpoint, request.scalar);
        if (!change) return change.status();
        owe_pty(owed, endpoint, change.value().wakes);
        guard.reset();
        wake_pty(endpoint, change.value().wakes);
        return reply;
    }
    case Op::flush:
    {
        if (request.scalar < 0 || request.scalar > 2) return Status::invalid_argument("TCFLSH queue selector");
        const bool input = request.scalar != static_cast<i32>(tty::FlushQueue::output);
        const bool output = request.scalar != static_cast<i32>(tty::FlushQueue::input);
        if (console)
        {
            if (input) tty.ldisc.flush_input();
            return reply;
        }
        const auto flushed = pty_transport_.flush(endpoint, input, output);
        if (!flushed)
        {
            return flushed.status();
        }
        owe_pty(owed, endpoint, flushed.value().wakes);
        guard.reset();
        wake_pty(endpoint, flushed.value().wakes);
        return reply;
    }
    case Op::set_window:
        if (!(tty.window == request.window))
        {
            tty.window = request.window;
            static_cast<void>(tty.owe(tty.foreground, tty::TerminalSignal::winch, true));
        }
        return reply;
    case Op::input_pending:
    {
        if (console)
        {
            reply.value = static_cast<i64>(tty.ldisc.inq(tty.termios));
            return reply;
        }
        const auto pending = pty_transport_.input_pending(endpoint);
        if (!pending) return pending.status();
        reply.value = static_cast<i64>(pending.value());
        return reply;
    }
    case Op::get_pty_number:
    {
        const auto index = pty_transport_.index(endpoint);
        if (!index) return index.status();
        reply.value = index.value();
        return reply;
    }
    default:
        return Status::not_terminal("terminal request is not available");
    }
}

Result<TerminalLdisc::ReadPlan> SchedulerState::prepare_console_read(ProcessId pid, u32 expected_epoch, usize count,
                                                                     bool nonblocking)
{
    const auto *caller = console_caller();
    if (!caller || caller->pid() != pid)
        return Status::denied("console read has no current lease authority");
    if (auto status = console_read_authority(pid, expected_epoch); !status) return status;
    // prepare and preview under the tty lock, the copy-out without it, the
    // commit under it again with the plan's revision (spec 4.13).
    const TtyLock::Guard tty(tty_lock_);
    const auto plan = console_terminal_.ldisc.plan_read(console_read_termios(), count, nonblocking, false);
    using Wait = TerminalLdisc::ReadWait;
    if (plan.wait == Wait::would_block) return Status::would_block("console input is not ready");
    if (plan.wait != Wait::none) return Status::would_block("console read waits for input");
    return plan;
}

usize SchedulerState::preview_console_read(const TerminalLdisc::ReadPlan &plan, std::span<std::byte> output,
                                           usize offset) const
{
    const TtyLock::Guard tty(tty_lock_);
    return console_terminal_.ldisc.preview(plan, output, offset);
}

Status SchedulerState::commit_console_read(const TerminalLdisc::ReadPlan &plan)
{
    const TtyLock::Guard tty(tty_lock_);
    return console_terminal_.ldisc.consume(plan) ? Status{} : Status::busy("console input changed during the read");
}

Result<usize> SchedulerState::stage_console_read(ProcessId pid, u32 expected_epoch, usize count, bool nonblocking,
                                                 std::span<std::byte> staged)
{
    const auto *caller = console_caller();
    if (!caller || caller->pid() != pid)
        return Status::denied("console read has no current lease authority");
    if (auto status = console_read_authority(pid, expected_epoch); !status) return status;
    const TtyLock::Guard tty(tty_lock_);
    auto &ldisc = console_terminal_.ldisc;
    const auto plan = ldisc.plan_read(console_read_termios(), count, nonblocking, false);
    using Wait = TerminalLdisc::ReadWait;
    if (plan.wait == Wait::would_block) return Status::would_block("console input is not ready");
    if (plan.wait != Wait::none) return Status::would_block("console read waits for input");
    if (plan.copy > staged.size() || ldisc.preview(plan, staged.first(plan.copy)) != plan.copy)
        return Status::fault("console read plan exceeds its staging");
    if (!ldisc.consume(plan)) return Status::fault("console input changed inside one tty hold");
    return plan.copy;
}

TerminalLdisc::Input SchedulerState::console_input(char value, WakeSource source)
{
    if (console_input_.active() && !console_authorized(console_input_.leader(), console_input_.epoch()))
        abort_console_input();
    OwedWakeBatch owed{owed_wakes_};
    std::optional<TtyLock::Guard> tty{std::in_place, tty_lock_};
    if (!console_input_.admit()) return {};
    auto &console = console_terminal_;
    const std::array<std::byte, 1> bytes{static_cast<std::byte>(value)};
    // A full read buffer drops the byte (a UART overrun); there is no writer to hold back.
    auto input = console.ldisc.receive(console.termios, bytes, console.outbox_room(), true);
    constexpr std::array<tty::TerminalSignal, 3> isig{tty::TerminalSignal::interrupt, tty::TerminalSignal::quit,
                                                      tty::TerminalSignal::suspend};
    for (usize index = 0; index < input.signal_count; ++index)
        for (const auto signal : isig)
            if (input.signals[index] == signal) static_cast<void>(console.owe(console.foreground, signal, true));
    // Non-canonical readers wake on any buffered data (Linux __receive_buf):
    // their plan needs min(VMIN, count) bytes with VTIME taken as 0.
    const bool raw_data = !(console.termios.lflag & tty::lflag::icanon) && input.consumed && console.ldisc.buffered();
    if (input.became_readable || raw_data)
    {
        const auto epoch = console_input_.epoch();
        owed.owe(static_cast<u8>(ThreadWaitReason::console_read), epoch);
        tty.reset();
        wake_waiters(ThreadWaitReason::console_read, epoch, source);
    }
    return input;
}

void SchedulerState::cancel_console_epoch(u32 epoch)
{
    for (auto &process : process_range())
        for (auto &thread : process.thread_records())
        {
            const auto wait = wait_snapshot(process, thread);
            if (wait.active && wait.state == ProcessState::blocked && wait.reason == ThreadWaitReason::console_read
                && wait.key == epoch)
            {
                static_cast<void>(complete_wait(wait.ticket, WaitCompletion::cancelled));
            }
        }
    // Polls watching the console channel see the lost authority (POLLHUP).
    wake_waiters(ThreadWaitReason::console_read, epoch);
}

void SchedulerState::retire_console_process(ProcessId pid)
{
    u32 epoch{};
    OwedWakeBatch owed{owed_wakes_};
    const bool retired = [&] {
        const TtyLock::Guard tty(tty_lock_);
        epoch = console_input_.epoch();
        const bool done = console_input_.retire(pid);
        if (done) owed.owe(static_cast<u8>(ThreadWaitReason::console_read), epoch);
        return done;
    }();
    if (retired)
    {
        hangup_console(epoch);
        cancel_console_epoch(epoch);
    }
}

void SchedulerState::abort_console_input()
{
    retire_console_process(console_input_.leader());
}

Status SchedulerState::shutdown_console_status() const
{
    const TtyLock::Guard tty(tty_lock_);
    return console_input_.active() || console_terminal_.ldisc.buffered()
        ? Status::busy("shutdown retains a console input lease or buffered input") : Status{};
}
