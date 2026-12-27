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
// (TaskPlatform: clock, CPU identity, online mask, IPI). No virtual calls.
//
// The objects a module embeds (TaskWaitQueue, Completion, KernelMutex,
// KernelTimer, WorkItem, DelayedWork, RcuHead) have a fixed layout on every
// build: their lock is a word the kernel takes with an atomic exchange and
// records under its rank in lock-debug builds (WordLock).

#include "ok/core/types.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/lock.hpp"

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
// it, so it may queue itself again while it runs.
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

// A callback that runs after a grace period (call_rcu).
struct RcuHead
{
    RcuHead* next{nullptr};
    void (*function)(RcuHead* head){nullptr};
    u64 target{0};
    u8 owner{0xff};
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
    bool stop_requested{false};
    bool timer_fired{false};
    u8 owner{0xff};
    u32 generation{0};
    int exit_code{0};
    u64 switches{0};
    KernelTask* ready_next{nullptr};
    KernelTimer timer{};          // Timed waits.
    TaskWaitQueue exit_waiters{}; // Stop and join.
    void* storage{nullptr};       // The glue's allocation cookie (stack run).
    void* tasks{nullptr};         // The BasicKernelTasks it belongs to.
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
    { P::online_mask() } -> std::convertible_to<u32>;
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

// Kernel-owned state of a work queue (allocated by the glue).
struct ModuleWorkQueue
{
    std::atomic<u32> lock{0}; // module_workqueue rank.
    WorkQueueKind kind{WorkQueueKind::ordered};
    u8 owner{0xff};
    bool stopping{false};
    usize workers{0};
    std::array<KernelTask*, work_queue_max_active> worker{};
    std::array<WorkItem*, work_queue_max_active> running{};
    std::array<u64, work_queue_max_active> running_sequence{};
    WorkItem* head{nullptr};
    WorkItem* tail{nullptr};
    u64 sequence{0};
    u64 completed{0};
    TaskWaitQueue idle{}; // Workers wait here for items.
    TaskWaitQueue done{}; // Flushers and cancellers wait here.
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

// Per-CPU RCU reports.
struct alignas(64) RcuCpu
{
    std::atomic<usize> passes{0}; // Quiescent states passed (word-sized: no 64-bit atomics on 32-bit profiles).
    std::atomic<u32> idle{0};     // In an extended quiescent state (idle wait).
    std::atomic<u32> nesting{0};  // Read-side depth (this CPU only).
};

template <TaskRunPolicy Policy, TaskSwitch Switch, TaskPlatform Platform>
class BasicKernelTasks final
{
public:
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
            task.stop_requested = true;
            if (task.state == KernelTaskState::created)
            {
                task.state = KernelTaskState::exited;
                task.exit_code = -4; // -EINTR, as Linux reports for a thread stopped before it ran.
            }
        }
        wake_task(task, false);
        if (auto status = wait(
                task.exit_waiters,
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
        TaskGuard guard(tasks_lock_);
        if (task.state != KernelTaskState::exited)
        {
            return Status::busy("kernel task has not exited");
        }
        for (auto& entry : registry_)
        {
            if (entry == &task)
            {
                entry = nullptr;
            }
        }
        task.state = KernelTaskState::free;
        --statistics_.live;
        return Status::success();
    }

    // The task running on this CPU, or null outside every task.
    [[nodiscard]] KernelTask* current_task() const
    {
        return Platform::cpu() == task_cpu ? current_ : nullptr;
    }

    [[nodiscard]] bool should_stop() const
    {
        const auto* task = current_task();
        return task != nullptr && task->stop_requested;
    }

    // Whether the caller may block or drive a wait.
    [[nodiscard]] bool may_wait() const
    {
        if (Platform::cpu() != task_cpu)
        {
            return true;
        }
        return current_ != nullptr || atomic_depth_ == 0;
    }

    // A task lets every other ready task run once (cond_resched).
    void yield()
    {
        auto* task = current_task();
        if (rcu_cpus_[cpu_index()].nesting.load(std::memory_order_relaxed) != 0)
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
        }
        switch_out(*task);
    }

    // ---- The task CPU's loop ------------------------------------------------------

    // One pass: quiescent state, due timers, ready tasks (at most `budget`
    // switches), grace periods and RCU callbacks. True when it did work.
    bool run_pending(usize budget = 64)
    {
        if (Platform::cpu() != task_cpu || current_ != nullptr || atomic_depth_ != 0)
        {
            return false;
        }
        bool worked = false;
        report_quiescent();
        worked |= run_timers();
        for (usize i = 0; i < budget && run_one(); ++i)
        {
            worked = true;
        }
        poll_grace_period();
        worked |= run_rcu_callbacks();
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
        RcuGuard guard(rcu_lock_);
        return rcu_ready_head_ != nullptr;
    }

    // ---- Waits ------------------------------------------------------------------------

    // Waits until condition(data) holds, the timeout (nanoseconds from now)
    // passes (would_block) or, with an interruptible mode, the task is asked
    // to stop or, outside a task, the platform reports the calling user
    // thread interrupted (interrupted). The condition is checked first on
    // every pass, so a wake that lands with an interruption wins. Blocks a
    // task, drives the task CPU outside a task, spins elsewhere
    // (module-services.md).
    Status wait(TaskWaitQueue& queue, WaitCondition condition, void* data, WaitMode mode, u64 timeout_ns)
    {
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
        if (rcu_cpus_[task_cpu].nesting.load(std::memory_order_relaxed) != 0)
        {
            read_side_blocks_.fetch_add(1, std::memory_order_relaxed);
            return Status::denied("a task may not block inside an RCU read-side section");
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
            else if (mode == WaitMode::interruptible && task->stop_requested)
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
        if (try_lock(mutex))
        {
            return Status::success();
        }
        if (mutex.owner == holder())
        {
            return Status::busy("mutex is already held by this context");
        }
        {
            WaitGuard guard(mutex.waiters.lock);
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
        // The first waiter retries; FIFO wakes keep waiters from starving.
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
        }
        if (earlier && idle_window.earlier(Platform::cpu() != task_cpu))
        {
            Platform::kick(task_cpu);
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
        const bool cancelled = cancel_timer(timer);
        while (running_timer_.load(std::memory_order_acquire) == &timer)
        {
            if (Platform::cpu() == task_cpu)
            {
                return Status::denied("a timer callback cannot wait for itself");
            }
            Platform::relax();
        }
        return cancelled;
    }

    // Owner `owner`'s armed timers (the loader's liveness check).
    [[nodiscard]] usize armed_timers(u8 owner) const
    {
        usize count = 0;
        TimerGuard guard(timers_lock_);
        for (const auto* timer = timers_; timer != nullptr; timer = timer->next)
        {
            count += timer->owner == owner;
        }
        return count;
    }

    // Sleeps `ns` nanoseconds at least.
    Status sleep(u64 ns)
    {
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
            ModuleWorkQueue* queue;
        } ready{&queue};

        for (;;)
        {
            WorkItem* item = nullptr;
            u64 sequence = 0;
            {
                WorkQueueGuard guard(queue.lock);
                if (queue.head != nullptr)
                {
                    item = queue.head;
                    queue.head = item->next;
                    if (queue.head == nullptr)
                    {
                        queue.tail = nullptr;
                    }
                    item->next = nullptr;
                    item->state = WorkState::idle; // It may queue itself again.
                    sequence = item->sequence;
                    queue.running[index] = item;
                    queue.running_sequence[index] = sequence;
                }
                else if (queue.stopping)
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
                        auto* q = static_cast<Ready*>(data)->queue;
                        WorkQueueGuard guard(q->lock);
                        return q->head != nullptr || q->stopping;
                    },
                    &ready,
                    WaitMode::uninterruptible,
                    wait_forever
                ));
                continue;
            }
            item->function(item);
            {
                WorkQueueGuard guard(queue.lock);
                queue.running[index] = nullptr;
                queue.running_sequence[index] = 0;
                ++queue.completed;
            }
            wake_up(queue.done, 0);
        }
    }

    // True when the item was queued (false: it was pending already).
    bool queue_work(ModuleWorkQueue& queue, WorkItem& item)
    {
        {
            WorkQueueGuard guard(queue.lock);
            if (item.state == WorkState::pending || queue.stopping)
            {
                return false;
            }
            item.state = WorkState::pending;
            item.queue = &queue;
            item.sequence = ++queue.sequence;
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
        }
        wake_up(queue.idle, 1);
        return true;
    }

    // Waits until everything queued on `queue` before the call has run.
    Status flush(ModuleWorkQueue& queue)
    {
        struct Flush
        {
            ModuleWorkQueue* queue;
            u64 target;
        } flush{&queue, 0};

        {
            WorkQueueGuard guard(queue.lock);
            flush.target = queue.sequence;
        }
        return wait(
            queue.done,
            [](void* data)
            {
                auto* f = static_cast<Flush*>(data);
                WorkQueueGuard guard(f->queue->lock);
                for (auto* item = f->queue->head; item != nullptr; item = item->next)
                {
                    if (item->sequence <= f->target)
                    {
                        return false;
                    }
                }
                for (usize i = 0; i < f->queue->workers; ++i)
                {
                    if (f->queue->running[i] != nullptr && f->queue->running_sequence[i] <= f->target)
                    {
                        return false;
                    }
                }
                return true;
            },
            &flush,
            WaitMode::uninterruptible,
            wait_forever
        );
    }

    // Waits until `item` is neither pending nor running. True when it had
    // been pending or running.
    Result<bool> flush_work(WorkItem& item)
    {
        auto* queue = item.queue;
        if (queue == nullptr)
        {
            return false;
        }
        if (!busy_item(*queue, item))
        {
            return false;
        }

        struct Flush
        {
            BasicKernelTasks* self;
            ModuleWorkQueue* queue;
            WorkItem* item;
        } flush{this, queue, &item};

        if (auto status = wait(
                queue->done,
                [](void* data)
                {
                    auto* f = static_cast<Flush*>(data);
                    return !f->self->busy_item(*f->queue, *f->item);
                },
                &flush,
                WaitMode::uninterruptible,
                wait_forever
            );
            !status)
        {
            return status;
        }
        return true;
    }

    // Removes a pending item (true) or waits for a running one (false).
    Result<bool> cancel_work_sync(WorkItem& item)
    {
        auto* queue = item.queue;
        if (queue == nullptr)
        {
            return false;
        }
        {
            WorkQueueGuard guard(queue->lock);
            if (item.state == WorkState::pending)
            {
                auto** link = &queue->head;
                WorkItem* previous = nullptr;
                while (*link != nullptr && *link != &item)
                {
                    previous = *link;
                    link = &(*link)->next;
                }
                if (*link == &item)
                {
                    *link = item.next;
                    if (queue->tail == &item)
                    {
                        queue->tail = previous;
                    }
                    item.next = nullptr;
                    item.state = WorkState::idle;
                    return true;
                }
            }
        }
        auto flushed = flush_work(item);
        if (!flushed)
        {
            return flushed.status();
        }
        return false;
    }

    // Drains `queue` and stops its workers; the caller then releases them.
    Status stop_work_queue(ModuleWorkQueue& queue)
    {
        if (auto status = flush(queue); !status)
        {
            return status;
        }
        {
            WorkQueueGuard guard(queue.lock);
            queue.stopping = true;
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
        if (delay_ns == 0)
        {
            return queue_work(queue, work.work);
        }
        {
            WorkQueueGuard guard(queue.lock);
            if (work.work.state == WorkState::pending || queue.stopping)
            {
                return false;
            }
            work.work.state = WorkState::pending; // Pending while the timer runs.
            work.work.queue = &queue;
        }
        work.target = &queue;
        work.timer.callback = &BasicKernelTasks::delayed_timer;
        work.timer.data = this;
        static_cast<void>(arm_timer(work.timer, deadline_after(delay_ns), owner));
        return true;
    }

    // Re-arms pending delayed work for a new delay, or queues it like
    // queue_delayed. True when it was pending before.
    bool modify_delayed(ModuleWorkQueue& queue, DelayedWork& work, u64 delay_ns, u8 owner)
    {
        const bool was = cancel_delayed(work);
        static_cast<void>(queue_delayed(queue, work, delay_ns, owner));
        return was;
    }

    // Disarms delayed work or removes it from its queue. True when it was pending.
    bool cancel_delayed(DelayedWork& work)
    {
        if (cancel_timer(work.timer))
        {
            if (work.target != nullptr)
            {
                WorkQueueGuard guard(work.target->lock);
                work.work.state = WorkState::idle;
            }
            return true;
        }
        if (work.work.queue == nullptr)
        {
            return false;
        }
        auto* queue = work.work.queue;
        WorkQueueGuard guard(queue->lock);
        if (work.work.state != WorkState::pending)
        {
            return false;
        }
        auto** link = &queue->head;
        WorkItem* previous = nullptr;
        while (*link != nullptr && *link != &work.work)
        {
            previous = *link;
            link = &(*link)->next;
        }
        if (*link != &work.work)
        {
            return false; // The timer callback is queueing it right now.
        }
        *link = work.work.next;
        if (queue->tail == &work.work)
        {
            queue->tail = previous;
        }
        work.work.next = nullptr;
        work.work.state = WorkState::idle;
        return true;
    }

    Result<bool> cancel_delayed_sync(DelayedWork& work)
    {
        const bool was = cancel_delayed(work);
        if (auto status = cancel_timer_sync(work.timer); !status)
        {
            return status.status();
        }
        auto running = cancel_work_sync(work.work);
        if (!running)
        {
            return running.status();
        }
        return was || running.value();
    }

    // ---- RCU -----------------------------------------------------------------------------------------

    void read_lock()
    {
        rcu_cpus_[cpu_index()].nesting.fetch_add(1, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    void read_unlock()
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        rcu_cpus_[cpu_index()].nesting.fetch_sub(1, std::memory_order_relaxed);
    }

    // This CPU passed a quiescent state (outside every read-side section).
    void report_quiescent()
    {
        auto& cpu = rcu_cpus_[cpu_index()];
        if (cpu.nesting.load(std::memory_order_relaxed) != 0)
        {
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.passes.fetch_add(1, std::memory_order_release);
    }

    // Around an idle wait: an extended quiescent state.
    void enter_idle()
    {
        auto& cpu = rcu_cpus_[cpu_index()];
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.idle.store(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void leave_idle()
    {
        auto& cpu = rcu_cpus_[cpu_index()];
        cpu.idle.store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.passes.fetch_add(1, std::memory_order_release);
    }

    // Queues `head` to run function(head) after the next full grace period.
    void call_rcu(RcuHead& head, void (*function)(RcuHead*), u8 owner)
    {
        head.function = function;
        head.owner = owner;
        head.next = nullptr;
        RcuGuard guard(rcu_lock_);
        head.target = request_locked();
        ++rcu_callbacks_queued_;
        if (rcu_tail_ != nullptr)
        {
            rcu_tail_->next = &head;
        }
        else
        {
            rcu_head_ = &head;
        }
        rcu_tail_ = &head;
    }

    // Waits for a full grace period.
    Status synchronize_rcu()
    {
        u64 target;
        {
            RcuGuard guard(rcu_lock_);
            target = request_locked();
        }

        struct Period
        {
            BasicKernelTasks* self;
            u64 target;
        } period{this, target};

        report_quiescent();
        return wait(
            rcu_waiters_,
            [](void* data)
            {
                auto* p = static_cast<Period*>(data);
                p->self->poll_grace_period();
                RcuGuard guard(p->self->rcu_lock_);
                return p->self->rcu_completed_ >= p->target;
            },
            &period,
            WaitMode::uninterruptible,
            wait_forever
        );
    }

    // Waits until every callback queued before the call has run.
    Status rcu_barrier()
    {
        u64 target;
        {
            RcuGuard guard(rcu_lock_);
            target = rcu_callbacks_queued_;
        }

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
                RcuGuard guard(b->self->rcu_lock_);
                return b->self->rcu_callbacks_run_ >= b->target;
            },
            &barrier,
            WaitMode::uninterruptible,
            wait_forever
        );
    }

    // Callbacks of `owner` that have not run yet (the loader's liveness check).
    [[nodiscard]] usize pending_callbacks(u8 owner) const
    {
        usize count = 0;
        RcuGuard guard(rcu_lock_);
        for (const auto* head = rcu_head_; head != nullptr; head = head->next)
        {
            count += head->owner == owner;
        }
        for (const auto* head = rcu_ready_head_; head != nullptr; head = head->next)
        {
            count += head->owner == owner;
        }
        return count;
    }

    // Advances the grace-period state; any CPU may call it.
    void poll_grace_period()
    {
        bool completed = false;
        {
            RcuGuard guard(rcu_lock_);
            if (rcu_active_ && period_passed_locked())
            {
                rcu_active_ = false;
                ++rcu_completed_;
                ++statistics_.grace_periods;
                completed = true;
                // Callbacks whose period is over move to the ready list.
                while (rcu_head_ != nullptr && rcu_head_->target <= rcu_completed_)
                {
                    auto* head = rcu_head_;
                    rcu_head_ = head->next;
                    if (rcu_head_ == nullptr)
                    {
                        rcu_tail_ = nullptr;
                    }
                    head->next = nullptr;
                    if (rcu_ready_tail_ != nullptr)
                    {
                        rcu_ready_tail_->next = head;
                    }
                    else
                    {
                        rcu_ready_head_ = head;
                    }
                    rcu_ready_tail_ = head;
                }
            }
            if (!rcu_active_ && rcu_requested_ > rcu_completed_)
            {
                start_period_locked();
            }
        }
        if (completed)
        {
            wake_up(rcu_waiters_, 0);
        }
    }

    [[nodiscard]] u64 grace_periods() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_completed_;
    }

    [[nodiscard]] KernelTaskStatistics statistics() const
    {
        auto copy = statistics_;
        copy.read_side_blocks = read_side_blocks_.load(std::memory_order_relaxed);
        return copy;
    }

private:
    using TaskGuard = typename smp::FineLock<smp::LockRank::module_tasks>::Guard;
    using TimerGuard = typename smp::FineLock<smp::LockRank::module_timers>::Guard;
    using RcuGuard = typename smp::FineLock<smp::LockRank::module_rcu>::Guard;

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
        return &rcu_cpus_[cpu_index()];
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

    // A delayed item's timer: the item is pending already; append it.
    static void delayed_timer(KernelTimer* timer)
    {
        auto* self = static_cast<BasicKernelTasks*>(timer->data);
        auto* work = reinterpret_cast<DelayedWork*>(reinterpret_cast<std::byte*>(timer) - offsetof(DelayedWork, timer));
        auto* queue = work->target;
        {
            WorkQueueGuard guard(queue->lock);
            auto& item = work->work;
            item.sequence = ++queue->sequence;
            item.next = nullptr;
            if (queue->tail != nullptr)
            {
                queue->tail->next = &item;
            }
            else
            {
                queue->head = &item;
            }
            queue->tail = &item;
        }
        self->wake_up(queue->idle, 1);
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
        report_quiescent();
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
            wake_up(task->exit_waiters, 0);
        }
        return true;
    }

    static bool exited_condition(void* data)
    {
        return static_cast<KernelTask*>(data)->state == KernelTaskState::exited;
    }

    Status wait_outside_task(WaitCondition condition, void* data, WaitMode mode, u64 deadline)
    {
        const bool task_cpu_here = Platform::cpu() == task_cpu;
        if (task_cpu_here && atomic_depth_ != 0)
        {
            return Status::denied("cannot wait in atomic context");
        }
        if (rcu_cpus_[cpu_index()].nesting.load(std::memory_order_relaxed) != 0)
        {
            read_side_blocks_.fetch_add(1, std::memory_order_relaxed);
            return Status::denied("cannot wait inside an RCU read-side section");
        }
        for (;;)
        {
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
                if (!run_pending(1))
                {
                    Platform::relax();
                }
            }
            else
            {
                report_quiescent();
                poll_grace_period();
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
            timer->callback(timer);
            --atomic_depth_;
            {
                TimerGuard guard(timers_lock_);
                if (timer->state == TimerState::running)
                {
                    timer->state = TimerState::idle;
                }
                running_timer_.store(nullptr, std::memory_order_release);
            }
            ++statistics_.timers_fired;
            fired = true;
        }
    }

    [[nodiscard]] bool busy_item(ModuleWorkQueue& queue, const WorkItem& item)
    {
        WorkQueueGuard guard(queue.lock);
        if (item.state == WorkState::pending)
        {
            return true;
        }
        for (usize i = 0; i < queue.workers; ++i)
        {
            if (queue.running[i] == &item)
            {
                return true;
            }
        }
        return false;
    }

    // The grace period that starts after now: its number.
    u64 request_locked()
    {
        const u64 target = rcu_active_ ? rcu_completed_ + 2 : rcu_completed_ + 1;
        if (rcu_requested_ < target)
        {
            rcu_requested_ = target;
        }
        return target;
    }

    void start_period_locked()
    {
        rcu_active_ = true;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const u32 online = Platform::online_mask();
        for (usize cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            rcu_snapshot_[cpu] = rcu_cpus_[cpu].passes.load(std::memory_order_acquire);
            rcu_snapshot_idle_[cpu] =
                (online & (u32{1} << cpu)) == 0 || rcu_cpus_[cpu].idle.load(std::memory_order_relaxed) != 0;
        }
    }

    [[nodiscard]] bool period_passed_locked() const
    {
        const u32 online = Platform::online_mask();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (usize cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if ((online & (u32{1} << cpu)) == 0 || rcu_snapshot_idle_[cpu])
            {
                continue;
            }
            if (rcu_cpus_[cpu].idle.load(std::memory_order_relaxed) != 0)
            {
                continue;
            }
            if (rcu_cpus_[cpu].passes.load(std::memory_order_acquire) == rcu_snapshot_[cpu])
            {
                return false;
            }
        }
        return true;
    }

    bool run_rcu_callbacks()
    {
        bool ran = false;
        for (;;)
        {
            RcuHead* head;
            {
                RcuGuard guard(rcu_lock_);
                head = rcu_ready_head_;
                if (head == nullptr)
                {
                    break;
                }
                rcu_ready_head_ = head->next;
                if (rcu_ready_head_ == nullptr)
                {
                    rcu_ready_tail_ = nullptr;
                }
                head->next = nullptr;
            }
            ++atomic_depth_;
            head->function(head);
            --atomic_depth_;
            {
                RcuGuard guard(rcu_lock_);
                ++rcu_callbacks_run_;
            }
            ++statistics_.rcu_callbacks;
            ran = true;
        }
        if (ran)
        {
            wake_up(rcu_waiters_, 0);
        }
        return ran;
    }

    mutable smp::FineLock<smp::LockRank::module_tasks> tasks_lock_{};
    mutable smp::FineLock<smp::LockRank::module_timers> timers_lock_{};
    mutable smp::FineLock<smp::LockRank::module_rcu> rcu_lock_{};
    Policy policy_{};
    TaskContext runner_{};
    KernelTask* current_{nullptr};
    usize atomic_depth_{0};
    u32 next_generation_{1};
    std::array<KernelTask*, kernel_task_max> registry_{};
    KernelTimer* timers_{nullptr};
    std::atomic<KernelTimer*> running_timer_{nullptr};
    // RCU.
    mutable std::array<RcuCpu, smp::max_cpus> rcu_cpus_{};
    std::array<usize, smp::max_cpus> rcu_snapshot_{};
    std::array<bool, smp::max_cpus> rcu_snapshot_idle_{};
    bool rcu_active_{false};
    u64 rcu_completed_{0};
    u64 rcu_requested_{0};
    u64 rcu_callbacks_queued_{0};
    u64 rcu_callbacks_run_{0};
    RcuHead* rcu_head_{nullptr};
    RcuHead* rcu_tail_{nullptr};
    RcuHead* rcu_ready_head_{nullptr};
    RcuHead* rcu_ready_tail_{nullptr};
    TaskWaitQueue rcu_waiters_{};
    KernelTaskStatistics statistics_{};
    std::atomic<usize> read_side_blocks_{0};
};

} // namespace ok::sched
