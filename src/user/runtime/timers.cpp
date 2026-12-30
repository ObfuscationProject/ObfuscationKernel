// Linux personality interval timers: ITIMER_REAL (setitimer, getitimer, alarm)
// and the timer_create family. Housekeeping queues expiry signals and
// the consuming CPU rearms an interval timer at dequeue.
#include "ok/abi/linux_timer.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/time/interval_timer.hpp"
#include "private.hpp"
#include "timer_owner.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
namespace
{
using TimerCodec = lu::TimerCodec<private_signal_profile>;
using TimerActions = SignalActionCodec<private_signal_profile>;
using TimerState = time::IntervalTimer::State;
constexpr i32 timer_code = sched::PendingSignalInfo::timer_code(TimerActions::max_signal);
constexpr u32 alarm_signal = 14;
constexpr i32 clock_realtime = 0, clock_monotonic = 1;
constexpr u64 timer_second = 1000000000;
// POSIX timers per process; Linux bounds them only by memory.
constexpr usize posix_timers_per_process = 8;

struct PosixTimer
{
    bool used{};
    bool delivered{}; // A one-shot can be disarmed with a queued record.
    i32 id{};
    linux_bootstrap::CpuClock cpu{};
    bool projected{};      // An armed local CPU timer has notified its runners.
    bool realtime_clock{}; // Created on CLOCK_REALTIME.
    bool realtime{};       // Armed TIMER_ABSTIME on CLOCK_REALTIME: expiry is wall-clock time.
    u32 signal{};
    sched::ThreadId thread{}; // SIGEV_THREAD_ID target; zero is process-directed.
    u64 value{};
    bool owed{};    // Expired, its signal not queued yet.
    bool replay{};  // The owed expiry's CONT/stop side effects already ran.
    bool parked{};  // Signalled while its signal is ignored: queued again once unignored.
    bool stalled{}; // Its target thread is gone; nothing will dequeue the signal.
    time::IntervalTimer timer{};
};

struct CpuTimer
{
    time::IntervalTimer timer{};
    bool owed{};

    bool active() const
    {
        return owed || timer.state() != TimerState::disarmed;
    }
};

constexpr u64 no_budget = ~u64{0};

struct CpuLimit
{
    u64 soft{no_budget}, hard{no_budget};
    bool owed{};

    u64 next() const
    {
        return soft < hard ? soft : hard;
    }
};

struct ProcessTimers
{
    sched::ProcessId pid{};
    time::IntervalTimer real{};
    bool real_owed{};
    bool accounted{};
    u64 retry{};
    std::array<CpuTimer, 2> cpu{};
    CpuLimit limit{};
    u64 foreign_review{};
    i32 next_id{};
    std::array<PosixTimer, posix_timers_per_process> posix{};
};

constinit ProcessTable<ProcessTimers> process_timers{};
constinit PrivateTimerCounters timer_counters{};

struct alignas(64) Arms
{
    u64 count{};
};

constinit std::array<Arms, smp::max_cpus> timer_arms{};
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
}

void bind_timer_fields(sched::SchedulerState::ProcessRows& rows)
{
    process_timers.bind(rows);
}

void construct_timer_fields(uptr address)
{
    process_timers.construct(address);
}
namespace
{
#endif

// Indexed by process slot with a stored pid check; an entry made without the
// runtime kernel is found by its pid.
ProcessTimers* find_timers(sched::ProcessId pid)
{
    if (!pid)
    {
        return nullptr;
    }
    if (runtime_kernel)
    {
        if (const auto slot = runtime_kernel->scheduler().slot_of(pid))
        {
            auto& row = process_timers[*slot];
            return row.pid == pid ? &row : nullptr;
        }
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
        return nullptr;
#endif
    }
    for (auto& entry : process_timers)
    {
        if (entry.pid == pid)
        {
            return &entry;
        }
    }
    return nullptr;
}

ProcessTimers* acquire_timers(sched::ProcessId pid)
{
    if (auto* entry = find_timers(pid))
    {
        return entry;
    }
    // The process's own slot; a stale entry there belongs to a freed slot.
    if (runtime_kernel)
    {
        if (const auto slot = runtime_kernel->scheduler().slot_of(pid);
            slot && (!process_timers[*slot].pid || !runtime_kernel->scheduler().slot_of(process_timers[*slot].pid)))
        {
            process_timers[*slot] = {};
            process_timers[*slot].pid = pid;
            return &process_timers[*slot];
        }
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
        return nullptr;
#endif
    }
    for (auto& entry : process_timers)
    {
        if (!entry.pid)
        {
            entry = {};
            entry.pid = pid;
            return &entry;
        }
    }
    return nullptr;
}

PosixTimer* find_posix(ProcessTimers* timers, i32 id)
{
    if (!timers || id < 0)
    {
        return nullptr;
    }
    for (auto& timer : timers->posix)
    {
        if (timer.used && timer.id == id)
        {
            return &timer;
        }
    }
    return nullptr;
}

u64 wall_ns(time::EpochTime value)
{
    if (value.seconds < 0)
    {
        return u64{0};
    }
    const auto seconds = static_cast<u64>(value.seconds);
    return seconds >= time::timer_horizon / timer_second ? time::timer_horizon
                                                         : seconds * timer_second + value.nanoseconds;
}

Result<u64> realtime_now()
{
    const auto now = arch::realtime();
    return now ? Result<u64>{wall_ns(now.value())} : Result<u64>{now.status()};
}

Result<u64> base_now(Kernel& kernel, const PosixTimer& timer, u64 monotonic)
{
    if (timer.cpu.pid)
    {
        const auto value = timer.cpu.sample(kernel.scheduler());
        return value ? Result<u64>(*value) : Result<u64>(Status::invalid_argument("CPU clock target exited"));
    }
    return timer.realtime ? realtime_now() : Result<u64>(monotonic);
}

sched::ThreadControlBlock* timer_target(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    auto& scheduler = kernel.scheduler();
    const TaskTableLookup table{scheduler.task_table_lock()};
    auto* process = scheduler.find(pid);
    auto* thread = process ? scheduler.find_thread(pid, tid) : nullptr;
    if (!thread)
    {
        return nullptr;
    }
    const auto target = scheduler.wait_snapshot(*process, *thread);
    return target.tid == tid && target.live() ? thread : nullptr;
}

// The queue that holds a POSIX timer's record: its target thread or the process.
template <typename Visit>
bool with_queue(Kernel& kernel, sched::ProcessId pid, const PosixTimer& timer, Visit&& visit)
{
    if (timer.thread)
    {
        auto* thread = timer_target(kernel, pid, timer.thread);
        auto* queue = thread ? private_signal_queue(*thread) : nullptr;
        return queue && visit(*queue);
    }
    auto* state = private_signal_find(pid);
    return state && visit(state->shared);
}

bool record_queued(Kernel& kernel, sched::ProcessId pid, const PosixTimer& timer)
{
    return with_queue(kernel, pid, timer, [&](auto& queue) { return queue.timer_queued(timer.signal, timer.id); });
}

void discard_record(Kernel& kernel, sched::ProcessId pid, PosixTimer& timer)
{
    if (!std::exchange(timer.delivered, false))
    {
        return;
    }
    static_cast<void>(with_queue(
        kernel,
        pid,
        timer,
        [&](auto& queue)
        {
            cancel_timer_records(pid, queue, !timer.thread, timer.signal, timer.id);
            return true;
        }
    ));
}

// A SIGEV_THREAD_ID target that exited took its queued record with it.
bool target_gone(Kernel& kernel, sched::ProcessId pid, const PosixTimer& timer)
{
    if (!timer.thread)
    {
        return false;
    }
    return !timer_target(kernel, pid, timer.thread);
}

// A signalled interval timer whose record left its queue was dequeued at the
// last preview; it rearms past that time. A record discarded because its signal
// became ignored is parked instead (private_timer_discard), and one whose target
// exited is never dequeued, so Linux never rearms that timer.
void settle_posix(Kernel& kernel, sched::ProcessId pid, PosixTimer& timer)
{
    if (timer.timer.state() != TimerState::signalled || timer.owed || timer.parked || timer.stalled)
    {
        return;
    }
    if (target_gone(kernel, pid, timer))
    {
        timer.stalled = true;
        return;
    }
    if (record_queued(kernel, pid, timer))
    {
        return;
    }
    timer.delivered = false;
    timer.timer.dequeued();
    ++timer_counters.dequeued;
}

void settle_real(ProcessTimers& timers)
{
    if (timers.real.state() != TimerState::signalled || timers.real_owed)
    {
        return;
    }
    const auto* state = private_signal_find(timers.pid);
    if (state && state->shared.pending_mask().contains(alarm_signal))
    {
        return;
    }
    timers.real.dequeued();
    ++timer_counters.dequeued;
}

void service_real(Kernel& kernel, sched::ProcessControlBlock& process, ProcessTimers& timers, u64 now)
{
    auto& real = timers.real;
    settle_real(timers);
    if (real.expire(now))
    {
        timers.real_owed = true;
        ++timer_counters.expired;
    }
    if (!timers.real_owed)
    {
        if (real.state() == TimerState::signalled)
        {
            static_cast<void>(real.preview(now));
        }
        return;
    }
    // Linux it_real_fn sends SIGALRM as SI_KERNEL to the process.
    const auto sent = private_timer_signal(kernel, process, 0, {alarm_signal, 128, 0, 0});
    if (sent == PrivateTimerSend::retry)
    {
        ++timer_counters.retried;
        return;
    }
    timers.real_owed = false;
    if (sent == PrivateTimerSend::sent)
    {
        ++timer_counters.signalled;
        static_cast<void>(real.preview(now));
    }
    else if (real.state() == TimerState::signalled)
    {
        real.abandon(); // A dropped SIGALRM is never dequeued.
    }
}

void service_posix(Kernel& kernel, sched::ProcessControlBlock& process, PosixTimer& timer, u64 now)
{
    settle_posix(kernel, process.pid(), timer);
    // Linux keeps an ignored timer's signal on its ignored list, blocked or not,
    // and queues it again only once the signal is unignored.
    if (timer.parked)
    {
        if (private_signal_ignored(kernel, process.pid(), timer.signal))
        {
            return;
        }
        timer.parked = false;
        timer.owed = true;
        timer.replay = false;
    }
    if (timer.timer.expire(now))
    {
        timer.owed = true;
        timer.replay = false;
        ++timer_counters.expired;
    }
    if (!timer.owed)
    {
        // Keep the queued record's overrun current until it is dequeued.
        if (timer.timer.state() == TimerState::signalled && !timer.stalled)
        {
            const auto overrun = timer.timer.preview(now);
            static_cast<void>(with_queue(
                kernel,
                process.pid(),
                timer,
                [&](auto& queue) { return queue.refresh_timer(timer.signal, timer.id, overrun); }
            ));
        }
        return;
    }
    const sched::PendingSignalInfo
        info{timer.signal, timer_code, 0, 0, 0, timer.id, timer.timer.preview(now), timer.value};
    switch (private_timer_signal(kernel, process, timer.thread, info, timer.replay))
    {
        case PrivateTimerSend::sent:
            timer.delivered = true;
            timer.owed = false;
            ++timer_counters.signalled;
            break;
        case PrivateTimerSend::ignored:
            // Linux parks an ignored interval timer until its signal is unignored
            // (posixtimer_sig_ignore) and drops a one-shot expiry, including one
            // that init drops as SIGNAL_UNKILLABLE.
            timer.owed = false;
            if (timer.timer.state() == TimerState::signalled
                && private_signal_ignored(kernel, process.pid(), timer.signal))
            {
                timer.parked = true;
            }
            break;
        case PrivateTimerSend::departed:
            timer.owed = false;
            timer.stalled = true;
            break;
        case PrivateTimerSend::retry:
            // Generation already applied a CONT/stop; later attempts only queue.
            timer.replay = true;
            ++timer_counters.retried;
            break;
    }
}

// The signal gate serializes changes. A review is consumed once.
constinit sched::TaskBits<sched::max_processes> timer_reviews{}, wall_timers{};
constinit std::atomic<bool> review_pending{};
using IndexLock = smp::FineLock<smp::LockRank::timer_index>;
constinit IndexLock timer_index{};
constinit std::array<bool, sched::max_processes> reviewed{}, wall_member{};
constinit std::array<std::atomic<bool>, sched::max_processes> cpu_armed{}, timed_owner{};
constexpr u64 timer_retry_ns = 1'000'000;

void request_timer_review(usize index, bool requested)
{
    if (reviewed[index] == requested)
    {
        return;
    }
    reviewed[index] = requested;
    bool wake;
    {
        const IndexLock::Guard hold(timer_index);
        timer_reviews.set(index, requested);
        const auto reviews = timer_reviews.indices();
        const bool pending = reviews != reviews.end();
        wake = pending && !review_pending.load(std::memory_order_relaxed);
        review_pending.store(pending, std::memory_order_release);
    }
    if (wake && smp::current_cpu() != 0)
    {
        // CPU timers have no wall deadline to interrupt CPU 0's wait.
        smp::return_work[0].post_before_wake();
        if (sched::idle_window.interrupt())
        {
            smp::send_ipi(0, smp::ipi_kick);
        }
    }
}

u64 timers_next(ProcessTimers& timers, usize index, std::optional<u64> serviced)
{
    constexpr u64 never = sched::DeadlineHeap<sched::deadline_keys>::never;
    bool owed = timers.real_owed || timers.cpu[0].owed || timers.cpu[1].owed || timers.limit.owed;
    bool foreign = false;
    u64 next = timers.real.state() == TimerState::armed ? timers.real.expiry() : never;
    u64 wall = never;
    for (const auto& timer : timers.posix)
    {
        if (!timer.used)
        {
            continue;
        }
        owed |= timer.owed;
        if (timer.timer.state() != TimerState::armed || timer.timer.quiet())
        {
            continue;
        }
        if (timer.cpu.pid)
        {
            foreign |= timer.cpu.pid != timers.pid;
            continue;
        }
        auto& target = timer.realtime ? wall : next;
        if (timer.timer.expiry() < target)
        {
            target = timer.timer.expiry();
        }
    }
    // A foreign process cannot see this row on its own entry. As for
    // clock_nanosleep, a monotonic probe only asks for another CPU sample.
    if (foreign)
    {
        if (serviced)
        {
            timers.foreign_review = linux_bootstrap::clock_review(*serviced, 10'000'000);
        }
        if (timers.foreign_review < next)
        {
            next = timers.foreign_review;
        }
    }
    else
    {
        timers.foreign_review = 0;
    }
    if (wall_member[index] != (wall != never))
    {
        const IndexLock::Guard hold(timer_index);
        wall_member[index] = wall != never;
        wall_timers.set(index, wall != never);
    }
    if (wall != never)
    {
        if (const auto current = arch::realtime_sample(); current)
        {
            const auto epoch = wall_ns(current.value().value);
            const auto base = current.value().monotonic.nanoseconds;
            const auto delay = wall > epoch ? wall - epoch : 0;
            if (base < next && delay < next - base)
            {
                next = base + delay;
            }
        }
    }
    if (!owed)
    {
        timers.retry = 0;
    }
    else
    {
        // Other calls and earlier expirations must not postpone an owed signal.
        if (serviced && timers.retry <= *serviced)
        {
            timers.retry = *serviced < never - timer_retry_ns ? *serviced + timer_retry_ns : never;
        }
        if (timers.retry < next)
        {
            next = timers.retry;
        }
    }
    return next;
}

// Publishes the entry's next service time as its process key: the entry at
// index i is key deadline_thread_keys + i (an entry sits at its process's slot).
void schedule_timers(ProcessTimers& timers, std::optional<u64> serviced = {}, bool changed = false)
{
    if (!runtime_kernel)
    {
        return;
    }
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
    const auto slot = runtime_kernel->scheduler().slot_of(timers.pid);
    if (!slot)
    {
        return;
    }
    const auto index = *slot;
#else
    const auto index = static_cast<usize>(&timers - process_timers.data());
#endif
    auto& scheduler = runtime_kernel->scheduler();
    const auto deadline = timers_next(timers, index, serviced);
    bool cpu = timers.limit.next() != no_budget || timers.cpu[0].timer.state() == TimerState::armed
               || timers.cpu[1].timer.state() == TimerState::armed;
    for (auto& timer : timers.posix)
    {
        const bool armed = timer.cpu.pid == timers.pid && timer.used && !timer.timer.quiet()
                           && timer.timer.state() == TimerState::armed;
        changed |= armed && !timer.projected;
        timer.projected = armed;
        cpu |= armed;
    }
    cpu_armed[index].store(cpu, std::memory_order_release);
    if (changed)
    {
        // Pin after publishing to order the placement snapshot against pick.
        // This also covers a rearm at dequeue while another thread runs.
        if (auto owner = scheduler.pin(timers.pid))
        {
            scheduler.post_group_work(*owner.get());
        }
    }
    // The deadline publisher already wakes CPU 0 for an earlier head.
    scheduler.set_process_deadline(index, deadline);
    timed_owner[index].store(deadline != ~u64{0}, std::memory_order_release);
    if (!serviced && !cpu)
    {
        timers.accounted = false;
        request_timer_review(index, deadline == 0);
    }
}

void schedule_timers(sched::ProcessId pid)
{
    if (auto* timers = find_timers(pid))
    {
        schedule_timers(*timers);
    }
}

void service_limit(Kernel& kernel, sched::ProcessControlBlock& process, CpuLimit& limit, u64 total)
{
    if (limit.hard != no_budget && total >= limit.hard)
    {
        // Do not let a full queue, a blocked SIGXCPU or an earlier fatal
        // decision defer the hard limit.
        limit = {};
        if (auto* state = private_signal_find(process.pid()))
        {
            state->group_kill = true;
        }
        request_group_exit(kernel, process.pid(), {0, OK_SIGKILL});
        return;
    }
    if (limit.soft != no_budget && total >= limit.soft)
    {
        limit.owed = true;
        const auto seconds = total / timer_second;
        limit.soft = seconds < no_budget / timer_second ? (seconds + 1) * timer_second : no_budget;
    }
    if (limit.owed)
    {
        constexpr auto signal = SignalInfoCodec<private_signal_profile>::cpu_limit;
        limit.owed = private_timer_signal(kernel, process, 0, {signal, 128, 0, 0}) == PrivateTimerSend::retry;
    }
}

// One process's pass; false when the process is gone (its entry cleared).
bool service_timers(Kernel& kernel, ProcessTimers& timers, u64 now, sched::ProcessControlBlock* selected = nullptr)
{
    auto* process = selected ? selected : kernel.scheduler().find(timers.pid);
    if (!process || process->departed())
    {
        timers = {.pid = timers.pid};
        schedule_timers(timers);
        timers.pid = 0;
        return false;
    }
    const TimerOwner owner(process->process_slot());
    service_real(kernel, *process, timers, now);
    timers.accounted = false;
    if (timers.cpu[0].active() || timers.cpu[1].active() || timers.limit.next() != no_budget || timers.limit.owed)
    {
        auto& scheduler = kernel.scheduler();
        const auto total = scheduler.process_cpu_ns(*process);
        service_limit(kernel, *process, timers.limit, total);
        const auto user = timers.cpu[0].active() ? scheduler.cpu_clock_ns(timers.pid, 0, true).value_or(0) : 0;
        using Info = SignalInfoCodec<private_signal_profile>;
        for (usize i = 0; i < timers.cpu.size(); ++i)
        {
            auto& cpu = timers.cpu[i];
            if (cpu.timer.expire(i ? total : user))
            {
                ++timer_counters.expired;
                cpu.owed = true;
                // CPU intervals advance even while the standard signal is pending.
                cpu.timer.dequeued();
            }
            if (!cpu.owed)
            {
                continue;
            }
            const auto signal = i ? Info::profiling_alarm : Info::virtual_alarm;
            const auto sent = private_timer_signal(kernel, *process, 0, {signal, 128, 0, 0});
            cpu.owed = sent == PrivateTimerSend::retry;
            if (cpu.owed)
            {
                ++timer_counters.retried;
            }
            if (sent == PrivateTimerSend::sent)
            {
                ++timer_counters.signalled;
            }
        }
    }
    for (auto& timer : timers.posix)
    {
        if (!timer.used)
        {
            continue;
        }
        auto base = base_now(kernel, timer, now);
        if (!base)
        {
            if (timer.cpu.pid)
            {
                // A dead CPU clock cannot advance. Keep any queued signal.
                timer.timer.abandon();
                timer.owed = false;
            }
            continue; // A realtime timer waits for the wall clock.
        }
        service_posix(kernel, *process, timer, base.value());
    }
    schedule_timers(timers, now);
    return true;
}

i64 timer_failure(Status status)
{
    return -static_cast<i64>(syscall::ErrnoMapper::errno_for(status));
}

// timer_create writes one int timer id.
bool copy_timer_id(hw::AddressSpace& space, u64 address, i32 id)
{
    std::array<u8, 4> bytes{};
    for (usize i = 0; i < 4; ++i)
    {
        bytes[i] = static_cast<u8>(static_cast<u32>(id) >> (8 * (TimerCodec::Abi::profile.big_endian ? 3 - i : i)));
    }
    return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()).ok();
}

// The default sigevent carries the timer id as sival_int, the union's first int.
constexpr u64 default_value(i32 id)
{
    const auto value = static_cast<u64>(static_cast<u32>(id));
    return TimerCodec::Abi::profile.big_endian && TimerCodec::word == 8 ? value << 32 : value;
}

constexpr i32 next_timer_id(i32 id)
{
    return static_cast<i32>((static_cast<u32>(id) + 1u) & 0x7fffffffu);
}

i64 create_timer(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId caller,
    const std::array<u64, 6>& a
)
{
    auto& space = process.resources().native_space;
    const auto clock = static_cast<i32>(static_cast<u32>(a[0]));
    if (clock == 4 || clock == 5 || clock == 6)
    {
        return -95; // Readable RAW and COARSE clocks have no timer operations.
    }
    lu::SignalEvent event{0, static_cast<i32>(alarm_signal), lu::sigev_signal, 0};
    if (a[1])
    {
        std::array<u8, TimerCodec::sigevent_bytes> bytes{};
        if (!uaccess::copy_from_user(space, bytes.data(), a[1], bytes.size()))
        {
            return -14;
        }
        event = TimerCodec::decode_sigevent(bytes);
    }
    const auto cpu = linux_bootstrap::cpu_target(process.pid(), caller, clock);
    if (clock != clock_realtime && clock != clock_monotonic && !cpu.sample(kernel.scheduler()))
    {
        return -22;
    }
    auto* timers = acquire_timers(process.pid());
    if (!timers)
    {
        return -11;
    }
    PosixTimer* slot = nullptr;
    for (auto& timer : timers->posix)
    {
        if (!timer.used)
        {
            slot = &timer;
            break;
        }
    }
    if (!slot)
    {
        return -11;
    }
    // Linux allocates the id first; a refused sigevent still consumes it.
    i32 id = timers->next_id;
    while (find_posix(timers, id))
    {
        id = next_timer_id(id);
    }
    timers->next_id = next_timer_id(id);
    if (!a[1])
    {
        event.value = default_value(id);
    }
    sched::ThreadId target{};
    if (event.notify == lu::sigev_thread_id)
    {
        const auto* thread =
            event.thread > 0 ? timer_target(kernel, process.pid(), static_cast<u32>(event.thread)) : nullptr;
        if (!thread)
        {
            return -22;
        }
        target = thread->tid;
    }
    else if (event.notify != lu::sigev_signal && event.notify != lu::sigev_thread && event.notify != lu::sigev_none)
    {
        return -22;
    }
    if (event.notify != lu::sigev_none
        && (event.signal <= 0 || static_cast<u32>(event.signal) > TimerActions::max_signal))
    {
        return -22;
    }
    if (!copy_timer_id(space, a[2], id))
    {
        return -14;
    }
    *slot = {};
    slot->used = true;
    slot->id = id;
    slot->cpu = cpu;
    slot->realtime_clock = clock == clock_realtime;
    slot->signal = event.notify == lu::sigev_none ? 0 : static_cast<u32>(event.signal);
    slot->thread = target;
    slot->value = event.value;
    slot->timer.reset(event.notify == lu::sigev_none);
    return 0; // The id went out through the third argument.
}

i64 set_timer(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<u64, 6>& a,
    lu::TimeFormat format,
    u64 monotonic
)
{
    auto& space = process.resources().native_space;
    if (!a[2])
    {
        return -22;
    }
    const auto size = TimerCodec::itimerspec_bytes(format);
    std::array<u8, 32> bytes{};
    if (!uaccess::copy_from_user(space, bytes.data(), a[2], size))
    {
        return -14;
    }
    auto next = TimerCodec::decode_itimerspec({bytes.data(), size}, format);
    if (!next)
    {
        return -22;
    }
    auto* timer = find_posix(find_timers(process.pid()), static_cast<i32>(static_cast<u32>(a[0])));
    if (!timer)
    {
        return -22;
    }
    settle_posix(kernel, process.pid(), *timer);
    lu::TimerValue old{};
    if (a[3])
    {
        auto now = base_now(kernel, *timer, monotonic);
        if (!now)
        {
            return timer_failure(now.status());
        }
        const auto setting = timer->timer.get(now.value());
        old = {setting.interval, setting.value};
    }
    const bool absolute = (static_cast<u32>(a[1]) & 1U) != 0;
    // Relative CLOCK_REALTIME timers run on the monotonic base (common_hrtimer_arm).
    const bool realtime = timer->realtime_clock && absolute;
    auto now = timer->cpu.pid ? base_now(kernel, *timer, monotonic)
               : realtime     ? realtime_now()
                              : Result<u64>(monotonic);
    if (!now)
    {
        return timer_failure(now.status());
    }
    // A reprogrammed timer drops the signal its earlier setting queued.
    discard_record(kernel, process.pid(), *timer);
    timer->owed = false;
    timer->parked = false;
    timer->stalled = false;
    timer->projected = false;
    timer->realtime = realtime;
    timer->timer.set(now.value(), {next.value().value, next.value().interval}, absolute);
    if (next.value().value)
    {
        ++timer_arms[smp::current_cpu()].count;
    }
    if (a[3])
    {
        if (auto status = TimerCodec::encode_itimerspec({bytes.data(), size}, format, old); !status)
        {
            return timer_failure(status);
        }
        if (!uaccess::copy_to_user(space, a[3], bytes.data(), size))
        {
            return -14;
        }
    }
    return 0;
}

i64 get_timer(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<u64, 6>& a,
    lu::TimeFormat format,
    u64 monotonic
)
{
    auto* timer = find_posix(find_timers(process.pid()), static_cast<i32>(static_cast<u32>(a[0])));
    if (!timer)
    {
        return -22;
    }
    settle_posix(kernel, process.pid(), *timer);
    auto now = base_now(kernel, *timer, monotonic);
    if (!now)
    {
        return timer_failure(now.status());
    }
    const auto setting = timer->timer.get(now.value());
    const auto size = TimerCodec::itimerspec_bytes(format);
    std::array<u8, 32> bytes{};
    if (auto status = TimerCodec::encode_itimerspec({bytes.data(), size}, format, {setting.interval, setting.value});
        !status)
    {
        return timer_failure(status);
    }
    return uaccess::copy_to_user(process.resources().native_space, a[1], bytes.data(), size) ? 0 : -14;
}

i64 set_itimer(sched::ProcessControlBlock& process, const std::array<u64, 6>& a, u64 now)
{
    auto& space = process.resources().native_space;
    lu::TimerValue next{};
    std::array<u8, TimerCodec::itimerval_bytes> bytes{};
    if (a[1])
    {
        if (!uaccess::copy_from_user(space, bytes.data(), a[1], bytes.size()))
        {
            return -14;
        }
        auto decoded = TimerCodec::decode_itimerval(bytes);
        if (!decoded)
        {
            return -22;
        }
        next = decoded.value();
    }
    const u32 which = a[0];
    if (which > 2)
    {
        return -22;
    }
    auto* timers = acquire_timers(process.pid());
    if (!timers)
    {
        return -11;
    }
    if (!which)
    {
        settle_real(*timers);
    }
    auto& timer = which ? timers->cpu[which - 1].timer : timers->real;
    const auto old = timer.itimer(now);
    timer.set(now, {next.value, next.interval}, false, which != 0);
    if (which)
    {
        // A sibling may already be in an unbounded user entry.
        schedule_timers(*timers, {}, true);
    }
    if (next.value)
    {
        ++timer_arms[smp::current_cpu()].count;
    }
    if (!a[2])
    {
        return 0;
    }
    TimerCodec::encode_itimerval(bytes, {old.interval, old.value});
    return uaccess::copy_to_user(space, a[2], bytes.data(), bytes.size()) ? 0 : -14;
}

i64 get_itimer(sched::ProcessControlBlock& process, const std::array<u64, 6>& a, u64 now)
{
    const u32 which = a[0];
    if (which > 2)
    {
        return -22;
    }
    auto* timers = find_timers(process.pid());
    time::TimerSetting setting{};
    if (timers)
    {
        if (!which)
        {
            settle_real(*timers);
        }
        setting = (which ? timers->cpu[which - 1].timer : timers->real).itimer(now);
    }
    std::array<u8, TimerCodec::itimerval_bytes> bytes{};
    TimerCodec::encode_itimerval(bytes, {setting.interval, setting.value});
    return uaccess::copy_to_user(process.resources().native_space, a[1], bytes.data(), bytes.size()) ? 0 : -14;
}

// alarm_setitimer: rounds the old remainder up to whole seconds.
i64 set_alarm(sched::ProcessControlBlock& process, u64 raw, u64 now)
{
    u64 seconds = static_cast<u32>(raw);
    if (TimerCodec::word == 4 && seconds > 0x7fffffff)
    {
        seconds = 0x7fffffff;
    }
    auto* timers = acquire_timers(process.pid());
    if (!timers)
    {
        return -11;
    }
    settle_real(*timers);
    const auto old = timers->real.itimer(now);
    timers->real.set(now, {seconds * timer_second, 0}, false);
    if (seconds)
    {
        ++timer_arms[smp::current_cpu()].count;
    }
    u64 result = old.value / timer_second;
    const u64 fraction = old.value % timer_second;
    if ((!result && fraction) || fraction >= timer_second / 2)
    {
        ++result;
    }
    return static_cast<i64>(static_cast<u32>(result)); // alarm returns unsigned int.
}
} // namespace

void cpu_limit_changed(Kernel& kernel, sched::ProcessControlBlock& process)
{
    const SignalHold hold;
    // A second prlimit may have committed between the update and signal
    // admission. Publish the latest pair under the same lock as its writer.
    sched::ResourceLimit limit;
    {
        const sched::AddressSpaceGate::Hold mm(process.resources().mm);
        limit = process.resources().limits.other[0];
    }
    auto* timers = acquire_timers(process.pid());
    if (!timers)
    {
        fail_runtime(Status::fault("CPU limit lost process timer row"));
        return;
    }
    const auto ns = [](u64 seconds) { return seconds > no_budget / timer_second ? no_budget : seconds * timer_second; };
    timers->limit = {ns(limit.current), ns(limit.maximum)};
    schedule_timers(*timers, {}, true);
    auto& scheduler = kernel.scheduler();
    // Also cover prlimit on a stopped group that already exceeded the new limit.
    if (timers->limit.next() != no_budget && scheduler.process_cpu_ns(process) >= timers->limit.next())
    {
        timers->accounted = true;
        request_timer_review(process.process_slot(), true);
    }
}

bool private_timer_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    i64& result
)
{
    if (process.resources().personality != Personality::linux)
    {
        return false;
    }
    const auto call = hw::syscall(thread.native_frame);
    using Operation = lu::Operation;
    auto is = [&](Operation operation)
    {
        const auto number = TimerCodec::Abi::syscall_number(operation);
        return number && call.number == *number;
    };
    const bool settime =
        is(Operation::timer_settime) || is(Operation::timer_settime32) || is(Operation::timer_settime64);
    const bool gettime =
        is(Operation::timer_gettime) || is(Operation::timer_gettime32) || is(Operation::timer_gettime64);
    if (!settime && !gettime && !is(Operation::getitimer) && !is(Operation::setitimer) && !is(Operation::alarm)
        && !is(Operation::timer_create) && !is(Operation::timer_getoverrun) && !is(Operation::timer_delete))
    {
        return false;
    }
    std::array<u64, 6> a{};
    for (usize index = 0; index < a.size(); ++index)
    {
        a[index] = call.arguments[index];
    }
    std::optional<TimerOwner> local;
    std::optional<SignalHold> queues;
    if (!signal_gate.owned_by_current_cpu())
    {
        // Never upgrade in place. A pending signal needs the queue owner,
        // and target creation must see a stable group.
        if (runtime_kernel && !is(Operation::timer_create))
        {
            local.emplace(process.process_slot());
            const auto* row = find_timers(process.pid());
            if (row)
            {
                bool needed = row->real.state() == TimerState::signalled;
                for (const auto& timer : row->posix)
                {
                    needed |= timer.delivered || timer.timer.state() == TimerState::signalled;
                }
                if (needed)
                {
                    local.reset();
                }
            }
        }
        if (!local)
        {
            queues.emplace();
        }
    }
    auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        result = timer_failure(now.status());
        return true;
    }
    const auto format = TimerCodec::word == 8 || is(Operation::timer_settime64) || is(Operation::timer_gettime64)
                            ? lu::TimeFormat::kernel_timespec
                            : lu::TimeFormat::legacy_timespec;
    if (is(Operation::getitimer) || is(Operation::setitimer))
    {
        u64 base = now.value();
        const u32 which = a[0];
        if (which == 1 || which == 2)
        {
            base = kernel.scheduler().cpu_clock_ns(process.pid(), 0, which == 1).value_or(0);
        }
        result = is(Operation::getitimer) ? get_itimer(process, a, base) : set_itimer(process, a, base);
    }
    else if (is(Operation::alarm))
    {
        result = set_alarm(process, a[0], now.value());
    }
    else if (is(Operation::timer_create))
    {
        result = create_timer(kernel, process, thread.tid, a);
    }
    else if (settime)
    {
        result = set_timer(kernel, process, a, format, now.value());
    }
    else if (gettime)
    {
        result = get_timer(kernel, process, a, format, now.value());
    }
    else
    {
        auto* timer = find_posix(find_timers(process.pid()), static_cast<i32>(static_cast<u32>(a[0])));
        if (!timer)
        {
            result = -22;
            return true;
        }
        settle_posix(kernel, process.pid(), *timer);
        if (is(Operation::timer_getoverrun))
        {
            result = timer->timer.overrun();
        }
        else
        {
            discard_record(kernel, process.pid(), *timer);
            *timer = {};
            result = 0;
        }
    }
    // A local read cannot settle a queued signal or move a deadline.
    const bool reading = gettime || is(Operation::timer_getoverrun) || is(Operation::getitimer);
    if ((!local || !reading) && (!is(Operation::setitimer) || !static_cast<u32>(a[0])))
    {
        schedule_timers(process.pid());
    }
    return true;
}

// A selected owner can settle a due key before delivery, including on
// secondary CPUs. The global heap still wakes parked owners.
void private_timer_selected(Kernel& kernel, sched::ProcessControlBlock& process, u64 now)
{
    const auto slot = process.process_slot();
    if (!timed_owner[slot].load(std::memory_order_acquire) && !cpu_armed[slot].load(std::memory_order_acquire))
    {
        return;
    }
    auto& timers = process_timers[slot];
    auto due = [&]
    {
        return timers.pid == process.pid()
               && (timers.accounted || kernel.scheduler().deadline_of(sched::deadline_thread_keys + slot) <= now);
    };
    {
        const TimerOwner local(slot);
        if (!due())
        {
            return;
        }
    }
    // A sibling may have disarmed the timer while we changed admission.
    const SignalHold hold;
    if (due() && !kernel.scheduler().frozen(process.pid()))
    {
        static_cast<void>(service_timers(kernel, timers, now, &process));
    }
}

bool private_timer_review_pending(bool entering_user)
{
    const auto cpu = smp::current_cpu();
    const auto* current = entering_user && runtime_kernel ? runtime_kernel->scheduler().cpu_slot(cpu).process : nullptr;
    return (!cpu && review_pending.load(std::memory_order_acquire))
           || (current && private_timer_armed(current->process_slot()));
}

bool private_timer_armed(usize slot)
{
    return cpu_armed[slot].load(std::memory_order_acquire);
}

u64 private_timer_cpu_deadline(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto& current = scheduler.cpu_slot(smp::current_cpu());
    u64 next = ~u64{0};
    if (!current.thread || !current.process
        || !cpu_armed[current.process->process_slot()].load(std::memory_order_acquire))
    {
        return next;
    }
    std::optional<TimerOwner> local;
    if (!signal_gate.owned_by_current_cpu())
    {
        local.emplace(current.process->process_slot());
    }
    const auto& timers = process_timers[current.process->process_slot()];
    // Sample the origin first. The clock read below can only shorten
    // the shot. A process can consume one ns per CPU per ns of wall time.
    const auto start = scheduler.accounting_now();
    const auto width = current.process->sole_caller()
                           ? 1u
                           : static_cast<u32>(
                                 scheduler.cpu_count() < sched::max_threads_per_process ? scheduler.cpu_count()
                                                                                        : sched::max_threads_per_process
                             );
    const auto project = [&](u64 expiry, linux_bootstrap::CpuClock clock)
    {
        if (expiry == no_budget || (clock.tid && clock.tid != current.tid))
        {
            return;
        }
        if (const auto used = clock.sample(scheduler))
        {
            const auto left = expiry > *used ? expiry - *used : 0;
            const auto rate = clock.tid ? 1u : width;
            const auto delay = left / rate + (left % rate != 0);
            if (next > start && delay < next - start)
            {
                next = start + delay;
            }
        }
    };
    project(timers.limit.next(), {current.pid});
    for (usize i = 0; i < timers.cpu.size(); ++i)
    {
        const auto& timer = timers.cpu[i].timer;
        if (timer.state() == TimerState::armed)
        {
            project(timer.expiry(), {current.pid, 0, i == 0});
        }
    }
    for (const auto& timer : timers.posix)
    {
        if (timer.projected)
        {
            project(timer.timer.expiry(), timer.cpu);
        }
    }
    return next;
}

// put_prev has folded the last slice into process time. Only CPU 0 owns deferred reviews.
void private_timer_accounted(usize slot, sched::ProcessId pid)
{
    const bool immediate = smp::current_cpu() && smp::kernel_lock.owned_by_current_cpu() && runtime_kernel;
    std::optional<SignalHold> exclusive;
    std::optional<TimerOwner> local;
    if (immediate)
    {
        exclusive.emplace();
    }
    else if (!signal_gate.owned_by_current_cpu())
    {
        local.emplace(slot);
    }
    auto& timers = process_timers[slot];
    if (!cpu_armed[slot].load(std::memory_order_relaxed) || timers.pid != pid)
    {
        return;
    }
    timers.accounted = true;
    if (immediate)
    {
        if (const auto now = arch::monotonic_nanoseconds())
        {
            request_timer_review(slot, false);
            static_cast<void>(service_timers(*runtime_kernel, timers, now.value()));
            return;
        }
    }
    request_timer_review(slot, true);
}

void private_timer_unignore(sched::ProcessId pid, u32 signal)
{
    if (auto* timers = find_timers(pid))
    {
        bool changed = false;
        for (auto& timer : timers->posix)
        {
            if (timer.used && timer.parked && timer.signal == signal)
            {
                timer.parked = false;
                timer.owed = true;
                timer.replay = false;
                changed = true;
            }
        }
        if (changed)
        {
            timers->retry = 0;
            schedule_timers(*timers);
        }
    }
}

// The signal gate spans selection, frame preparation and commit. Keep the
// queue ticket intact until the consume succeeds.
void private_timer_preview(sched::ProcessId pid, sched::PendingSignalInfo& info)
{
    if (info.code != timer_code)
    {
        return;
    }
    auto* timer = find_posix(find_timers(pid), info.timer);
    if (timer && !timer->parked && timer->timer.state() == TimerState::signalled)
    {
        const auto now = timer->cpu.pid && runtime_kernel ? base_now(*runtime_kernel, *timer, 0)
                         : timer->realtime                ? realtime_now()
                                                          : arch::monotonic_nanoseconds();
        if (now)
        {
            info.overrun = timer->timer.preview(now.value());
        }
    }
}

void private_timer_dequeued(sched::ProcessId pid, const sched::PendingSignalInfo& info, bool shared)
{
    const bool alarm = shared && info.signal == alarm_signal;
    if (!alarm && info.code != timer_code)
    {
        return;
    }
    auto* timers = find_timers(pid);
    if (!timers)
    {
        return;
    }
    if (alarm && timers->real.state() == TimerState::signalled && !timers->real_owed)
    {
        if (const auto now = arch::monotonic_nanoseconds())
        {
            static_cast<void>(timers->real.preview(now.value()));
        }
        settle_real(*timers);
    }
    if (info.code == timer_code)
    {
        auto* timer = find_posix(timers, info.timer);
        if (timer)
        {
            timer->delivered = false;
        }
        if (timer && !timer->parked && timer->timer.state() == TimerState::signalled)
        {
            timer->timer.dequeued();
            ++timer_counters.dequeued;
        }
    }
    schedule_timers(*timers);
}

bool private_timer_service(Kernel& kernel, u64 now)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    bool pending = false;
    for (auto& timers : process_timers)
    {
        if (!timers.pid || !service_timers(kernel, timers, now))
        {
            continue;
        }
        pending |= timers.limit.next() != no_budget || timers.limit.owed || timers.cpu[0].active()
                   || timers.cpu[1].active() || timers.real.state() != TimerState::disarmed || timers.real_owed;
        for (const auto& timer : timers.posix)
        {
            if (timer.used)
            {
                pending |= timer.timer.state() != TimerState::disarmed || timer.owed;
            }
        }
        if (!runtime_failure)
        {
            return pending;
        }
    }
    return pending;
}

void private_timer_service_due(Kernel& kernel, u64 now, std::span<const u16> slots)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    sched::TaskBits<sched::max_processes> pending;
    if (!smp::current_cpu())
    {
        for (auto slot : timer_reviews.indices())
        {
            pending.set(slot, true);
            reviewed[slot] = false;
            timer_reviews.set(slot, false);
        }
        review_pending.store(false, std::memory_order_release);
    }
    if (const auto* current = kernel.scheduler().cpu_slot(smp::current_cpu()).process;
        current && cpu_armed[current->process_slot()].load(std::memory_order_acquire))
    {
        pending.set(current->process_slot(), true);
    }
    if (sched::idle_window.take_timer_change())
    {
        for (auto slot : wall_timers.indices())
        {
            pending.set(slot, true);
        }
    }
    for (const auto slot : slots)
    {
        if (slot < process_timers.size())
        {
            pending.set(slot, true);
        }
    }
    for (auto slot : pending.indices())
    {
        auto& timers = process_timers[slot];
        if (!timers.pid)
        {
            continue;
        }
        static_cast<void>(service_timers(kernel, timers, now));
        if (!runtime_failure)
        {
            return;
        }
    }
}

// The signal gate protects the owner and its single aggregate deadline.
Status private_timer_service_wait(Kernel& kernel, const sched::ProcessControlBlock& owner, bool timed, u64& now)
{
    const auto slot = owner.process_slot();
    auto& timers = process_timers[slot];
    constexpr u64 never = sched::DeadlineHeap<sched::deadline_keys>::never;
    const auto deadline =
        timers.pid == owner.pid() ? kernel.scheduler().deadline_of(sched::deadline_thread_keys + slot) : never;
    if (!timed && deadline == never)
    {
        return {};
    }
    // A remote expiry can be newer than the step's first clock sample.
    const auto sample = arch::monotonic_nanoseconds();
    if (!sample)
    {
        return sample.status();
    }
    now = sample.value();
    if (deadline != never && deadline <= now)
    {
        static_cast<void>(service_timers(kernel, timers, now));
        return runtime_status();
    }
    return {};
}

void private_timer_exec(sched::ProcessId pid)
{
    if (auto* timers = find_timers(pid))
    {
        for (auto& timer : timers->posix)
        {
            timer = {};
        }
        schedule_timers(*timers);
    }
}

// sigaction made `signal` ignored and is about to discard its pending records.
// Linux frees a pending SIGALRM, so an ITIMER_REAL whose SIGALRM is still
// pending stays expired (it rearms only at a dequeue; one already dequeued
// rearmed then, which settle_real catches up on first), and parks a periodic
// POSIX timer's record until the signal is unignored, then queues it again
// (posixtimer_sig_ignore/unignore), dropping a one-shot one. An owed expiry
// counts as queued: Linux queued its record at the expiry.
void private_timer_discard(Kernel& kernel, sched::ProcessId pid, u32 signal)
{
    auto* timers = find_timers(pid);
    if (!timers)
    {
        return;
    }
    if (signal == alarm_signal)
    {
        if (timers->real_owed)
        {
            timers->real_owed = false;
        }
        else
        {
            settle_real(*timers);
        }
        if (timers->real.state() == TimerState::signalled)
        {
            timers->real.abandon();
        }
    }
    for (auto& timer : timers->posix)
    {
        if (!timer.used || timer.signal != signal || timer.parked || timer.stalled)
        {
            continue;
        }
        timer.delivered = false;
        if (timer.owed)
        {
            timer.owed = false;
            timer.parked = timer.timer.state() == TimerState::signalled;
        }
        else if (timer.timer.state() == TimerState::signalled && record_queued(kernel, pid, timer))
        {
            timer.parked = true;
        }
    }
    schedule_timers(*timers);
}

// The opposite CONT/stop also flushes occurrences awaiting a queue slot.
void private_timer_discard_owed(sched::ProcessId pid, u32 signal)
{
    if (auto* timers = find_timers(pid))
    {
        for (auto& timer : timers->posix)
        {
            if (timer.used && timer.owed && timer.signal == signal)
            {
                timer.owed = timer.replay = false;
                sched::PendingSignalInfo info{signal, timer_code, 0, 0, 0, timer.id};
                private_timer_preview(pid, info);
                private_timer_dequeued(pid, info, !timer.thread);
            }
        }
    }
}

// A SIGEV_THREAD_ID target is exiting and its queue can still be read: a record
// still queued dies with it (Linux frees it and never rearms the timer), while
// one it already dequeued rearmed the timer at that dequeue.
void private_timer_thread_exit(sched::ProcessId pid, sched::ThreadId tid, const PrivateSignalQueue& queue)
{
    auto* timers = find_timers(pid);
    if (!timers)
    {
        return;
    }
    for (auto& timer : timers->posix)
    {
        if (!timer.used || timer.thread != tid || timer.timer.state() != TimerState::signalled || timer.owed
            || timer.parked || timer.stalled)
        {
            continue;
        }
        if (queue.timer_queued(timer.signal, timer.id))
        {
            timer.stalled = true;
        }
        else
        {
            timer.timer.dequeued();
            ++timer_counters.dequeued;
        }
    }
    schedule_timers(*timers);
}

void private_timer_retire(sched::ProcessId pid)
{
    if (auto* timers = find_timers(pid))
    {
        *timers = {.pid = timers->pid};
        schedule_timers(*timers);
        timers->pid = 0;
    }
}

PrivateTimerCounters private_timer_counters()
{
    const SignalHold hold;
    auto result = timer_counters;
    for (const auto& cpu : timer_arms)
    {
        result.armed += cpu.count;
    }
    return result;
}
#endif
} // namespace runtime_detail
} // namespace ok::user::native
