#pragma once

// Blocking kernel contexts for native modules (GPU plan stage K1, rows 8 to
// 11; design in docs/modules/module-services.md): kernel tasks with their own
// stacks, wait queues with timed and interruptible waits, sleeping mutexes,
// completions, one-shot timers and sleeps, work queues with delayed work, and
// RCU grace periods driven by per-CPU quiescent-state reports.
//
// Static dispatch: BasicKernelTasks is instantiated with a run policy
// (TaskRunPolicy), a context switch (TaskSwitch: the per-profile assembly
// routine in the kernel, ucontext in the hosted model) and a platform
// (TaskPlatform: clock, CPU identity, IPI). No virtual calls.
//
// The objects a module embeds (TaskWaitQueue, Completion, KernelMutex,
// KernelTimer, WorkItem, DelayedWork, RcuHead) have a fixed layout on every
// build: their lock is a word the kernel takes with an atomic exchange and
// records under its rank in lock-debug builds (WordLock).

#include "ok/core/types.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/rcu.hpp"
#include "ok/smp/return_work.hpp"

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <span>
#include <string_view>

namespace ok::sched
{

// ---- Objects modules embed ---------------------------------------------------

struct KernelTask;
struct ModuleWorkQueue;

using KernelTaskEntry = int (*)(void* argument);
using WaitCondition = bool (*)(void* data);

enum class WaitMode : u8
{
    uninterruptible = 0,
    // Ends with `interrupted` when the waiting task is asked to stop, or,
    // outside a task, when the platform reports that the user thread whose
    // module call this CPU runs must take a signal or exit (module-files.md).
    interruptible = 1,
};
// A timeout that never passes.
inline constexpr u64 wait_forever = ~u64{0};

// One task waiting on a queue; lives on the waiting task's stack.
struct TaskWaiter
{
    KernelTask* task{nullptr};
    TaskWaiter* next{nullptr};
    TaskWaiter* prev{nullptr};
    bool queued{false};
};

struct TaskWaitQueue
{
    std::atomic<u32> lock{0};
    TaskWaiter* head{nullptr};
    TaskWaiter* tail{nullptr};
};

struct Completion
{
    TaskWaitQueue waiters{};
    u32 done{0}; // complete_all sets completion_all.
};

inline constexpr u32 completion_all = 0x80000000u;

// A sleeping lock. `owner` is the holding task, or a CPU marker for a
// holder outside any task.
struct KernelMutex
{
    TaskWaitQueue waiters{};
    const void* owner{nullptr};
    u32 contentions{0}; // Lock calls that had to wait (statistics).
};

enum class TimerState : u8
{
    idle,
    armed,
    running,
};

// A one-shot timer: `callback(timer)` runs once at or after `deadline`
// (monotonic nanoseconds) on the task CPU, in atomic context.
struct KernelTimer
{
    void (*callback)(KernelTimer* timer){nullptr};
    void* data{nullptr};
    u64 deadline{0};
    KernelTimer* next{nullptr};
    TimerState state{TimerState::idle};
    u8 owner{0xff}; // Module slot that armed it (0xff: the kernel).
};

enum class WorkState : u8
{
    idle,
    pending,
};

// A work item: `function(item)` runs in a worker task of the queue it was
// queued on and may sleep. It is pending from queueing until a worker takes
// it, so it may queue itself again while it runs; it never runs twice at once.
// The function may free the item it was called with, or use its storage for a
// new one. `sequence` is the serial of the item's latest submission, 0 in a
// new item: with the address it tells one item from the next in its place.
// `queue` belongs to a pending item.
struct WorkItem
{
    void (*function)(WorkItem* item){nullptr};
    void* data{nullptr};
    WorkItem* next{nullptr};
    ModuleWorkQueue* queue{nullptr};
    u64 sequence{0};
    WorkState state{WorkState::idle};
};

struct DelayedWork
{
    WorkItem work{};
    KernelTimer timer{};
    ModuleWorkQueue* target{nullptr};
};

enum class WorkQueueKind : u8
{
    ordered = 1, // One worker: items run one at a time, in queueing order.
    unbound = 2, // Up to max_active workers: items may overlap at their blocking points.
};
inline constexpr usize work_queue_max_active = 8;

// ---- The kernel side ---------------------------------------------------------

// The embedded lock word of a module object, taken under its rank: spins
// with an atomic exchange, order-checked and recorded in lock-debug builds.
template <smp::LockRank Rank>
class WordLock final
{
public:
    explicit WordLock(std::atomic<u32>& word) noexcept
        : word_(word)
    {
        smp::lock_debug_may_wait(&word_, Rank);
        while (word_.exchange(1, std::memory_order_acquire) != 0)
        {
            while (word_.load(std::memory_order_relaxed) != 0)
            {
                arch::ArchOperations::spin_pause();
            }
        }
        smp::lock_debug_hold(&word_, Rank);
    }

    ~WordLock()
    {
        smp::lock_debug_release(&word_, Rank);
        word_.store(0, std::memory_order_release);
    }

    WordLock(const WordLock&) = delete;
    WordLock& operator=(const WordLock&) = delete;

private:
    std::atomic<u32>& word_;
};

using WaitGuard = WordLock<smp::LockRank::module_wait>;

enum class KernelTaskState : u8
{
    free,
    created, // Not started yet.
    ready,   // In the run queue.
    running,
    blocked,
    finishing, // Returned; switching away for the last time.
    exited,
};

inline constexpr usize kernel_task_name_capacity = 24;
inline constexpr usize kernel_task_max = 64;
inline constexpr u64 kernel_task_canary = 0x6f6b7461736b2121ULL; // "oktask!!"

// The saved stack pointer of a switched-out context.
struct TaskContext
{
    uptr sp{0};
};

struct KernelTask
{
    TaskContext context{};
    uptr stack_low{0};
    usize stack_size{0};
    KernelTaskEntry entry{nullptr};
    void* argument{nullptr};
    KernelTaskState state{KernelTaskState::free};
    bool wake_pending{false};
    std::atomic<bool> stop_requested{false};
    bool timer_fired{false};
    u8 owner{0xff};
    u32 generation{0};
    int exit_code{0};
    u64 switches{0};
    KernelTask* ready_next{nullptr};
    KernelTimer timer{};    // Timed waits.
    void* storage{nullptr}; // The glue's allocation cookie (stack run).
    void* tasks{nullptr};   // The BasicKernelTasks it belongs to.
    std::array<char, kernel_task_name_capacity> name{};
};

// The context switch, selected at build time.
template <typename S>
concept TaskSwitch = requires(TaskContext& from, TaskContext& to, uptr top, void (*start)(void*), void* argument) {
    // Builds `to` on the stack below `top` so the first switch to it calls
    // start(argument), which never returns.
    { S::prepare(to, top, start, argument) } -> std::same_as<void>;
    { S::switch_to(from, to) } -> std::same_as<void>;
};

// Clock, CPU identity and wake-ups of the kernel (or the hosted model).
template <typename P>
concept TaskPlatform = requires(smp::CpuId cpu) {
    { P::now_ns() } -> std::same_as<u64>;
    { P::cpu() } -> std::convertible_to<smp::CpuId>;
    // Ends `cpu`'s idle wait so its loop runs its ready tasks.
    { P::kick(cpu) } -> std::same_as<void>;
    // One step of a non-task wait on a CPU that runs no tasks.
    { P::relax() } -> std::same_as<void>;
    // Before a CPU runs module code another CPU may have published.
    { P::synchronize_code() } -> std::same_as<void>;
    // Outside a task: the user thread whose module file call this CPU runs
    // must leave it (a signal it takes, a pending exit); false when the CPU
    // runs no such call. Asked on every pass of an interruptible wait.
    { P::interrupted() } -> std::same_as<bool>;
};

// The ready queue's policy.
template <typename P>
concept TaskRunPolicy = requires(P policy, const P view, KernelTask* task) {
    { policy.push(task) } -> std::same_as<void>;
    { policy.pop() } -> std::same_as<KernelTask*>;
    { view.empty() } -> std::same_as<bool>;
};

// First in, first out: a woken task runs after every task already ready.
struct FifoTaskPolicy
{
    KernelTask* head{nullptr};
    KernelTask* tail{nullptr};

    void push(KernelTask* task)
    {
        task->ready_next = nullptr;
        if (tail != nullptr)
        {
            tail->ready_next = task;
        }
        else
        {
            head = task;
        }
        tail = task;
    }

    KernelTask* pop()
    {
        auto* task = head;
        if (task != nullptr)
        {
            head = task->ready_next;
            if (head == nullptr)
            {
                tail = nullptr;
            }
            task->ready_next = nullptr;
        }
        return task;
    }

    [[nodiscard]] bool empty() const
    {
        return head == nullptr;
    }
};

static_assert(TaskRunPolicy<FifoTaskPolicy>);

// Every submission of a work item has a serial of its own, never used again.
// It ends when its function returned or when it was removed. What follows a
// submission are kernel records under the work lock, by serial: nothing looks
// at an item once its function started.

// One work function a worker runs now.
struct WorkRun
{
    const WorkItem* item{nullptr}; // An address to compare.
    const KernelTask* task{nullptr};
    ModuleWorkQueue* queue{nullptr};
    u64 serial{0};
    u64 latest{0};                   // The item's latest submission: this one or a later.
    ModuleWorkQueue* again{nullptr}; // Lists that later one, passed over meanwhile.
    WorkRun* next{nullptr};
};

// A wait for submissions to end: the one with `serial`, or `remaining` ones
// that `queue` had up to `serial`. Lives on the waiter's stack.
struct WorkWait
{
    const ModuleWorkQueue* queue{nullptr};
    u64 serial{0};
    usize remaining{0};
    TaskWaitQueue done{};
    WorkWait* next{nullptr};
};

// Kernel-owned state of a work queue (allocated by the glue). Its items and
// runs change under the instance's one work lock.
struct ModuleWorkQueue
{
    WorkQueueKind kind{WorkQueueKind::ordered};
    u8 owner{0xff};
    bool draining{false}; // Being stopped: takes only items its own workers queue.
    bool stopping{false}; // Takes nothing; the workers leave.
    const KernelTask* stopper{nullptr};
    usize delayed{0}; // Items whose timer still has to queue them here.
    // The glue's, under its registry lock: calls that use the queue now.
    usize users{0};
    bool destroying{false};
    usize workers{0};
    std::array<KernelTask*, work_queue_max_active> worker{};
    std::array<WorkRun, work_queue_max_active> running{};
    WorkItem* head{nullptr};
    WorkItem* tail{nullptr};
    u64 completed{0};
    TaskWaitQueue idle{}; // Workers wait here for items.
    std::array<char, kernel_task_name_capacity> name{};
};

using WorkQueueGuard = WordLock<smp::LockRank::module_workqueue>;

struct KernelTaskStatistics
{
    usize live{0};
    u64 switches{0};
    u64 timers_fired{0};
    u64 grace_periods{0};
    u64 rcu_callbacks{0};
    u64 read_side_blocks{0}; // A block or driven wait inside a read-side section (a bug).
    u64 drives{0};           // Steps run by non-task waits on the task CPU.
    u64 canary_failures{0};
};

template <TaskRunPolicy Policy, TaskSwitch Switch, TaskPlatform Platform, typename Domain = smp::BasicRcu<Platform>>
class BasicKernelTasks final
{
public:
    explicit constexpr BasicKernelTasks(Domain& domain)
        : rcu_(domain)
    {
    }

    // The CPU that runs tasks (K1: CPU 0, the kernel loop's event consumer).
    static constexpr smp::CpuId task_cpu = 0;

    // ---- Tasks -----------------------------------------------------------------

    // Sets up `task` (zeroed storage the glue allocated) to run
    // entry(argument) on [stack_low, stack_low + stack_size); not started.
    Status create(
        KernelTask& task,
        uptr stack_low,
        usize stack_size,
        KernelTaskEntry entry,
        void* argument,
        std::string_view name,
        u8 owner,
        void* storage
    )
    {
        if (entry == nullptr || stack_size < 4096 || stack_low == 0 || (stack_low & 15) != 0)
        {
            return Status::invalid_argument("kernel task needs an entry and an aligned stack");
        }
        TaskGuard guard(tasks_lock_);
        usize index = registry_.size();
        for (usize i = 0; i < registry_.size(); ++i)
        {
            if (registry_[i] == nullptr)
            {
                index = i;
                break;
            }
        }
        if (index == registry_.size())
        {
            return Status::overflow("kernel task table is full");
        }
        task.stack_low = stack_low;
        task.stack_size = stack_size;
        task.entry = entry;
        task.argument = argument;
        task.state = KernelTaskState::created;
        // The record may have served another task that was stopped.
        task.wake_pending = task.timer_fired = false;
        task.stop_requested.store(false, std::memory_order_relaxed);
        task.exit_code = 0;
        task.name = {};
        task.owner = owner;
        task.storage = storage;
        task.generation = next_generation_++;
        task.timer.callback = &BasicKernelTasks::task_timer;
        task.timer.data = &task;
        task.tasks = this;
        for (usize i = 0; i < name.size() && i + 1 < task.name.size(); ++i)
        {
            task.name[i] = name[i];
        }
        *reinterpret_cast<u64*>(stack_low) = kernel_task_canary;
        Switch::prepare(task.context, stack_low + stack_size, &BasicKernelTasks::task_start, &task);
        registry_[index] = &task;
        ++statistics_.live;
        return Status::success();
    }

    // Workers and sleeping tasks can still reach module objects.
    [[nodiscard]] bool owns_tasks(u8 owner) const
    {
        TaskGuard guard(tasks_lock_);
        for (const auto* task : registry_)
        {
            if (task && task->owner == owner)
            {
                return true;
            }
        }
        return false;
    }

    // Whether `task` is a task of this kernel (any state but free).
    [[nodiscard]] bool known(const KernelTask* task) const
    {
        if (task == nullptr)
        {
            return false;
        }
        TaskGuard guard(tasks_lock_);
        for (const auto* entry : registry_)
        {
            if (entry == task)
            {
                return true;
            }
        }
        return false;
    }

    // Starts a created task or wakes a blocked one (Linux wake_up_process).
    // True when it changed the task's state.
    bool wake(KernelTask& task)
    {
        return wake_task(task, false);
    }

    // Asks `task` to stop, wakes it, and waits for it to return (Linux
    // kthread_stop). A task never started does not run. Returns its exit
    // code; the caller then frees the task (release).
    Result<int> stop(KernelTask& task)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        if (&task == current_task())
        {
            return Status::invalid_argument("a task cannot stop itself");
        }
        {
            TaskGuard guard(tasks_lock_);
            if (task.state == KernelTaskState::free)
            {
                return Status::invalid_argument("not a kernel task");
            }
            task.stop_requested.store(true, std::memory_order_release);
            if (task.state == KernelTaskState::created)
            {
                task.state = KernelTaskState::exited;
                task.exit_code = -4; // -EINTR, as Linux reports for a thread stopped before it ran.
            }
        }
        wake_task(task, false);
        if (auto status = wait(
                exit_waiters_,
                &BasicKernelTasks::exited_condition,
                &task,
                WaitMode::uninterruptible,
                wait_forever
            );
            !status)
        {
            return status;
        }
        return task.exit_code;
    }

    // Forgets an exited task; its storage may be freed afterwards.
    Status release(KernelTask& task)
    {
        return unregister(task, KernelTaskState::exited);
    }

    // Construction failed before any worker was made runnable.
    Status rollback_created(KernelTask& task)
    {
        return unregister(task, KernelTaskState::created);
    }

private:
    Status unregister(KernelTask& task, KernelTaskState expected)
    {
        TaskGuard guard(tasks_lock_);
        if (task.state != expected)
        {
            return Status::busy("kernel task cannot be released in this state");
        }
        for (auto& entry : registry_)
        {
            if (entry == &task)
            {
                entry = nullptr;
                task.state = KernelTaskState::free;
                --statistics_.live;
                return Status::success();
            }
        }
        return Status::invalid_argument("kernel task is not registered");
    }

public:
    // The task running on this CPU, or null outside every task.
    [[nodiscard]] KernelTask* current_task() const
    {
        return Platform::cpu() == task_cpu ? current_ : nullptr;
    }

    [[nodiscard]] bool should_stop() const
    {
        const auto* task = current_task();
        return task != nullptr && task->stop_requested.load(std::memory_order_acquire);
    }

    // Whether the caller may block or drive a wait.
    [[nodiscard]] bool may_wait() const
    {
        if (rcu_.state.reading())
        {
            return false;
        }
        const auto cpu = Platform::cpu();
#if defined(OK_LOCK_DEBUG)
        if (smp::detail::lock_debug_holds_spin(cpu))
        {
            return false;
        }
#endif
        // A secondary cannot drive the task CPU past its next BKL acquisition.
        if (cpu != task_cpu)
        {
            return !(smp::cpu_mode(cpu) & smp::cpu_mode_bkl_held);
        }
        return current_ != nullptr || atomic_depth_ == 0;
    }

    // A task lets every other ready task run once (cond_resched).
    void yield()
    {
        auto* task = current_task();
        if (!rcu_.state.outside(smp::RcuCheck::transition, "kernel task yield"))
        {
            read_side_blocks_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (task == nullptr)
        {
            if (Platform::cpu() == task_cpu && atomic_depth_ == 0)
            {
                static_cast<void>(run_one());
            }
            return;
        }
        {
            TaskGuard guard(tasks_lock_);
            task->state = KernelTaskState::ready;
            policy_.push(task);
            smp::return_work[task_cpu].post();
        }
        switch_out(*task);
    }

    // ---- The task CPU's loop ------------------------------------------------------

    // One pass: quiescent state, due timers, ready tasks (at most `budget`
    // switches), grace periods and RCU callbacks. True when it did work.
    bool run_pending(usize budget = 64)
    {
        if (!rcu_.state.outside(smp::RcuCheck::transition, "run kernel tasks"))
        {
            return false;
        }
        if (Platform::cpu() != task_cpu || current_ != nullptr || atomic_depth_ != 0)
        {
            return false;
        }
        bool worked = false;
        rcu_.report_quiescent();
        worked |= run_timers();
        for (usize i = 0; i < budget && run_one(); ++i)
        {
            worked = true;
        }
        poll_grace_period();
        if (rcu_.run_callbacks(
                [this](auto function, RcuHead* head)
                {
                    ++atomic_depth_;
                    function(head);
                    --atomic_depth_;
                }
            ))
        {
            worked = true;
            wake_up(rcu_waiters_, 0);
        }
        return worked;
    }

    // Ready tasks, armed timers due now, or RCU work this CPU can advance.
    [[nodiscard]] bool pending() const
    {
        {
            TaskGuard guard(tasks_lock_);
            if (!policy_.empty())
            {
                return true;
            }
        }
        if (timer_due())
        {
            return true;
        }
        return rcu_.work_pending();
    }

    // ---- Waits ------------------------------------------------------------------------

    // Waits until condition(data) holds, the timeout (nanoseconds from now)
    // passes (would_block) or, with an interruptible mode, the task is asked
    // to stop or, outside a task, the platform reports the calling user
    // thread interrupted (interrupted). The condition is checked first on
    // every pass, so a wake that lands with an interruption wins. Blocks a
    // task, drives the task CPU outside a task, waits for progress elsewhere
    // (module-services.md).
    Status wait(TaskWaitQueue& queue, WaitCondition condition, void* data, WaitMode mode, u64 timeout_ns)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        if (condition == nullptr)
        {
            return Status::invalid_argument("wait needs a condition");
        }
        const u64 deadline = deadline_after(timeout_ns);
        auto* task = current_task();
        if (task == nullptr)
        {
            return wait_outside_task(condition, data, mode, deadline);
        }
        for (;;)
        {
            TaskWaiter waiter{task};
            {
                TaskGuard guard(tasks_lock_);
                task->wake_pending = false;
                task->timer_fired = false;
            }
            enqueue(queue, waiter);
            Status result = Status::success();
            bool finished = true;
            if (condition(data))
            {
                result = Status::success();
            }
            else if (mode == WaitMode::interruptible && should_stop())
            {
                result = Status::interrupted("kernel task was asked to stop");
            }
            else if (deadline != wait_forever && Platform::now_ns() >= deadline)
            {
                result = Status::would_block("timed out");
            }
            else
            {
                finished = false;
            }
            if (!finished)
            {
                if (deadline != wait_forever)
                {
                    arm_timer(task->timer, deadline, task->owner);
                }
                block(*task);
                if (deadline != wait_forever)
                {
                    static_cast<void>(cancel_timer(task->timer));
                }
            }
            dequeue(queue, waiter);
            if (finished)
            {
                return result;
            }
        }
    }

    // Wakes up to `count` waiting tasks (0: all) in queueing order. Returns
    // how many it woke.
    usize wake_up(TaskWaitQueue& queue, usize count)
    {
        usize woken = 0;
        WaitGuard guard(queue.lock);
        while (queue.head != nullptr && (count == 0 || woken < count))
        {
            auto* waiter = queue.head;
            unlink(queue, *waiter);
            // Under the queue lock: the task cannot leave its wait meanwhile.
            wake_task(*waiter->task, false);
            ++woken;
        }
        notify_drivers();
        return woken;
    }

    // ---- Completions -------------------------------------------------------------------

    void complete(Completion& completion, bool all)
    {
        {
            WaitGuard guard(completion.waiters.lock);
            if (all)
            {
                completion.done = completion_all;
            }
            else if (completion.done != completion_all)
            {
                ++completion.done;
            }
        }
        wake_up(completion.waiters, all ? 0 : 1);
    }

    // Consumes one completion (or none after complete_all) without waiting.
    bool try_wait(Completion& completion)
    {
        WaitGuard guard(completion.waiters.lock);
        if (completion.done == 0)
        {
            return false;
        }
        if (completion.done != completion_all)
        {
            --completion.done;
        }
        return true;
    }

    Status wait_for(Completion& completion, WaitMode mode, u64 timeout_ns)
    {
        struct Attempt
        {
            BasicKernelTasks* self;
            Completion* completion;
        } attempt{this, &completion};

        return wait(
            completion.waiters,
            [](void* data)
            {
                auto* at = static_cast<Attempt*>(data);
                return at->self->try_wait(*at->completion);
            },
            &attempt,
            mode,
            timeout_ns
        );
    }

    // ---- Mutexes --------------------------------------------------------------------------

    bool try_lock(KernelMutex& mutex)
    {
        WaitGuard guard(mutex.waiters.lock);
        if (mutex.owner != nullptr)
        {
            return false;
        }
        mutex.owner = holder();
        return true;
    }

    Status lock(KernelMutex& mutex, WaitMode mode)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        if (try_lock(mutex))
        {
            return Status::success();
        }
        {
            WaitGuard guard(mutex.waiters.lock);
            if (mutex.owner == holder())
            {
                return Status::busy("mutex is already held by this context");
            }
            ++mutex.contentions;
        }

        struct Attempt
        {
            BasicKernelTasks* self;
            KernelMutex* mutex;
        } attempt{this, &mutex};

        return wait(
            mutex.waiters,
            [](void* data)
            {
                auto* at = static_cast<Attempt*>(data);
                return at->self->try_lock(*at->mutex);
            },
            &attempt,
            mode,
            wait_forever
        );
    }

    Status unlock(KernelMutex& mutex)
    {
        {
            WaitGuard guard(mutex.waiters.lock);
            if (mutex.owner != holder())
            {
                return Status::denied("mutex is not held by this context");
            }
            mutex.owner = nullptr;
        }
        // The first waiter retries. Another caller may already own the lock.
        wake_up(mutex.waiters, 1);
        return Status::success();
    }

    // ---- Timers ------------------------------------------------------------------------------

    [[nodiscard]] u64 next_timer_deadline() const
    {
        TimerGuard guard(timers_lock_);
        return timers_ ? timers_->deadline : ~u64{0};
    }

    // Arms (or re-arms) `timer` for `deadline`. True when it was armed before.
    bool arm_timer(KernelTimer& timer, u64 deadline, u8 owner)
    {
        bool earlier, was;
        {
            TimerGuard guard(timers_lock_);
            earlier = !timers_ || deadline < timers_->deadline;
            was = timer.state == TimerState::armed && unlink_timer(timer);
            timer.deadline = deadline;
            timer.owner = owner;
            timer.state = TimerState::armed;
            auto** link = &timers_;
            while (*link != nullptr && (*link)->deadline <= deadline)
            {
                link = &(*link)->next;
            }
            timer.next = *link;
            *link = &timer;
            if (earlier)
            {
                smp::return_work[task_cpu].post_before_wake();
            }
            else if (timers_ == &timer)
            {
                smp::return_work[task_cpu].post();
            }
        }
        if (earlier)
        {
            notify_drivers();
            if (idle_window.earlier(Platform::cpu() != task_cpu))
            {
                Platform::kick(task_cpu);
            }
        }
        return was;
    }

    // True when the timer was armed and will not run now.
    bool cancel_timer(KernelTimer& timer)
    {
        TimerGuard guard(timers_lock_);
        if (timer.state != TimerState::armed)
        {
            return false;
        }
        static_cast<void>(unlink_timer(timer));
        timer.state = TimerState::idle;
        return true;
    }

    // As cancel_timer, and waits for a callback that is running now. Only
    // another CPU can see it running: callbacks run on the task CPU between
    // tasks, so a task never overlaps one, and a callback may not wait for
    // itself.
    Result<bool> cancel_timer_sync(KernelTimer& timer)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        const bool cancelled = cancel_timer(timer);
        if (auto status = join_timer(&timer); !status)
        {
            return status;
        }
        return cancelled;
    }

    // Count a callback until it returns, even after unlinking the timer.
    [[nodiscard]] usize armed_timers(u8 owner) const
    {
        usize count = 0;
        TimerGuard guard(timers_lock_);
        for (const auto* timer = timers_; timer != nullptr; timer = timer->next)
        {
            count += timer->owner == owner;
        }
        const auto* running = running_timer_.load(std::memory_order_relaxed);
        return count + (running && running->owner == owner);
    }

    // Sleeps `ns` nanoseconds at least.
    Status sleep(u64 ns)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        TaskWaitQueue none{};
        auto status = wait(none, [](void*) { return false; }, nullptr, WaitMode::uninterruptible, ns);
        return status.code() == StatusCode::would_block ? Status::success() : status;
    }

    // ---- Work queues ---------------------------------------------------------------------------

    // Sets up `queue` (zeroed storage) with its workers (tasks the glue
    // created, not started); starts them.
    Status start_work_queue(ModuleWorkQueue& queue, WorkQueueKind kind, std::span<KernelTask* const> workers, u8 owner)
    {
        if (workers.empty() || workers.size() > work_queue_max_active
            || (kind == WorkQueueKind::ordered && workers.size() != 1))
        {
            return Status::invalid_argument("work queue worker count does not match its kind");
        }
        queue.kind = kind;
        queue.owner = owner;
        queue.workers = workers.size();
        for (usize i = 0; i < workers.size(); ++i)
        {
            queue.worker[i] = workers[i];
        }
        for (usize i = 0; i < workers.size(); ++i)
        {
            wake(*workers[i]);
        }
        return Status::success();
    }

    // The body of worker `index` of the queue passed as its argument.
    int run_worker(ModuleWorkQueue& queue, usize index)
    {
        struct Ready
        {
            BasicKernelTasks* self;
            ModuleWorkQueue* queue;
        } ready{this, &queue};

        for (;;)
        {
            WorkItem* item = nullptr;
            {
                WorkQueueGuard guard(work_lock_);
                item = runnable(queue);
                if (item != nullptr)
                {
                    static_cast<void>(unlink_work(*item));
                    begin_run(queue, index, *item);
                }
                else if (queue.stopping && queue.head == nullptr)
                {
                    return 0;
                }
            }
            if (item == nullptr)
            {
                static_cast<void>(wait(
                    queue.idle,
                    [](void* data)
                    {
                        auto* r = static_cast<Ready*>(data);
                        WorkQueueGuard guard(r->self->work_lock_);
                        return r->self->runnable(*r->queue) != nullptr
                               || (r->queue->stopping && r->queue->head == nullptr);
                    },
                    &ready,
                    WaitMode::uninterruptible,
                    wait_forever
                ));
                continue;
            }
            item->function(item);
            WorkQueueGuard guard(work_lock_);
            end_run(queue.running[index]);
            ++queue.completed;
        }
    }

    // True when the item was queued (false: it was pending already, a
    // synchronous cancel holds it, or the queue stops).
    bool queue_work(ModuleWorkQueue& queue, WorkItem& item)
    {
        WorkQueueGuard guard(work_lock_);
        if (item.state == WorkState::pending || !admits(queue, item))
        {
            return false;
        }
        append_work(queue, item);
        return true;
    }

    // Waits until everything queued on `queue` before the call has run or was
    // cancelled.
    Status flush(ModuleWorkQueue& queue)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        WorkWait pending{&queue};
        {
            WorkQueueGuard guard(work_lock_);
            if (waits_for_caller(queue))
            {
                return Status::invalid_argument("the queue waits for the calling work function");
            }
            pending.serial = work_serial_;
            for (const auto* item = queue.head; item != nullptr; item = item->next)
            {
                ++pending.remaining;
            }
            for (const auto& run : queue.running)
            {
                pending.remaining += run.item != nullptr;
            }
            begin_wait(pending);
        }
        return finish_wait(pending);
    }

    // Waits until the item's submissions before the call have ended: the run in
    // progress and the pending one. Both, since a cancel may end the pending
    // one first. True when there was one.
    Result<bool> flush_work(WorkItem& item)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        WorkWait running{}, pending{};
        {
            WorkQueueGuard guard(work_lock_);
            const auto* run = find_run(item);
            if (run != nullptr && run->task == current_task())
            {
                return Status::invalid_argument("a work item cannot wait for itself");
            }
            if (item.state == WorkState::pending)
            {
                if (waits_for_caller(item))
                {
                    return Status::invalid_argument("the work item waits for the calling work function");
                }
                pending.serial = item.sequence;
                pending.remaining = 1;
                begin_wait(pending);
            }
            else if (run == nullptr)
            {
                return false;
            }
            if (run != nullptr)
            {
                running.serial = run->serial;
                running.remaining = 1;
                begin_wait(running);
            }
        }
        // The function may free the item from here on.
        if (auto status = finish_waits(running, pending); !status)
        {
            return status;
        }
        return true;
    }

    // Removes a pending item, waits for a running one and refuses to queue it
    // meanwhile, so nothing uses the item afterwards. True when it was
    // pending.
    Result<bool> cancel_work_sync(WorkItem& item)
    {
        return cancel_sync(item, nullptr);
    }

    // Drains `queue` and stops its workers; the caller then releases them.
    // Work functions may still queue items while everything queued before
    // drains. Refused (busy) while a timer holds delayed work for the queue:
    // its owner cancels that first.
    Status stop_work_queue(ModuleWorkQueue& queue)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        {
            WorkQueueGuard guard(work_lock_);
            if (waits_for_caller(queue))
            {
                return Status::invalid_argument("the queue waits for the calling work function");
            }
            if (queue.draining || queue.delayed != 0)
            {
                return Status::busy("work queue is being stopped or has delayed work");
            }
            queue.draining = true;
            queue.stopper = current_task();
        }
        auto flushed = flush(queue);
        {
            WorkQueueGuard guard(work_lock_);
            queue.draining = flushed.ok();
            queue.stopping = flushed.ok();
        }
        if (!flushed)
        {
            return flushed;
        }
        wake_up(queue.idle, 0);
        for (usize i = 0; i < queue.workers; ++i)
        {
            if (auto stopped = stop(*queue.worker[i]); !stopped)
            {
                return stopped.status();
            }
        }
        return Status::success();
    }

    // Delayed work: a timer that queues the item. True when it armed or
    // queued it (false: it was pending already).
    bool queue_delayed(ModuleWorkQueue& queue, DelayedWork& work, u64 delay_ns, u8 owner)
    {
        WorkQueueGuard guard(work_lock_);
        if (work.work.state == WorkState::pending || !admits(queue, work.work, delay_ns != 0))
        {
            return false;
        }
        submit_delayed(queue, work, delay_ns, owner);
        return true;
    }

    // Re-arms pending delayed work for a new delay, or queues it like
    // queue_delayed. True when it was pending before; false also when `queue`
    // takes nothing, and the item stays as it was.
    bool modify_delayed(ModuleWorkQueue& queue, DelayedWork& work, u64 delay_ns, u8 owner)
    {
        WorkQueueGuard guard(work_lock_);
        if (!admits(queue, work.work, delay_ns != 0))
        {
            return false;
        }
        const bool was = remove_pending(work.work, &work);
        submit_delayed(queue, work, delay_ns, owner);
        return was;
    }

    // Disarms delayed work or removes it from its queue. True when it was pending.
    bool cancel_delayed(DelayedWork& work)
    {
        WorkQueueGuard guard(work_lock_);
        return remove_pending(work.work, &work);
    }

    Result<bool> cancel_delayed_sync(DelayedWork& work)
    {
        return cancel_sync(work.work, &work);
    }

    // ---- RCU -----------------------------------------------------------------------------------------

    void poll_grace_period()
    {
        if (rcu_.poll_grace_period())
        {
            wake_up(rcu_waiters_, 0);
        }
    }

    // Waits for a full grace period.
    Status synchronize_rcu()
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        const u64 target = rcu_.request_period();

        struct Period
        {
            BasicKernelTasks* self;
            u64 target;
        } period{this, target};

        rcu_.report_quiescent();
        return wait(
            rcu_waiters_,
            [](void* data)
            {
                auto* p = static_cast<Period*>(data);
                p->self->poll_grace_period();
                return p->self->rcu_.grace_periods() >= p->target;
            },
            &period,
            WaitMode::uninterruptible,
            wait_forever
        );
    }

    // Waits until every callback queued before the call has run.
    Status rcu_barrier(u64 timeout_ns = wait_forever)
    {
        if (Platform::cpu() == task_cpu && atomic_depth_ != 0)
        {
            rcu_.state.violation(smp::RcuCheck::barrier, "rcu_barrier from callback");
            return Status::denied("cannot wait for callbacks in atomic context");
        }
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        const u64 target = rcu_.barrier_target();

        struct Barrier
        {
            BasicKernelTasks* self;
            u64 target;
        } barrier{this, target};

        return wait(
            rcu_waiters_,
            [](void* data)
            {
                auto* b = static_cast<Barrier*>(data);
                b->self->poll_grace_period();
                return b->self->rcu_.callbacks_run() >= b->target;
            },
            &barrier,
            WaitMode::uninterruptible,
            timeout_ns
        );
    }

    [[nodiscard]] KernelTaskStatistics statistics() const
    {
        auto copy = statistics_;
        copy.grace_periods = rcu_.grace_periods();
        copy.rcu_callbacks = rcu_.callbacks_run();
        copy.read_side_blocks = read_side_blocks_.load(std::memory_order_relaxed);
        return copy;
    }

private:
    bool wait_allowed(const char* site)
    {
        if (!rcu_.state.outside(smp::RcuCheck::block, site))
        {
            read_side_blocks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return smp::check_class_wait(site) && may_wait();
    }

    using TaskGuard = typename smp::FineLock<smp::LockRank::module_tasks>::Guard;
    using TimerGuard = typename smp::FineLock<smp::LockRank::module_timers>::Guard;

    [[nodiscard]] static usize cpu_index()
    {
        const auto cpu = static_cast<usize>(Platform::cpu());
        return cpu < smp::max_cpus ? cpu : 0;
    }

    [[nodiscard]] static u64 deadline_after(u64 timeout_ns)
    {
        if (timeout_ns == wait_forever)
        {
            return wait_forever;
        }
        const u64 now = Platform::now_ns();
        return now + timeout_ns < now ? wait_forever - 1 : now + timeout_ns;
    }

    // Who holds a mutex: the task, or this CPU outside any task.
    [[nodiscard]] const void* holder() const
    {
        if (auto* task = current_task())
        {
            return task;
        }
        return &cpu_holders_[cpu_index()];
    }

    // The first frame of every task: runs its entry, then switches away for
    // good. The loop marks it exited only after that switch, so no joiner
    // frees the stack while the task still runs on it.
    static void task_start(void* argument)
    {
        auto* task = static_cast<KernelTask*>(argument);
        auto* self = static_cast<BasicKernelTasks*>(task->tasks);
        task->exit_code = task->entry(task->argument);
        {
            TaskGuard guard(self->tasks_lock_);
            task->state = KernelTaskState::finishing;
        }
        self->switch_out(*task);
        for (;;)
        {
        }
    }

    static void enqueue(TaskWaitQueue& queue, TaskWaiter& waiter)
    {
        WaitGuard guard(queue.lock);
        waiter.next = nullptr;
        waiter.prev = queue.tail;
        if (queue.tail != nullptr)
        {
            queue.tail->next = &waiter;
        }
        else
        {
            queue.head = &waiter;
        }
        queue.tail = &waiter;
        waiter.queued = true;
    }

    static void unlink(TaskWaitQueue& queue, TaskWaiter& waiter)
    {
        if (waiter.prev != nullptr)
        {
            waiter.prev->next = waiter.next;
        }
        else
        {
            queue.head = waiter.next;
        }
        if (waiter.next != nullptr)
        {
            waiter.next->prev = waiter.prev;
        }
        else
        {
            queue.tail = waiter.prev;
        }
        waiter.next = waiter.prev = nullptr;
        waiter.queued = false;
    }

    static void dequeue(TaskWaitQueue& queue, TaskWaiter& waiter)
    {
        WaitGuard guard(queue.lock);
        if (waiter.queued)
        {
            unlink(queue, waiter);
        }
    }

    // Makes `task` runnable: a created or blocked task joins the run queue;
    // one still on its way to block keeps a pending wake instead.
    bool wake_task(KernelTask& task, bool timer)
    {
        bool kick = false;
        {
            TaskGuard guard(tasks_lock_);
            if (timer)
            {
                task.timer_fired = true;
            }
            if (task.state == KernelTaskState::created || task.state == KernelTaskState::blocked)
            {
                task.state = KernelTaskState::ready;
                policy_.push(&task);
                smp::return_work[task_cpu].post_before_wake();
                kick = Platform::cpu() != task_cpu;
            }
            else if (task.state == KernelTaskState::running || task.state == KernelTaskState::ready)
            {
                task.wake_pending = true;
                return false;
            }
            else
            {
                return false;
            }
        }
        if (kick)
        {
            Platform::kick(task_cpu);
        }
        return true;
    }

    static void task_timer(KernelTimer* timer)
    {
        auto* task = static_cast<KernelTask*>(timer->data);
        static_cast<BasicKernelTasks*>(task->tasks)->wake_task(*task, true);
    }

    // ---- Work items, under work_lock_ ------------------------------------------

    // The run of this item: one of an item that had the storage before has
    // another serial.
    [[nodiscard]] WorkRun* find_run(const WorkItem& item) const
    {
        auto* run = runs_;
        while (run != nullptr && (run->item != &item || run->latest != item.sequence))
        {
            run = run->next;
        }
        return run;
    }

    void begin_run(ModuleWorkQueue& queue, usize index, const WorkItem& item)
    {
        auto& run = queue.running[index];
        run = {&item, queue.worker[index], &queue, item.sequence, item.sequence, nullptr, runs_};
        runs_ = &run;
    }

    void end_run(WorkRun& run)
    {
        auto** link = &runs_;
        while (*link != &run)
        {
            link = &(*link)->next;
        }
        *link = run.next;
        const auto ended = run;
        run = {};
        if (ended.again != nullptr && ended.again != ended.queue)
        {
            wake_up(ended.again->idle, 1); // Its workers passed the item over.
        }
        end_submission(ended.queue, ended.serial);
    }

    // `queue` is null for a submission no queue listed yet.
    void end_submission(const ModuleWorkQueue* queue, u64 serial)
    {
        auto** link = &waits_;
        while (*link != nullptr)
        {
            auto& waiting = **link;
            const bool ends = waiting.queue == nullptr ? waiting.serial == serial
                                                       : waiting.queue == queue && serial <= waiting.serial;
            if (ends && --waiting.remaining == 0)
            {
                *link = waiting.next;
                wake_up(waiting.done, 0); // The waiter needs the work lock to leave.
            }
            else
            {
                link = &waiting.next;
            }
        }
    }

    void begin_wait(WorkWait& waiting)
    {
        if (waiting.remaining != 0)
        {
            waiting.next = waits_;
            waits_ = &waiting;
        }
    }

    void number(WorkItem& item)
    {
        auto* run = find_run(item);
        item.sequence = ++work_serial_;
        if (run != nullptr)
        {
            run->latest = item.sequence;
        }
    }

    // Whether `queue` takes `item` now. A cancelled item stays out until its
    // canceller returns.
    [[nodiscard]] bool admits(const ModuleWorkQueue& queue, const WorkItem& item, bool delayed = false) const
    {
        const bool open = !queue.draining || (!queue.stopping && !delayed && owns_worker(queue, current_task()));
        return open && !cancelling(item) && !(queue.draining && runs_in(item, queue.stopper));
    }

    // Whether the item's function is what stops a queue: that queue would wait
    // for the item, and the item for its function.
    [[nodiscard]] bool runs_in(const WorkItem& item, const KernelTask* task) const
    {
        const auto* run = find_run(item);
        return run != nullptr && task != nullptr && run->task == task;
    }

    [[nodiscard]] const WorkRun* caller_run() const
    {
        const auto* task = current_task();
        const auto* run = task != nullptr ? runs_ : nullptr;
        while (run != nullptr && run->task != task)
        {
            run = run->next;
        }
        return run;
    }

    // Whether something `queue` has now ends only after the calling work
    // function returned: its own run, or the next run of its item.
    [[nodiscard]] bool waits_for_caller(const ModuleWorkQueue& queue) const
    {
        const auto* run = caller_run();
        return run != nullptr && (run->queue == &queue || run->again == &queue);
    }

    // The same for one pending item: the caller has the only worker, or an
    // ordered queue lists the caller's next run ahead of it.
    [[nodiscard]] bool waits_for_caller(const WorkItem& item) const
    {
        const auto* run = caller_run();
        if (run == nullptr)
        {
            return false;
        }
        const auto& queue = *item.queue;
        if (run->queue == &queue && queue.workers == 1)
        {
            return true;
        }
        if (run->again != &queue || queue.kind != WorkQueueKind::ordered)
        {
            return false;
        }
        const auto* listed = queue.head;
        while (listed != nullptr && listed != &item)
        {
            listed = listed->next;
        }
        return listed == nullptr || run->latest < item.sequence; // Not listed: its timer appends it.
    }

    [[nodiscard]] static bool owns_worker(const ModuleWorkQueue& queue, const KernelTask* task)
    {
        bool found = false;
        for (usize i = 0; task != nullptr && i < queue.workers; ++i)
        {
            found |= queue.worker[i] == task;
        }
        return found;
    }

    [[nodiscard]] bool cancelling(const WorkItem& item) const
    {
        const auto* cancel = cancels_;
        while (cancel != nullptr && (cancel->item != &item || cancel->latest != item.sequence))
        {
            cancel = cancel->next;
        }
        return cancel != nullptr;
    }

    // The next item a worker may take. An unbound queue passes over an item
    // that still runs: its function may wait for a later one.
    [[nodiscard]] WorkItem* runnable(const ModuleWorkQueue& queue) const
    {
        auto* item = queue.head;
        while (item != nullptr && find_run(*item) != nullptr)
        {
            item = queue.kind == WorkQueueKind::ordered ? nullptr : item->next;
        }
        return item;
    }

    // Wakes a worker under the lock, so the queue cannot go away in between.
    void append_work(ModuleWorkQueue& queue, WorkItem& item)
    {
        number(item);
        item.state = WorkState::pending;
        item.queue = &queue;
        item.next = nullptr;
        if (queue.tail != nullptr)
        {
            queue.tail->next = &item;
        }
        else
        {
            queue.head = &item;
        }
        queue.tail = &item;
        if (auto* run = find_run(item))
        {
            run->again = &queue;
        }
        wake_up(queue.idle, 1);
    }

    // Takes a pending item off its queue. False when no queue lists it.
    bool unlink_work(WorkItem& item)
    {
        if (item.state != WorkState::pending)
        {
            return false;
        }
        auto& queue = *item.queue;
        auto** link = &queue.head;
        WorkItem* previous = nullptr;
        while (*link != nullptr && *link != &item)
        {
            previous = *link;
            link = &(*link)->next;
        }
        if (*link == nullptr)
        {
            return false; // A timer holds it.
        }
        *link = item.next;
        if (queue.tail == &item)
        {
            queue.tail = previous;
        }
        item.next = nullptr;
        item.state = WorkState::idle;
        if (auto* run = find_run(item))
        {
            run->again = nullptr;
            wake_up(queue.idle, 1); // An ordered queue waited with the items behind it.
        }
        if (queue.stopping && queue.head == nullptr)
        {
            wake_up(queue.idle, 0); // All of its workers may leave now.
        }
        return true;
    }

    void submit_delayed(ModuleWorkQueue& queue, DelayedWork& work, u64 delay_ns, u8 owner)
    {
        if (delay_ns == 0)
        {
            append_work(queue, work.work);
            return;
        }
        number(work.work);
        work.work.state = WorkState::pending; // Pending while the timer runs.
        work.work.queue = &queue;
        work.target = &queue;
        ++queue.delayed;
        // CPU 0 may be entering the callback of the time before: these are
        // written once.
        if (work.timer.callback != &BasicKernelTasks::delayed_timer || work.timer.data != this)
        {
            work.timer.callback = &BasicKernelTasks::delayed_timer;
            work.timer.data = this;
        }
        static_cast<void>(arm_timer(work.timer, deadline_after(delay_ns), owner));
    }

    // `target` is set, and counted by that queue, while the timer holds the
    // item. The timer can have fired already and wait for the lock: it finds
    // the item gone and does not touch the queue.
    void release_timer(DelayedWork& work)
    {
        static_cast<void>(cancel_timer(work.timer));
        --work.target->delayed;
        work.target = nullptr;
        work.work.state = WorkState::idle;
    }

    // Removes a pending submission, which ends it.
    bool remove_pending(WorkItem& item, DelayedWork* delayed)
    {
        const ModuleWorkQueue* listed = nullptr;
        if (delayed != nullptr && delayed->target != nullptr)
        {
            release_timer(*delayed);
        }
        else if (unlink_work(item))
        {
            listed = item.queue;
        }
        else
        {
            return false;
        }
        end_submission(listed, item.sequence);
        return true;
    }

    // A delayed item's timer: appends the item unless it was removed, or
    // armed again, while this callback waited for the lock.
    static void delayed_timer(KernelTimer* timer)
    {
        auto* self = static_cast<BasicKernelTasks*>(timer->data);
        auto* work = reinterpret_cast<DelayedWork*>(reinterpret_cast<std::byte*>(timer) - offsetof(DelayedWork, timer));
        WorkQueueGuard guard(self->work_lock_);
        auto* queue = work->target;
        if (queue == nullptr || timer->state == TimerState::armed)
        {
            return;
        }
        auto& item = work->work;
        const u64 armed = item.sequence;
        self->release_timer(*work);
        if (self->cancelling(item))
        {
            self->end_submission(nullptr, armed); // cancel_work_sync() waits for it.
            return;
        }
        // The queue lists it from now on, under a serial in the queue's order.
        self->append_work(*queue, item);
        for (auto* waiting = self->waits_; waiting != nullptr; waiting = waiting->next)
        {
            if (waiting->queue == nullptr && waiting->serial == armed)
            {
                waiting->serial = item.sequence;
            }
        }
    }

    // ---- Work items, without it ------------------------------------------------

    Status finish_wait(WorkWait& waiting)
    {
        struct Ended
        {
            BasicKernelTasks* self;
            WorkWait* waiting;
        } ended{this, &waiting};

        auto status = wait(
            waiting.done,
            [](void* data)
            {
                auto* e = static_cast<Ended*>(data);
                WorkQueueGuard guard(e->self->work_lock_);
                return e->waiting->remaining == 0;
            },
            &ended,
            WaitMode::uninterruptible,
            wait_forever
        );
        if (!status)
        {
            WorkQueueGuard guard(work_lock_);
            remove_record(waits_, waiting);
        }
        return status;
    }

    // Both, also after a failure: the records are on the caller's stack.
    Status finish_waits(WorkWait& first, WorkWait& second)
    {
        auto status = finish_wait(first);
        auto other = finish_wait(second);
        return status ? other : status;
    }

    template <typename Record>
    static void remove_record(Record*& head, Record& record)
    {
        auto** link = &head;
        while (*link != nullptr && *link != &record)
        {
            link = &(*link)->next;
        }
        if (*link != nullptr)
        {
            *link = record.next;
        }
    }

    // Waits for a timer callback that runs now; compares the address only.
    Status join_timer(const KernelTimer* timer)
    {
        while (running_timer_.load(std::memory_order_acquire) == timer)
        {
            if (Platform::cpu() == task_cpu)
            {
                return Status::denied("a timer callback cannot wait for itself");
            }
            rcu_.state.checkpoint();
            Platform::relax();
        }
        return Status::success();
    }

    Result<bool> cancel_sync(WorkItem& item, DelayedWork* delayed)
    {
        if (!wait_allowed(__func__))
        {
            return Status::denied("cannot wait in this context");
        }
        const KernelTimer* timer = delayed != nullptr ? &delayed->timer : nullptr;
        WorkCancel cancel{&item};
        WorkWait running{}, armed{};
        bool was = false;
        {
            WorkQueueGuard guard(work_lock_);
            const auto* run = find_run(item);
            if (run != nullptr && run->task == current_task())
            {
                return Status::invalid_argument("a work item cannot wait for itself");
            }
            was = remove_pending(item, delayed);
            if (run != nullptr)
            {
                running.serial = run->serial;
                running.remaining = 1;
                begin_wait(running);
            }
            if (item.state == WorkState::pending) // With a timer this call was not told of.
            {
                armed.serial = item.sequence;
                armed.remaining = 1;
                begin_wait(armed);
            }
            cancel.latest = item.sequence;
            cancel.next = cancels_;
            cancels_ = &cancel;
        }
        // The function may free the item from here on.
        auto status = timer != nullptr ? join_timer(timer) : Status::success();
        if (auto ended = finish_waits(running, armed); !ended)
        {
            status = ended;
        }
        {
            WorkQueueGuard guard(work_lock_);
            remove_record(cancels_, cancel);
        }
        if (!status)
        {
            return status;
        }
        return was;
    }

    // The running task blocks unless a wake is already pending.
    void block(KernelTask& task)
    {
        {
            TaskGuard guard(tasks_lock_);
            if (task.wake_pending)
            {
                task.wake_pending = false;
                return;
            }
            task.state = KernelTaskState::blocked;
        }
        switch_out(task);
    }

    void switch_out(KernelTask& task)
    {
        if (!rcu_.state.outside(smp::RcuCheck::transition, "switch out kernel task"))
        {
            __builtin_trap();
        }
        ++task.switches;
        Switch::switch_to(task.context, runner_);
    }

    // Runs the next ready task until it blocks, yields or returns.
    bool run_one()
    {
        KernelTask* task;
        {
            TaskGuard guard(tasks_lock_);
            task = policy_.pop();
            if (task == nullptr)
            {
                return false;
            }
            task->state = KernelTaskState::running;
        }
        Platform::synchronize_code();
        current_ = task;
        Switch::switch_to(runner_, task->context);
        current_ = nullptr;
        ++statistics_.switches;
        rcu_.report_quiescent();
        if (*reinterpret_cast<const u64*>(task->stack_low) != kernel_task_canary)
        {
            ++statistics_.canary_failures;
        }
        bool finished = false;
        {
            TaskGuard guard(tasks_lock_);
            if (task->state == KernelTaskState::finishing)
            {
                task->state = KernelTaskState::exited;
                finished = true;
            }
        }
        if (finished)
        {
            // A joiner on another CPU may have freed the task by now.
            wake_up(exit_waiters_, 0);
        }
        return true;
    }

    static bool exited_condition(void* data)
    {
        auto* task = static_cast<KernelTask*>(data);
        TaskGuard guard(static_cast<BasicKernelTasks*>(task->tasks)->tasks_lock_);
        return task->state == KernelTaskState::exited;
    }

    static constexpr bool event_wait = requires(usize sequence, u64 deadline) {
        { Platform::observe() } -> std::same_as<usize>;
        Platform::notify();
        Platform::await(sequence, deadline);
    };

    static void notify_drivers()
    {
        if constexpr (event_wait)
        {
            Platform::notify();
        }
    }

    Status wait_outside_task(WaitCondition condition, void* data, WaitMode mode, u64 deadline)
    {
        const bool task_cpu_here = Platform::cpu() == task_cpu;
        if (task_cpu_here && atomic_depth_ != 0)
        {
            return Status::denied("cannot wait in atomic context");
        }
        for (;;)
        {
            [[maybe_unused]] usize expected{};
            if constexpr (event_wait)
            {
                expected = Platform::observe();
            }
            if (condition(data))
            {
                return Status::success();
            }
            if (mode == WaitMode::interruptible && Platform::interrupted())
            {
                return Status::interrupted("the calling thread has a signal or an exit to take");
            }
            if (deadline != wait_forever && Platform::now_ns() >= deadline)
            {
                return Status::would_block("timed out");
            }
            if (task_cpu_here)
            {
                ++statistics_.drives;
                if (run_pending(1))
                {
                    continue;
                }
            }
            else
            {
                rcu_.report_quiescent();
                poll_grace_period();
            }
            if constexpr (event_wait)
            {
                // A quiescent report changes a counter without sending an IPI.
                if (task_cpu_here ? pending() : rcu_.work_pending())
                {
                    Platform::relax();
                    continue;
                }
                u64 target = deadline;
                if (task_cpu_here)
                {
                    const auto timer = next_timer_deadline();
                    if (timer < target)
                    {
                        target = timer;
                    }
                }
                // A signal or an exit need not wake a module queue.
                if (mode == WaitMode::interruptible)
                {
                    const auto now = Platform::now_ns();
                    if (now < target && target - now > 1'000'000)
                    {
                        target = now + 1'000'000;
                    }
                }
                Platform::await(expected, target);
            }
            else
            {
                Platform::relax();
            }
        }
    }

    [[nodiscard]] bool timer_due() const
    {
        TimerGuard guard(timers_lock_);
        return timers_ != nullptr && timers_->deadline <= Platform::now_ns();
    }

    bool unlink_timer(KernelTimer& timer)
    {
        for (auto** link = &timers_; *link != nullptr; link = &(*link)->next)
        {
            if (*link == &timer)
            {
                *link = timer.next;
                timer.next = nullptr;
                return true;
            }
        }
        return false;
    }

    // Runs due callbacks, one at a time with no lock held.
    bool run_timers()
    {
        bool fired = false;
        for (;;)
        {
            KernelTimer* timer;
            {
                TimerGuard guard(timers_lock_);
                timer = timers_;
                if (timer == nullptr || timer->deadline > Platform::now_ns())
                {
                    return fired;
                }
                timers_ = timer->next;
                timer->next = nullptr;
                timer->state = TimerState::running;
                running_timer_.store(timer, std::memory_order_release);
            }
            ++atomic_depth_;
            rcu_.state.local().callback = true;
            timer->callback(timer);
            rcu_.state.local().callback = false;
            --atomic_depth_;
            {
                TimerGuard guard(timers_lock_);
                if (timer->state == TimerState::running)
                {
                    timer->state = TimerState::idle;
                }
                running_timer_.store(nullptr, std::memory_order_release);
            }
            rcu_.state.checkpoint();
            ++statistics_.timers_fired;
            fired = true;
        }
    }

    // A synchronous cancel in progress; lives on the canceller's stack.
    struct WorkCancel
    {
        const WorkItem* item;
        u64 latest{0};
        WorkCancel* next{nullptr};
    };

    // One lock for the items and runs of every queue: an item may go from one
    // queue to another, and a waiter may outlive the item's queue.
    std::atomic<u32> work_lock_{0}; // module_workqueue rank.
    WorkRun* runs_{nullptr};
    WorkWait* waits_{nullptr};
    WorkCancel* cancels_{nullptr};
    u64 work_serial_{0};
    TaskWaitQueue exit_waiters_{}; // Stop and join.
    mutable smp::FineLock<smp::LockRank::module_tasks> tasks_lock_{};
    mutable smp::FineLock<smp::LockRank::module_timers> timers_lock_{};
    Policy policy_{};
    TaskContext runner_{};
    KernelTask* current_{nullptr};
    usize atomic_depth_{0};
    u32 next_generation_{1};
    std::array<KernelTask*, kernel_task_max> registry_{};
    KernelTimer* timers_{nullptr};
    std::atomic<KernelTimer*> running_timer_{nullptr};
    // RCU.
    std::array<u8, smp::max_cpus> cpu_holders_{};
    Domain& rcu_;
    TaskWaitQueue rcu_waiters_{};
    KernelTaskStatistics statistics_{};
    std::atomic<usize> read_side_blocks_{0};
};

} // namespace ok::sched
