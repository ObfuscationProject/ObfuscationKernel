// Blocking kernel contexts for native modules (ok/sched/kernel_tasks.hpp, GPU
// plan K1 rows 8 to 11) on the host: tasks on ucontext stacks behind the
// TaskSwitch concept, the host clock behind TaskPlatform, whose per-CPU
// interrupted flags stand in for the calling thread of a module call that
// must take a signal (GPU plan K2, module-files.md "Signals"). The main thread is
// the task CPU (CPU 0) outside any task; in the race build, host threads are
// further CPUs that wake tasks, contend for mutexes and read RCU-protected
// data while tasks update it. scope=model: no kernel stack switch, timer
// interrupt or IPI runs here; the in-guest module-tasks test point is the
// execution check.

#include "ok/sched/kernel_tasks.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/return_work.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

#include <ucontext.h>
#if defined(__SANITIZE_THREAD__)
#include <sanitizer/tsan_interface.h>
#endif
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"
#endif

using namespace ok;
using namespace ok::sched;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{

constexpr usize stack_size = 256 * 1024;

// A context is a HostedContext the TaskContext's sp points to. The thread
// sanitizer follows a stack switch only when it is told of it.
struct HostedContext : ucontext_t
{
    void* fiber{nullptr};
};

struct HostedSwitch
{
    static HostedContext* context_of(TaskContext& context)
    {
        if (context.sp == 0)
        {
            context.sp = reinterpret_cast<uptr>(new HostedContext{});
        }
        return reinterpret_cast<HostedContext*>(context.sp);
    }

    static void free(TaskContext& context)
    {
        auto* hosted = reinterpret_cast<HostedContext*>(context.sp);
#if defined(__SANITIZE_THREAD__)
        __tsan_destroy_fiber(hosted->fiber);
#endif
        delete hosted;
    }

    static void entry(unsigned high, unsigned low, unsigned fhigh, unsigned flow)
    {
        auto* argument = reinterpret_cast<void*>((std::uintptr_t{high} << 32) | low);
        auto* start = reinterpret_cast<void (*)(void*)>((std::uintptr_t{fhigh} << 32) | flow);
        start(argument);
        std::abort();
    }

    static void prepare(TaskContext& to, uptr top, void (*start)(void*), void* argument)
    {
        auto* context = context_of(to);
#if defined(__SANITIZE_THREAD__)
        context->fiber = __tsan_create_fiber(0);
#endif
        CHECK(getcontext(context) == 0);
        context->uc_stack.ss_sp = reinterpret_cast<void*>(top - stack_size + 64);
        context->uc_stack.ss_size = stack_size - 64;
        context->uc_link = nullptr;
        const auto a = reinterpret_cast<std::uintptr_t>(argument);
        const auto f = reinterpret_cast<std::uintptr_t>(start);
        makecontext(
            context,
            reinterpret_cast<void (*)()>(&entry),
            4,
            static_cast<unsigned>(a >> 32),
            static_cast<unsigned>(a),
            static_cast<unsigned>(f >> 32),
            static_cast<unsigned>(f)
        );
    }

    static void switch_to(TaskContext& from, TaskContext& to)
    {
        auto *leaving = context_of(from), *entering = context_of(to);
#if defined(__SANITIZE_THREAD__)
        leaving->fiber = __tsan_get_current_fiber();
        __tsan_switch_to_fiber(entering->fiber, 0);
#endif
        CHECK(swapcontext(leaving, entering) == 0);
    }
};

static_assert(TaskSwitch<HostedSwitch>);

struct ModelPlatform
{
    static constexpr bool concurrent = true;
    static inline std::atomic<u64> kicks{0};

    static u64 now_ns()
    {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count()
        );
    }

    static smp::CpuId cpu()
    {
        return smp::current_cpu();
    }

    static void kick()
    {
        kick(0);
    }

    static void kick(smp::CpuId)
    {
        kicks.fetch_add(1);
    }

    static inline std::atomic<bool> relaxed{};
    static inline std::atomic<usize> progress{};
    static inline thread_local void (*admit)(usize, u64){};

    static usize observe()
    {
        return progress.load();
    }

    static void notify()
    {
        ++progress;
    }

    static void await(usize expected, u64 deadline)
    {
        if (admit)
        {
            admit(expected, deadline);
        }
        relax();
    }

    static void relax()
    {
        if (cpu() == 1)
        {
            relaxed = true;
        }
        std::this_thread::yield();
    }

    static void synchronize_code()
    {
    }

    // Per CPU: the module call this CPU runs has a signal to take.
    static inline std::atomic<u32> interrupted_cpus{0};

    static bool interrupted()
    {
        return (interrupted_cpus.load() & (u32{1} << smp::current_cpu())) != 0;
    }
};

static_assert(TaskPlatform<ModelPlatform>);

void interrupt_cpu(smp::CpuId cpu, bool on)
{
    if (on)
    {
        ModelPlatform::interrupted_cpus.fetch_or(u32{1} << cpu);
    }
    else
    {
        ModelPlatform::interrupted_cpus.fetch_and(~(u32{1} << cpu));
    }
}

using Tasks = BasicKernelTasks<FifoTaskPolicy, HostedSwitch, ModelPlatform>;
smp::RcuState<ModelPlatform> model_state;
smp::BasicRcu<ModelPlatform> domain{model_state};
Tasks tasks{domain};

struct Owned
{
    KernelTask task{};
    void* stack{nullptr};
};

// A record without storage of its own is used again after its task was stopped.
void record_reused()
{
    alignas(64) static std::byte stack[stack_size];
    static KernelTask task{};
    const auto entry = [](void*) { return tasks.should_stop() ? 1 : 2; };
    for (unsigned i = 0; i < 2; ++i)
    {
        CHECK(
            tasks.create(task, reinterpret_cast<uptr>(stack), sizeof(stack), entry, nullptr, i ? "b" : "long", 1, &task)
        );
        CHECK(!task.name[1] == (i == 1) && !task.stop_requested.load());
        CHECK(tasks.wake(task));
        if (i)
        {
            CHECK(tasks.run_pending());
        }
        const auto code = tasks.stop(task);
        CHECK(code && code.value() == (i ? 2 : 1) && tasks.release(task));
        HostedSwitch::free(task.context);
        task.context = {};
    }
}

KernelTask& spawn(KernelTaskEntry entry, void* argument, std::string_view name = "model")
{
    auto* owned = new Owned{};
    owned->stack = std::aligned_alloc(64, stack_size);
    CHECK(owned->stack != nullptr);
    CHECK(tasks.create(owned->task, reinterpret_cast<uptr>(owned->stack), stack_size, entry, argument, name, 1, owned));
    return owned->task;
}

int finish(KernelTask& task)
{
    auto code = tasks.stop(task);
    CHECK(code);
    CHECK(tasks.release(task));
    auto* owned = static_cast<Owned*>(task.storage);
    HostedSwitch::free(task.context);
    std::free(owned->stack);
    delete owned;
    return code.value();
}

u64 now()
{
    return ModelPlatform::now_ns();
}

constexpr u64 ms = 1'000'000;

// Drives the task CPU until `condition` holds.
template <typename Condition>
void drive(Condition condition)
{
    while (!condition())
    {
        if (!tasks.run_pending())
        {
            std::this_thread::yield();
        }
    }
}

// The same, one task switch at a time, to stop inside a work function.
template <typename Condition>
void step(Condition condition)
{
    while (!condition())
    {
        static_cast<void>(tasks.run_pending(1));
    }
}

// ---- Tasks and wait queues ----------------------------------------------------

void lifecycle()
{
    auto& returns = spawn([](void*) { return 7; }, nullptr, "returns");
    CHECK(tasks.known(&returns) && returns.state == KernelTaskState::created);
    smp::return_work[0].begin();
    CHECK(tasks.wake(returns) && returns.state == KernelTaskState::ready);
    CHECK(smp::return_work[0].pending());
    drive([&] { return returns.state == KernelTaskState::exited; });
    CHECK(finish(returns) == 7);
    // A task stopped before it ran never runs.
    static bool ran = false;
    auto& never = spawn(
        [](void*)
        {
            ran = true;
            return 1;
        },
        nullptr
    );
    CHECK(finish(never) == -4 && !ran);
    CHECK(tasks.statistics().live == 0 && tasks.statistics().canary_failures == 0);
}

struct Flag
{
    TaskWaitQueue queue{};
    std::atomic<bool> set{false};
    Status result{};
    u64 waited{0};
};

void wait_queues()
{
    static Flag flag;
    auto& waiter = spawn(
        [](void*)
        {
            flag.result = tasks.wait(
                flag.queue,
                [](void*) { return flag.set.load(); },
                nullptr,
                WaitMode::uninterruptible,
                wait_forever
            );
            return 3;
        },
        nullptr
    );
    tasks.wake(waiter);
    drive([&] { return flag.queue.head != nullptr; });
    CHECK(waiter.state == KernelTaskState::blocked);
    // A wake without the condition puts it back to sleep.
    CHECK(tasks.wake_up(flag.queue, 0) == 1);
    drive([&] { return flag.queue.head != nullptr && waiter.state == KernelTaskState::blocked; });
    flag.set = true;
    CHECK(tasks.wake_up(flag.queue, 0) == 1);
    drive([&] { return waiter.state == KernelTaskState::exited; });
    CHECK(flag.result && finish(waiter) == 3);

    // Timed wait from a task: at least the timeout.
    static Flag timed;
    auto& sleeper = spawn(
        [](void*)
        {
            const u64 start = now();
            timed.result =
                tasks.wait(timed.queue, [](void*) { return false; }, nullptr, WaitMode::uninterruptible, 20 * ms);
            timed.waited = now() - start;
            return 0;
        },
        nullptr
    );
    tasks.wake(sleeper);
    idle_window.begin();
    CHECK(tasks.run_pending(1));
    CHECK(!idle_window.valid() && tasks.next_timer_deadline() == sleeper.timer.deadline);
    idle_window.end();
    drive([&] { return sleeper.state == KernelTaskState::exited; });
    CHECK(timed.result.code() == StatusCode::would_block && timed.waited >= 20 * ms);
    CHECK(timed.queue.head == nullptr);
    finish(sleeper);

    // Interruptible wait ended by stop.
    static Flag interrupted;
    auto& stoppable = spawn(
        [](void*)
        {
            interrupted.result = tasks.wait(
                interrupted.queue,
                [](void*) { return false; },
                nullptr,
                WaitMode::interruptible,
                wait_forever
            );
            return tasks.should_stop() ? 11 : 12;
        },
        nullptr
    );
    tasks.wake(stoppable);
    drive([&] { return stoppable.state == KernelTaskState::blocked; });
    CHECK(finish(stoppable) == 11 && interrupted.result.code() == StatusCode::interrupted);

    // A non-task wait on the task CPU drives the tasks it waits for.
    static Flag driven;
    auto& setter = spawn(
        [](void*)
        {
            CHECK(tasks.sleep(5 * ms));
            driven.set = true;
            tasks.wake_up(driven.queue, 0);
            return 0;
        },
        nullptr
    );
    tasks.wake(setter);
    const u64 start = now();
    CHECK(tasks.wait(
        driven.queue,
        [](void*) { return driven.set.load(); },
        nullptr,
        WaitMode::uninterruptible,
        wait_forever
    ));
    CHECK(now() - start >= 5 * ms && tasks.statistics().drives > 0);
    drive([&] { return setter.state == KernelTaskState::exited; });
    finish(setter);
    // A remote wake after the last false sample vetoes a non-task halt.
    static Flag raced;
    static bool admitted{};
    ModelPlatform::admit = [](usize expected, u64 deadline)
    {
        CHECK(!admitted && deadline == wait_forever && expected != ModelPlatform::observe());
        admitted = true;
    };
    CHECK(tasks.wait(
        raced.queue,
        [](void*)
        {
            if (raced.set)
            {
                return true;
            }
            const smp::ScopedHostedCpu other(1);
            raced.set = true;
            CHECK(!tasks.wake_up(raced.queue, 0));
            return false;
        },
        nullptr,
        WaitMode::uninterruptible,
        wait_forever
    ));
    CHECK(admitted);
    ModelPlatform::admit = nullptr;
    // Timeout outside a task.
    CHECK(
        tasks.wait(
                 driven.queue,
                 [](void*) { return false; },
                 nullptr,
                 WaitMode::uninterruptible,
                 3 * ms
        )
            .code()
        == StatusCode::would_block
    );
    CHECK(
        tasks.wait(driven.queue, nullptr, nullptr, WaitMode::uninterruptible, 0).code() == StatusCode::invalid_argument
    );
}

// ---- Mutexes and completions -----------------------------------------------------

KernelMutex shared_mutex;
u32 shared_counter = 0;

int increment(void*)
{
    for (int i = 0; i < 100; ++i)
    {
        CHECK(tasks.lock(shared_mutex, WaitMode::uninterruptible));
        const u32 seen = shared_counter;
        tasks.yield(); // The other task runs while this one holds the mutex.
        shared_counter = seen + 1;
        CHECK(tasks.unlock(shared_mutex));
    }
    return 0;
}

void mutexes()
{
    auto& a = spawn(&increment, nullptr);
    auto& b = spawn(&increment, nullptr);
    tasks.wake(a);
    tasks.wake(b);
    drive([&] { return a.state == KernelTaskState::exited && b.state == KernelTaskState::exited; });
    CHECK(shared_counter == 200 && shared_mutex.contentions > 0 && shared_mutex.owner == nullptr);
    finish(a);
    finish(b);
    // Ownership: unlock by a non-owner is refused; relocking is refused.
    CHECK(tasks.try_lock(shared_mutex) && !tasks.try_lock(shared_mutex));
    CHECK(tasks.lock(shared_mutex, WaitMode::uninterruptible).code() == StatusCode::busy);
    static KernelMutex held;
    auto& holder = spawn(
        [](void*)
        {
            CHECK(tasks.lock(held, WaitMode::uninterruptible));
            CHECK(tasks.sleep(2 * ms));
            CHECK(tasks.unlock(held));
            return 0;
        },
        nullptr
    );
    tasks.wake(holder);
    drive([&] { return held.owner != nullptr; });
    CHECK(tasks.unlock(held).code() == StatusCode::denied);
    // A non-task lock on the task CPU drives the holder until it unlocks.
    CHECK(tasks.lock(held, WaitMode::uninterruptible) && tasks.unlock(held));
    finish(holder);
    CHECK(tasks.unlock(shared_mutex));
}

// An unlock wakes a task to retry. A new contender can get there first.
void mutex_retry()
{
    KernelMutex mutex{};
    CHECK(tasks.try_lock(mutex));
    auto& waiter = spawn(
        [](void* data)
        {
            auto& lock = *static_cast<KernelMutex*>(data);
            CHECK(tasks.lock(lock, WaitMode::interruptible));
            CHECK(tasks.unlock(lock));
            return 1;
        },
        &mutex
    );
    CHECK(tasks.wake(waiter));
    for (int round = 0; round < 8; ++round)
    {
        CHECK(tasks.run_pending(1) && waiter.state == KernelTaskState::blocked);
        CHECK(tasks.unlock(mutex) && waiter.state == KernelTaskState::ready);
        CHECK(tasks.try_lock(mutex));
    }
    CHECK(tasks.unlock(mutex) && tasks.run_pending(1));
    CHECK(finish(waiter) == 1 && !mutex.owner && !mutex.waiters.head);
}

void completions()
{
    static Completion done;
    static std::atomic<int> woke{0};
    KernelTaskEntry waiter = [](void*)
    {
        CHECK(tasks.wait_for(done, WaitMode::uninterruptible, wait_forever));
        woke.fetch_add(1);
        return 0;
    };
    auto& a = spawn(waiter, nullptr);
    auto& b = spawn(waiter, nullptr);
    tasks.wake(a);
    tasks.wake(b);
    drive([&] { return a.state == KernelTaskState::blocked && b.state == KernelTaskState::blocked; });
    tasks.complete(done, false);
    drive([&] { return woke.load() == 1; });
    CHECK(tasks.run_pending() || true);
    CHECK(woke.load() == 1);
    tasks.complete(done, true);
    drive([&] { return woke.load() == 2; });
    finish(a);
    finish(b);
    CHECK(tasks.try_wait(done) && tasks.try_wait(done)); // complete_all stays done.
    static Completion never;
    CHECK(tasks.wait_for(never, WaitMode::uninterruptible, 2 * ms).code() == StatusCode::would_block);
    CHECK(!tasks.try_wait(never));
}

// ---- Interruptible waits outside a task (module-files.md "Signals") -------------------

struct Countdown
{
    TaskWaitQueue queue{};
    int passes{0}; // Passes before the signal arrives.
    int evaluated{0};
    bool condition{false};
};

void interruptions()
{
    // A wait queue: the signal arrives on the third pass; the condition never holds.
    static Countdown late;
    const auto arriving = [](void*)
    {
        if (++late.evaluated == late.passes)
        {
            interrupt_cpu(0, true);
        }
        return late.condition;
    };
    late.passes = 3;
    CHECK(
        tasks.wait(late.queue, arriving, nullptr, WaitMode::interruptible, wait_forever).code()
        == StatusCode::interrupted
    );
    CHECK(late.evaluated == 3);
    // An uninterruptible wait ignores it and times out.
    CHECK(
        tasks.wait(late.queue, arriving, nullptr, WaitMode::uninterruptible, 3 * ms).code() == StatusCode::would_block
    );
    // The condition is evaluated first: a wake that lands with the signal wins.
    late.condition = true;
    CHECK(tasks.wait(late.queue, arriving, nullptr, WaitMode::interruptible, wait_forever));
    interrupt_cpu(0, false);

    // A completion: an interrupted wait consumes nothing; the next wait gets it.
    static Completion done;
    interrupt_cpu(0, true);
    CHECK(tasks.wait_for(done, WaitMode::interruptible, wait_forever).code() == StatusCode::interrupted);
    tasks.complete(done, false);
    CHECK(done.done == 1);
    // Completed and interrupted at once: the completion is consumed (success).
    CHECK(tasks.wait_for(done, WaitMode::interruptible, wait_forever) && done.done == 0);
    tasks.complete(done, false);
    CHECK(tasks.wait_for(done, WaitMode::uninterruptible, wait_forever) && done.done == 0);
    interrupt_cpu(0, false);

    // A mutex a task holds: an interrupted lock leaves it to its holder and
    // takes nothing; the holder's unlock lets the next lock in.
    static KernelMutex held;
    static std::atomic<bool> release{false};
    auto& holder = spawn(
        [](void*)
        {
            CHECK(tasks.lock(held, WaitMode::uninterruptible));
            while (!release.load())
            {
                tasks.yield();
            }
            CHECK(tasks.unlock(held));
            return 0;
        },
        nullptr
    );
    tasks.wake(holder);
    drive([&] { return held.owner != nullptr; });
    const void* const owner = held.owner;
    // The signal arrives while the lock drives the holder.
    static KernelTimer arrival;
    arrival.callback = [](KernelTimer*) { interrupt_cpu(0, true); };
    tasks.arm_timer(arrival, now() + 2 * ms, 1);
    CHECK(tasks.lock(held, WaitMode::interruptible).code() == StatusCode::interrupted);
    CHECK(held.owner == owner && held.contentions > 0);
    interrupt_cpu(0, false);
    release = true;
    CHECK(tasks.lock(held, WaitMode::interruptible) && held.owner != owner && tasks.unlock(held));
    drive([&] { return holder.state == KernelTaskState::exited; });
    finish(holder);

    // A task's wait ignores the platform: a task ends an interruptible wait
    // only when asked to stop.
    static Flag task_flag;
    task_flag.set = false;
    auto& waiting = spawn(
        [](void*)
        {
            task_flag.result = tasks.wait(
                task_flag.queue,
                [](void*) { return task_flag.set.load(); },
                nullptr,
                WaitMode::interruptible,
                wait_forever
            );
            return 0;
        },
        nullptr
    );
    tasks.wake(waiting);
    drive([&] { return waiting.state == KernelTaskState::blocked; });
    interrupt_cpu(0, true);
    for (int i = 0; i < 8; ++i)
    {
        static_cast<void>(tasks.run_pending());
    }
    CHECK(waiting.state == KernelTaskState::blocked);
    interrupt_cpu(0, false);
    task_flag.set = true;
    tasks.wake_up(task_flag.queue, 0);
    drive([&] { return waiting.state == KernelTaskState::exited; });
    CHECK(task_flag.result);
    finish(waiting);
}

// ---- Timers ---------------------------------------------------------------------------

// A storage call can keep CPU 0 away from the timer pass for many ticks.
void late_timer()
{
    static u64 elapsed{};
    static u64 jump{};

    struct Clock : ModelPlatform
    {
        static u64 now_ns()
        {
            const auto value = elapsed;
            elapsed += jump;
            jump = 0;
            return value;
        }
    };

    BasicKernelTasks<FifoTaskPolicy, HostedSwitch, Clock, decltype(domain)> loop{domain};
    u64 fired{};
    KernelTimer timer{};
    timer.data = &fired;
    timer.callback = [](KernelTimer* t) { *static_cast<u64*>(t->data) = Clock::now_ns(); };
    CHECK(!loop.arm_timer(timer, 10 * ms, 2));
    elapsed = 10 * ms - 1;
    loop.run_pending();
    CHECK(!fired);
    elapsed = 300 * ms;
    CHECK(loop.pending() && !fired);
    CHECK(loop.run_pending() && fired == elapsed && loop.statistics().timers_fired == 1);

    // The CPU stalls between calculating the sleep deadline and checking
    // it. Both deadlines pass without a timer dispatch.
    struct Signal
    {
        decltype(loop)* tasks;
        Completion done{};
    } signal{&loop};

    timer.data = &signal;
    timer.callback = [](KernelTimer* t)
    {
        auto& event = *static_cast<Signal*>(t->data);
        event.tasks->complete(event.done, false);
    };
    CHECK(!loop.arm_timer(timer, elapsed + 10 * ms, 2));
    jump = 100 * ms;
    CHECK(loop.sleep(30 * ms));
    CHECK(loop.armed_timers(2) == 1 && !loop.try_wait(signal.done));
    CHECK(loop.wait_for(signal.done, WaitMode::uninterruptible, 1000 * ms));
    const auto cancelled = loop.cancel_timer_sync(timer);
    CHECK(cancelled && !cancelled.value() && loop.statistics().timers_fired == 2);
}

void timers()
{
    static std::vector<int> order;
    static std::array<KernelTimer, 3> timer{};
    for (int i = 0; i < 3; ++i)
    {
        timer[i].callback = [](KernelTimer* t)
        { order.push_back(static_cast<int>(reinterpret_cast<intptr_t>(t->data))); };
        timer[i].data = reinterpret_cast<void*>(static_cast<intptr_t>(i));
    }
    const u64 base = now();
    CHECK(!tasks.arm_timer(timer[0], base + 6 * ms, 2));
    smp::return_work[0].begin();
    const auto kicks = ModelPlatform::kicks.load();
    idle_window.begin();
    CHECK(tasks.next_timer_deadline() == base + 6 * ms && idle_window.valid());
    {
        const smp::ScopedHostedCpu remote{1};
        CHECK(!tasks.arm_timer(timer[1], base + 2 * ms, 2));
    }
    CHECK(!idle_window.valid() && ModelPlatform::kicks == kicks + 1);
    idle_window.end();
    CHECK(smp::return_work[0].pending());
    smp::return_work[0].begin();
    CHECK(tasks.arm_timer(timer[1], base + 2 * ms, 2));
    CHECK(smp::return_work[0].pending());
    smp::return_work[0].begin();
    CHECK(!tasks.arm_timer(timer[2], base + 4 * ms, 2));
    CHECK(!smp::return_work[0].pending());
    CHECK(tasks.next_timer_deadline() == base + 2 * ms);
    CHECK(tasks.armed_timers(2) == 3);
    CHECK(tasks.arm_timer(timer[2], base + 3 * ms, 2)); // Re-armed.
    CHECK(tasks.cancel_timer(timer[0]) && !tasks.cancel_timer(timer[0]));
    drive([&] { return order.size() == 2; });
    CHECK(order[0] == 1 && order[1] == 2 && now() - base >= 3 * ms);
    CHECK(tasks.next_timer_deadline() == ~u64{0});
    CHECK(tasks.armed_timers(2) == 0 && timer[1].state == TimerState::idle);
    CHECK(tasks.cancel_timer_sync(timer[1]) && !tasks.cancel_timer_sync(timer[1]).value());
    // A callback may not wait.
    static Status inside{};
    static KernelTimer waits{};
    waits.callback = [](KernelTimer*) { inside = tasks.sleep(1 * ms); };
    tasks.arm_timer(waits, now(), 2);
    drive([&] { return waits.state == TimerState::idle && tasks.statistics().timers_fired >= 3; });
    CHECK(inside.code() == StatusCode::denied);
    // Sleeping outside a task, on the task CPU.
    const u64 start = now();
    CHECK(tasks.sleep(4 * ms) && now() - start >= 4 * ms);
}

// ---- Work queues -----------------------------------------------------------------------

struct Worker
{
    ModuleWorkQueue* queue;
    usize index;
};

ModuleWorkQueue* make_queue(WorkQueueKind kind, usize workers)
{
    auto* queue = new ModuleWorkQueue{};
    std::array<KernelTask*, work_queue_max_active> created{};
    for (usize i = 0; i < workers; ++i)
    {
        auto* argument = new Worker{queue, i};
        created[i] = &spawn(
            [](void* data)
            {
                auto* worker = static_cast<Worker*>(data);
                return tasks.run_worker(*worker->queue, worker->index);
            },
            argument,
            "worker"
        );
    }
    CHECK(tasks.start_work_queue(*queue, kind, {created.data(), workers}, 3));
    return queue;
}

void free_queue(ModuleWorkQueue* queue)
{
    for (usize i = 0; i < queue->workers; ++i)
    {
        CHECK(tasks.release(*queue->worker[i]));
        auto* owned = static_cast<Owned*>(queue->worker[i]->storage);
        delete static_cast<Worker*>(owned->task.argument);
        HostedSwitch::free(owned->task.context);
        std::free(owned->stack);
        delete owned;
    }
    delete queue;
}

void destroy_queue(ModuleWorkQueue* queue)
{
    CHECK(tasks.stop_work_queue(*queue));
    free_queue(queue);
}

std::vector<int> ran_items;

void record(WorkItem* item)
{
    CHECK(tasks.sleep(1 * ms)); // Items may sleep.
    ran_items.push_back(static_cast<int>(reinterpret_cast<intptr_t>(item->data)));
}

void work_queues()
{
    // Ordered: one at a time, in queueing order.
    auto* ordered = make_queue(WorkQueueKind::ordered, 1);
    std::array<WorkItem, 6> items{};
    for (int i = 0; i < 6; ++i)
    {
        items[i].function = &record;
        items[i].data = reinterpret_cast<void*>(static_cast<intptr_t>(i));
        CHECK(tasks.queue_work(*ordered, items[i]));
    }
    CHECK(!tasks.queue_work(*ordered, items[0])); // Pending already.
    CHECK(tasks.flush(*ordered));
    CHECK(ran_items.size() == 6);
    for (int i = 0; i < 6; ++i)
    {
        CHECK(ran_items[i] == i);
    }
    // cancel_work_sync of a pending item.
    ran_items.clear();
    WorkItem blocker{}, victim{};
    static Completion gate;
    blocker.function = [](WorkItem*) { CHECK(tasks.wait_for(gate, WaitMode::uninterruptible, wait_forever)); };
    victim.function = &record;
    CHECK(tasks.queue_work(*ordered, blocker) && tasks.queue_work(*ordered, victim));
    drive([&] { return blocker.state == WorkState::idle; });
    CHECK(tasks.cancel_work_sync(victim).value() == true);
    tasks.complete(gate, false);
    CHECK(tasks.flush_work(blocker));
    CHECK(ran_items.empty());

    // Unbound: two items overlap (one waits for what the other completes).
    auto* unbound = make_queue(WorkQueueKind::unbound, 2);
    static Completion handoff;
    static std::atomic<int> both{0};
    WorkItem first{}, second{};
    first.function = [](WorkItem*)
    {
        CHECK(tasks.wait_for(handoff, WaitMode::uninterruptible, wait_forever));
        both.fetch_add(1);
    };
    second.function = [](WorkItem*)
    {
        tasks.complete(handoff, false);
        both.fetch_add(1);
    };
    CHECK(tasks.queue_work(*unbound, first) && tasks.queue_work(*unbound, second));
    CHECK(tasks.flush(*unbound) && both.load() == 2);

    // Delayed work: runs after its delay; a cancelled one never runs.
    static u64 ran_at = 0;
    DelayedWork later{}, cancelled{};
    later.work.function = [](WorkItem*) { ran_at = now(); };
    cancelled.work.function = &record;
    const u64 start = now();
    CHECK(tasks.queue_delayed(*unbound, later, 10 * ms, 3));
    CHECK(tasks.queue_delayed(*unbound, cancelled, 5 * ms, 3));
    CHECK(!tasks.queue_delayed(*unbound, cancelled, 5 * ms, 3));
    CHECK(tasks.next_timer_deadline() == cancelled.timer.deadline);
    CHECK(tasks.cancel_delayed_sync(cancelled).value());
    CHECK(tasks.next_timer_deadline() == later.timer.deadline);
    CHECK(tasks.modify_delayed(*unbound, later, 12 * ms, 3));
    drive([&] { return ran_at != 0; });
    CHECK(ran_at - start >= 12 * ms && ran_items.empty());
    CHECK(tasks.flush(*unbound));
    CHECK(!tasks.cancel_delayed_sync(later).value());

    destroy_queue(ordered);
    destroy_queue(unbound);
    CHECK(tasks.statistics().live == 0);
}

// A synchronous cancel of an item that runs and is pending again: it returns
// after the callback did, and the callback cannot queue the item meanwhile.
void work_cancellation()
{
    auto* queue = make_queue(WorkQueueKind::unbound, 2);

    struct State
    {
        ModuleWorkQueue* queue;
        unsigned calls{};
        bool returned{};
        bool requeued{};
    } state{queue};

    WorkItem item{};
    item.data = &state;
    item.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        CHECK(++run.calls == 1);
        CHECK(tasks.queue_work(*run.queue, *work));
        tasks.yield();
        run.requeued = tasks.queue_work(*run.queue, *work);
        run.returned = true;
    };
    CHECK(tasks.queue_work(*queue, item));
    step([&] { return state.calls == 1; });
    CHECK(!state.returned);
    auto cancelled = tasks.cancel_work_sync(item);
    CHECK(cancelled && cancelled.value() && state.returned && !state.requeued);
    CHECK(tasks.flush(*queue) && state.calls == 1);

    // A second worker must skip a running item and reach its dependency.
    struct Handoff
    {
        ModuleWorkQueue* queue;
        Completion gate{};
        unsigned calls{};
        bool inside{};
    } handoff{queue};

    WorkItem next{}, signal{};
    next.data = signal.data = &handoff;
    next.function = [](WorkItem* work)
    {
        auto& run = *static_cast<Handoff*>(work->data);
        CHECK(!run.inside);
        run.inside = true;
        if (!run.calls++)
        {
            CHECK(tasks.queue_work(*run.queue, *work));
            CHECK(tasks.wait_for(run.gate, WaitMode::uninterruptible, 100 * ms));
        }
        run.inside = false;
    };
    signal.function = [](WorkItem* work) { tasks.complete(static_cast<Handoff*>(work->data)->gate, false); };
    CHECK(tasks.queue_work(*queue, next));
    CHECK(tasks.run_pending(1));
    CHECK(tasks.queue_work(*queue, signal));
    CHECK(tasks.flush(*queue) && handoff.calls == 2);
    destroy_queue(queue);

    // Removing the last pending occurrence must wake an item flusher.
    queue = make_queue(WorkQueueKind::ordered, 1);
    Completion gate{};
    WorkItem blocker{}, victim{};
    blocker.data = &gate;
    blocker.function = [](WorkItem* work)
    { CHECK(tasks.wait_for(*static_cast<Completion*>(work->data), WaitMode::uninterruptible, wait_forever)); };
    victim.function = [](WorkItem*) { CHECK(false); };
    CHECK(tasks.queue_work(*queue, blocker) && tasks.queue_work(*queue, victim));
    auto& waiter = spawn(
        [](void* data)
        {
            auto flushed = tasks.flush_work(*static_cast<WorkItem*>(data));
            CHECK(flushed && flushed.value());
            return 0;
        },
        &victim
    );
    CHECK(tasks.wake(waiter));
    CHECK(tasks.run_pending() && waiter.state == KernelTaskState::blocked);
    auto removed = tasks.cancel_work_sync(victim);
    CHECK(removed && removed.value() && waiter.state == KernelTaskState::ready);
    CHECK(finish(waiter) == 0);
    tasks.complete(gate, false);
    destroy_queue(queue);
}

// An item queued on a second queue while the first one still runs it: it runs
// again, after the first callback returned, and an ordered queue keeps its
// order for it.
void work_between_queues()
{
    struct State
    {
        ModuleWorkQueue* second;
        std::array<int, 8> order{};
        usize count{0};
        bool inside{false};
    } state{make_queue(WorkQueueKind::ordered, 1)};

    auto* first = make_queue(WorkQueueKind::ordered, 1);
    WorkItem item{}, later{};
    item.data = later.data = &state;
    item.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        CHECK(!run.inside);
        run.inside = true;
        run.order[run.count++] = 1;
        CHECK(tasks.sleep(1 * ms));
        run.order[run.count++] = 2;
        run.inside = false;
    };
    later.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        run.order[run.count++] = 3;
    };
    CHECK(tasks.queue_work(*first, item));
    step([&] { return state.count == 1; });
    CHECK(tasks.queue_work(*state.second, item) && !tasks.queue_work(*first, item));
    CHECK(tasks.queue_work(*state.second, later));
    CHECK(tasks.flush(*state.second));
    CHECK(state.count == 5 && (state.order == std::array<int, 8>{1, 2, 1, 2, 3}));
    CHECK(!tasks.flush_work(item).value());

    // The function frees its item; the kernel does not look at it again.
    struct Owner
    {
        WorkItem item{};
        int* freed;
    };

    int freed = 0;
    for (int i = 0; i < 4; ++i)
    {
        auto* owner = new Owner{{}, &freed};
        owner->item.data = owner;
        owner->item.function = [](WorkItem* work)
        {
            auto* self = static_cast<Owner*>(work->data);
            ++*self->freed;
            delete self;
            tasks.yield();
        };
        CHECK(tasks.queue_work(*first, owner->item));
    }
    CHECK(tasks.flush(*first) && freed == 4);
    destroy_queue(first);
    destroy_queue(state.second);
}

// Lets the tasks run for a while: false for what a wait without end holds up.
template <typename Condition>
bool reaches(Condition condition)
{
    for (unsigned i = 0; i < 1000 && !condition(); ++i)
    {
        static_cast<void>(tasks.run_pending(1));
    }
    return condition();
}

bool settles(const KernelTask& task)
{
    return reaches([&] { return task.state == KernelTaskState::exited; });
}

// A function that gives its item's storage away while others wait for the
// item: they do not look at it again. What the storage holds next looks like
// a pending item here.
void work_freed_under_waiters()
{
    auto* queue = make_queue(WorkQueueKind::unbound, 2);

    struct State
    {
        ModuleWorkQueue* queue;
        bool requeue;
        bool running{false};
        WorkItem item{};
    };

    for (const bool cancel : {false, true})
    {
        State state{queue, cancel};
        state.item.data = &state;
        state.item.function = [](WorkItem* work)
        {
            auto& run = *static_cast<State*>(work->data);
            CHECK(!run.running);
            run.running = true;
            CHECK(!run.requeue || tasks.queue_work(*run.queue, *work));
            for (int i = 0; i < 4; ++i)
            {
                tasks.yield();
            }
            std::memset(static_cast<void*>(work), 0, sizeof(*work));
            work->state = WorkState::pending;
        };
        CHECK(tasks.queue_work(*queue, state.item));
        step([&] { return state.running; });
        auto& waiter = spawn(
            cancel ? [](void* data) { return tasks.cancel_work_sync(*static_cast<WorkItem*>(data)).value() ? 1 : 2; }
                   : [](void* data) { return tasks.flush_work(*static_cast<WorkItem*>(data)).value() ? 1 : 2; },
            &state.item
        );
        CHECK(tasks.wake(waiter));
        CHECK(settles(waiter) && finish(waiter) == 1);
    }
    destroy_queue(queue);
}

// A flush of an item that runs and is queued again waits for the run too when
// the pending submission is cancelled meanwhile.
void flush_outlasts_cancel()
{
    struct State
    {
        ModuleWorkQueue* queue;
        Completion hold{};
        DelayedWork item{};
        bool started{}, returned{};
    } state{make_queue(WorkQueueKind::ordered, 1)};

    state.item.work.data = &state;
    state.item.work.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        CHECK(tasks.queue_work(*run.queue, *work));
        run.started = true;
        CHECK(tasks.wait_for(run.hold, WaitMode::uninterruptible, wait_forever));
        run.returned = true;
    };
    CHECK(tasks.queue_work(*state.queue, state.item.work));
    step([&] { return state.started; });
    auto& flusher = spawn(
        [](void* data)
        {
            auto& run = *static_cast<State*>(data);
            return tasks.flush_work(run.item.work).value() && run.returned ? 1 : 2;
        },
        &state
    );
    CHECK(tasks.wake(flusher) && !settles(flusher));
    CHECK(tasks.cancel_delayed(state.item));
    CHECK(!settles(flusher));
    tasks.complete(state.hold, false);
    CHECK(settles(flusher) && finish(flusher) == 1);
    destroy_queue(state.queue);
}

// A function that makes a new item in the storage of its own and waits for
// it: the new item is not the one that runs.
void work_storage_reused()
{
    struct State
    {
        ModuleWorkQueue* other;
        WorkItem item{};
        Completion done{};
        bool ran{false};
    } state{make_queue(WorkQueueKind::ordered, 1)};

    auto* queue = make_queue(WorkQueueKind::ordered, 1);
    state.item.data = &state;
    state.item.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        auto* next = new (work) WorkItem{};
        next->data = &run;
        next->function = [](WorkItem* item) { tasks.complete(static_cast<State*>(item->data)->done, false); };
        CHECK(tasks.queue_work(*run.other, *next));
        CHECK(tasks.wait_for(run.done, WaitMode::uninterruptible, 200 * ms));
        CHECK(tasks.cancel_work_sync(*next)); // Not a wait for itself either.
        run.ran = true;
    };
    CHECK(tasks.queue_work(*queue, state.item));
    CHECK(tasks.flush(*queue) && state.ran);
    destroy_queue(queue);
    destroy_queue(state.other);
}

// A work function waits for a queue, or an item, that waits for the function
// to return: refused, while a wait that can end is served.
void waits_of_functions()
{
    struct State
    {
        ModuleWorkQueue* own;
        ModuleWorkQueue* other;
        WorkItem item{}, behind{};
        DelayedWork armed{};
        unsigned calls{};
        bool late{};
    } state{make_queue(WorkQueueKind::ordered, 1), make_queue(WorkQueueKind::ordered, 1)};

    state.item.data = state.behind.data = &state;
    state.behind.function = state.armed.work.function = [](WorkItem*) {};
    state.item.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        if (++run.calls != 1)
        {
            return;
        }
        constexpr auto refused = StatusCode::invalid_argument;
        CHECK(tasks.queue_work(*run.other, run.behind) && tasks.flush(*run.other)); // Nothing of ours there.
        CHECK(tasks.queue_work(*run.own, run.behind));
        CHECK(tasks.flush(*run.own).code() == refused && tasks.flush_work(run.behind).status().code() == refused);
        CHECK(tasks.cancel_work_sync(run.behind).value());
        CHECK(tasks.queue_work(*run.other, *work) && tasks.queue_work(*run.other, run.behind));
        CHECK(tasks.queue_delayed(*run.other, run.armed, 1, 3));
        CHECK(tasks.flush(*run.other).code() == refused);
        CHECK(tasks.stop_work_queue(*run.other).code() == refused && !run.other->draining);
        CHECK(tasks.flush_work(run.behind).status().code() == refused);
        CHECK(tasks.flush_work(run.armed.work).status().code() == refused);
        CHECK(tasks.cancel_delayed_sync(run.armed).value());
    };
    CHECK(tasks.queue_work(*state.own, state.item));
    CHECK(reaches([&] { return state.calls == 2; }));
    CHECK(tasks.flush(*state.own) && tasks.flush(*state.other));

    // A function stops the other queue, whose own function then posts the
    // item of the first one: that queue would never drain.
    state.behind.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        while (!run.other->draining)
        {
            tasks.yield();
        }
        CHECK(!tasks.queue_work(*run.other, run.item));
        run.late = true;
    };
    state.item.function = [](WorkItem* work) { CHECK(tasks.stop_work_queue(*static_cast<State*>(work->data)->other)); };
    CHECK(tasks.queue_work(*state.other, state.behind) && tasks.queue_work(*state.own, state.item));
    CHECK(reaches([&] { return state.item.state == WorkState::idle && state.other->stopping; }));
    CHECK(tasks.flush(*state.own) && state.late);
    free_queue(state.other);
    destroy_queue(state.own);
}

// While a queue drains, one of its functions queues an item that still runs
// on another queue. Every worker sleeps until that run ends; one of them runs
// the item, and all of them have to leave.
void stop_with_late_item(bool cancel)
{
    struct State
    {
        ModuleWorkQueue* stopped;
        ModuleWorkQueue* other;
        Completion hold{}, late{};
        WorkItem first{};
        DelayedWork item{};
        unsigned calls{};
    } state{make_queue(WorkQueueKind::unbound, 3), make_queue(WorkQueueKind::ordered, 1)};

    state.item.work.data = state.first.data = &state;
    state.item.work.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        CHECK(++run.calls != 1 || tasks.wait_for(run.hold, WaitMode::uninterruptible, wait_forever));
    };
    state.first.function = [](WorkItem* work)
    {
        auto& run = *static_cast<State*>(work->data);
        CHECK(tasks.wait_for(run.late, WaitMode::uninterruptible, wait_forever));
        CHECK(tasks.queue_work(*run.stopped, run.item.work));
    };
    CHECK(tasks.queue_work(*state.other, state.item.work) && tasks.queue_work(*state.stopped, state.first));
    step([&] { return state.calls == 1; });
    auto& stopper = spawn(
        [](void* data) { return tasks.stop_work_queue(*static_cast<ModuleWorkQueue*>(data)).ok() ? 1 : 2; },
        state.stopped
    );
    CHECK(tasks.wake(stopper) && !settles(stopper) && state.stopped->draining);
    tasks.complete(state.late, false);
    CHECK(!settles(stopper) && state.stopped->stopping && state.stopped->head == &state.item.work);
    if (cancel)
    {
        CHECK(tasks.cancel_delayed(state.item));
    }
    else
    {
        tasks.complete(state.hold, false);
    }
    CHECK(settles(stopper) && finish(stopper) == 1 && state.calls == (cancel ? 1 : 2));
    tasks.complete(state.hold, false);
    free_queue(state.stopped);
    destroy_queue(state.other);
}

// A queue is not stopped under a timer that still has to use it.
void delayed_lifetime()
{
    auto* queue = make_queue(WorkQueueKind::ordered, 1);
    DelayedWork later{};
    later.work.function = [](WorkItem*) { CHECK(false); };
    CHECK(tasks.queue_delayed(*queue, later, wait_forever, 3));
    CHECK(tasks.stop_work_queue(*queue).code() == StatusCode::busy);
    CHECK(tasks.modify_delayed(*queue, later, wait_forever, 3)); // Still open.
    CHECK(tasks.cancel_delayed_sync(later).value() && tasks.armed_timers(3) == 0);

    // While the queue drains, a work function may queue an item but arm none.
    struct Chain
    {
        ModuleWorkQueue* queue;
        ModuleWorkQueue* open;
        DelayedWork* later;
        WorkItem next{};
        unsigned calls{};
    } chain{queue, make_queue(WorkQueueKind::ordered, 1), &later};

    WorkItem head{};
    head.data = chain.next.data = &chain;
    head.function = [](WorkItem* item)
    {
        auto& run = *static_cast<Chain*>(item->data);
        tasks.yield(); // The stop is waiting by now.
        CHECK(!tasks.queue_delayed(*run.queue, *run.later, 1, 3));
        // Pending elsewhere, it stays there with its deadline.
        CHECK(tasks.queue_delayed(*run.open, *run.later, wait_forever, 3));
        CHECK(!tasks.modify_delayed(*run.queue, *run.later, 1, 3));
        CHECK(run.later->target == run.open && run.later->timer.deadline == wait_forever);
        CHECK(tasks.cancel_delayed(*run.later));
        CHECK(tasks.queue_work(*run.queue, run.next));
        CHECK(tasks.stop_work_queue(*run.queue).code() == StatusCode::invalid_argument);
        ++run.calls;
    };
    chain.next.function = [](WorkItem* item) { ++static_cast<Chain*>(item->data)->calls; };
    CHECK(tasks.queue_work(*queue, head));
    destroy_queue(queue);
    destroy_queue(chain.open);
    CHECK(chain.calls == 2 && later.work.state == WorkState::idle && tasks.armed_timers(3) == 0);

    // Nothing left of a queue that is gone.
    CHECK(!tasks.flush_work(chain.next).value() && !tasks.cancel_work_sync(chain.next).value());
    CHECK(!tasks.cancel_delayed(later));
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Exercise the recursive-owner check while other CPUs change owners.
void mutex_owners()
{
    KernelMutex mutex{};
    unsigned count{};
    test::race(
        3,
        [&](smp::CpuId)
        {
            for (unsigned i = 0; i < 2000; ++i)
            {
                CHECK(tasks.lock(mutex, WaitMode::uninterruptible));
                CHECK(tasks.lock(mutex, WaitMode::uninterruptible).code() == StatusCode::busy);
                ++count;
                CHECK(tasks.unlock(mutex));
            }
        }
    );
    CHECK(count == 6000 && !mutex.owner && !test::lock_violations());
}

// Stop a polling task from another CPU and free it as soon as stop returns.
void remote_stop()
{
    std::atomic<bool> running{false};
    auto& task = spawn(
        [](void* data)
        {
            static_cast<std::atomic<bool>*>(data)->store(true);
            while (!tasks.should_stop())
            {
                std::this_thread::yield();
            }
            return 17;
        },
        &running
    );
    CHECK(tasks.wake(task));
    std::thread owner(
        [&]
        {
            const smp::ScopedHostedCpu here(1);
            while (!running.load())
            {
                std::this_thread::yield();
            }
            CHECK(finish(task) == 17);
        }
    );
    CHECK(tasks.run_pending(1));
    owner.join();
    CHECK(!tasks.statistics().live && !test::lock_violations());
}

// Another CPU destroys queues whose workers run on CPU 0, and frees them at
// once.
void remote_destroy()
{
    std::atomic<bool> done{false};
    static std::atomic<unsigned> ran{0};
    constexpr unsigned rounds = 200;
    std::thread owner(
        [&]
        {
            const smp::ScopedHostedCpu here(1);
            for (unsigned i = 0; i < rounds; ++i)
            {
                auto* queue = make_queue(WorkQueueKind::unbound, 2);
                DelayedWork work{};
                work.work.function = [](WorkItem*) { ran.fetch_add(1); };
                CHECK(tasks.queue_delayed(*queue, work, i % 2, 3));
                const bool cancelled = tasks.cancel_delayed_sync(work).value();
                ran.fetch_add(cancelled);
                destroy_queue(queue);
            }
            done = true;
        }
    );
    drive([&] { return done.load(); });
    owner.join();
    CHECK(ran.load() == rounds && tasks.armed_timers(3) == 0 && tasks.statistics().live == 0);
}
#endif

#if defined(OK_HOSTED_LOCK_MODEL)
// ---- Work items at random -----------------------------------------------------------------

constexpr u8 model_module = 3; // The slot that arms the delayed work.

// One operation at a time, on a random CPU, against a prediction of every
// item. An ordered and an unbound queue share the items, which live in the
// memory of a module that unloads now and then.
struct WorkModel
{
    struct Queue;

    struct Item
    {
        WorkModel* model{};
        DelayedWork work{};
        Queue* queue{};     // Of the pending occurrence.
        unsigned pending{}; // Its number, 0 when there is none.
        unsigned running{}; // The number of the running one.
        bool timer{};       // Pending, but still with its timer.
    };

    struct Queue
    {
        ModuleWorkQueue* work{};
        unsigned last{}; // The number an ordered queue ran last.
        bool closing{};
    };

    static constexpr usize item_count = 8;
    test::Sequence random{0x9ab764d1};
    std::array<Queue, 2> queues{};
    Item* items{};
    unsigned serial{}, requeues{}, moved{}, chained{}, destroyed{}, refused{}, fired{}, unloads{};

    unsigned pick(unsigned count)
    {
        return random.next() % count;
    }

    static void run_item(WorkItem* work)
    {
        auto& item = *static_cast<Item*>(work->data);
        auto& model = *item.model;
        CHECK(!item.running && item.pending && !item.timer);
        auto& queue = *item.queue;
        if (queue.work->kind == WorkQueueKind::ordered)
        {
            CHECK(item.pending > queue.last);
            queue.last = item.pending;
        }
        item.running = item.pending;
        item.pending = 0;
        if (item.running % 3 == 0)
        {
            auto& next = model.queues[model.pick(2)];
            const bool queued = next.work != nullptr && tasks.queue_work(*next.work, *work);
            // A draining queue takes it from its own workers for a while.
            CHECK(queued || next.work == nullptr || next.closing);
            CHECK(!queued || !next.closing || &next == &queue);
            if (queued)
            {
                item.pending = ++model.serial;
                item.queue = &next;
                ++model.requeues;
                model.moved += &next != &queue;
                model.chained += next.closing;
            }
        }
        for (unsigned turns = model.pick(3); turns != 0; --turns)
        {
            tasks.yield();
        }
        item.running = 0;
    }

    [[nodiscard]] usize timers(const Queue* queue = nullptr) const
    {
        usize count = 0;
        for (usize i = 0; i < item_count; ++i)
        {
            count += items[i].timer && (queue == nullptr || items[i].queue == queue);
        }
        return count;
    }

    void verify() const
    {
        CHECK(tasks.armed_timers(model_module) == timers());
        for (usize i = 0; i < item_count; ++i)
        {
            const auto& item = items[i];
            CHECK((item.work.work.state == WorkState::pending) == (item.pending != 0));
            CHECK(item.work.target == (item.timer ? item.queue->work : nullptr));
        }
        for (const auto& queue : queues)
        {
            CHECK(queue.work == nullptr || queue.work->delayed == timers(&queue));
        }
    }

    void load()
    {
        items = new Item[item_count]{};
        for (usize i = 0; i < item_count; ++i)
        {
            items[i].model = this;
            items[i].work.work.data = &items[i];
            items[i].work.work.function = run_item;
        }
    }

    void submit(Item& item, Queue& queue, bool delayed, bool replace)
    {
        const bool pending = item.pending != 0;
        const u64 delay = delayed ? wait_forever : 0;
        if (replace)
        {
            CHECK(tasks.modify_delayed(*queue.work, item.work, delay, model_module) == pending);
        }
        else
        {
            const bool queued = delayed ? tasks.queue_delayed(*queue.work, item.work, delay, model_module)
                                        : tasks.queue_work(*queue.work, item.work.work);
            CHECK(queued == !pending);
            if (!queued)
            {
                return;
            }
        }
        item.pending = ++serial;
        item.queue = &queue;
        item.timer = delayed;
    }

    void cancel(Item& item, bool sync, smp::CpuId cpu)
    {
        const bool pending = item.pending != 0;
        // This thread is every CPU: it drives a running function as CPU 0.
        const smp::ScopedHostedCpu here(item.running != 0 && sync ? smp::CpuId{0} : cpu);
        item.pending = 0; // Before a wait runs other items.
        item.timer = false;
        if (sync)
        {
            auto was = tasks.cancel_delayed_sync(item.work);
            CHECK(was && was.value() == pending && !item.running && !item.pending);
        }
        else
        {
            CHECK(tasks.cancel_delayed(item.work) == pending);
        }
    }

    void expire(Item& item)
    {
        CHECK(tasks.modify_delayed(*item.queue->work, item.work, 1, model_module));
        item.timer = false;
        item.pending = ++serial;
        while (item.work.target != nullptr)
        {
            static_cast<void>(tasks.run_pending(0));
        }
        ++fired;
    }

    void flush(Queue& queue)
    {
        const auto target = serial;
        CHECK(tasks.flush(*queue.work));
        for (usize i = 0; i < item_count; ++i)
        {
            const auto& item = items[i];
            CHECK(item.queue != &queue || item.timer || item.pending == 0 || item.pending > target);
        }
    }

    void destroy(Queue& queue)
    {
        queue.closing = true;
        destroy_queue(queue.work);
        for (usize i = 0; i < item_count; ++i)
        {
            CHECK(!items[i].pending || items[i].queue != &queue);
        }
        queue = {};
        ++destroyed;
    }

    // The exit of the module, and what its loader asks before it frees it.
    void unload()
    {
        for (usize i = 0; i < item_count; ++i)
        {
            cancel(items[i], true, 0);
        }
        for (auto& queue : queues)
        {
            if (queue.work != nullptr)
            {
                destroy(queue);
            }
        }
        CHECK(tasks.armed_timers(model_module) == 0 && tasks.statistics().live == 0);
        delete[] items;
        ++unloads;
    }

    void run(unsigned steps)
    {
        load();
        for (unsigned step = 0; step < steps; ++step)
        {
            auto& queue = queues[pick(2)];
            if (queue.work == nullptr)
            {
                const bool ordered = &queue == &queues[0];
                queue.work = make_queue(ordered ? WorkQueueKind::ordered : WorkQueueKind::unbound, ordered ? 1 : 3);
            }
            auto& item = items[pick(item_count)];
            const auto cpu = static_cast<smp::CpuId>(pick(4));
            switch (pick(14))
            {
                case 0:
                case 1:
                case 2:
                case 3:
                {
                    const smp::ScopedHostedCpu here(cpu);
                    const bool delayed = pick(2) != 0;
                    submit(item, queue, delayed, pick(2) != 0);
                    break;
                }
                case 4:
                    cancel(item, false, cpu);
                    break;
                case 5:
                    cancel(item, true, cpu);
                    break;
                case 6:
                    if (item.timer)
                    {
                        expire(item);
                    }
                    break;
                case 7:
                    if (!item.timer)
                    {
                        const auto target = item.pending ? item.pending : item.running;
                        auto flushed = tasks.flush_work(item.work.work);
                        CHECK(flushed && flushed.value() == (target != 0));
                        CHECK((!item.running || item.running > target) && (!item.pending || item.pending > target));
                    }
                    break;
                case 8:
                    flush(queue);
                    break;
                case 9:
                    if (timers(&queue) != 0)
                    {
                        const smp::ScopedHostedCpu here(cpu);
                        CHECK(tasks.stop_work_queue(*queue.work).code() == StatusCode::busy);
                        ++refused;
                    }
                    else
                    {
                        destroy(queue);
                    }
                    break;
                case 10:
                    if (pick(8) == 0)
                    {
                        unload();
                        load();
                    }
                    break;
                default:
                    static_cast<void>(tasks.run_pending(1));
            }
            verify();
        }
        unload();
        CHECK(destroyed && refused && fired && requeues && moved && chained && unloads > 1);
        CHECK(!test::lock_violations());
        std::printf(
            "work model: steps=%u requeues=%u moved=%u chained=%u expiries=%u destroyed=%u busy=%u unloads=%u\n",
            steps,
            requeues,
            moved,
            chained,
            fired,
            destroyed,
            refused,
            unloads
        );
    }
};

// Callers that wait. Client tasks and the work functions themselves queue,
// flush, cancel and destroy at random, on two queues. A function may end its
// item: it frees the storage, or makes another item there and queues that one
// at once. Each run is short, and at its end nothing may be asleep but idle
// workers. One function waits at a time: two that wait for each other are a
// module's own deadlock.
struct WaitModel
{
    struct Thing;

    struct Queue
    {
        ModuleWorkQueue* work{};
        bool closing{};
    };

    // One submission, as the model sees it; never reused within a run.
    struct Submission
    {
        Queue* queue{};
        const Thing* thing{};
        bool ended{};
    };

    struct Thing
    {
        DelayedWork work{};
        WaitModel* model{};
        usize slot{};
        usize pending{}; // Submission numbers, 0 for none.
        usize running{};
        unsigned life{};       // Differs between two things in the same storage.
        unsigned cancelling{}; // Synchronous cancels in progress.
    };

    static constexpr usize thing_count = 5, client_count = 4;
    test::Sequence random{};
    std::array<Queue, 2> queues{};
    std::array<Thing*, thing_count> things{};
    std::vector<Submission> submissions{1};
    std::array<KernelTask*, client_count> clients{};
    unsigned budget{}, lives{};
    bool function_waits{};
    // A function waits for an item whose timer will list it on an ordered queue.
    // Its own item, listed there meanwhile, would come first and wait for the
    // function: a circle no check at the call can see, so callers avoid it.
    const Thing* waiting_thing{};
    const Queue* waiting_queue{};

    struct Counts
    {
        unsigned freed{}, reused{}, moved{}, refused{}, joined_freed{}, stopped_inside{}, flushed_inside{}, stops{},
            avoided{};
    } counts{};

    unsigned pick(unsigned count)
    {
        return random.next() % count;
    }

    Thing* construct(void* storage, usize slot)
    {
        auto* thing = new (storage) Thing{};
        thing->model = this;
        thing->slot = slot;
        thing->life = ++lives;
        thing->work.work.data = thing;
        thing->work.work.function = run_thing;
        return things[slot] = thing;
    }

    void open(Queue& queue)
    {
        const auto workers = 1 + pick(3);
        const bool ordered = workers == 1 && pick(2) != 0;
        queue = {make_queue(ordered ? WorkQueueKind::ordered : WorkQueueKind::unbound, workers), false};
    }

    void submit(Thing& thing, Queue& queue)
    {
        if (queue.work == nullptr)
        {
            return;
        }
        if (&thing == waiting_thing && &queue == waiting_queue)
        {
            ++counts.avoided;
            return;
        }
        const u64 delay = pick(3) != 0 ? 0 : 1 + pick(3000);
        const bool change = pick(3) == 0;
        const bool had = thing.pending != 0;
        const bool taken = change ? tasks.modify_delayed(*queue.work, thing.work, delay, model_module)
                                  : tasks.queue_delayed(*queue.work, thing.work, delay, model_module);
        CHECK(!taken || had == change);
        // A change says false for a new submission and for a refused one.
        const bool made = taken || (change && !had && thing.work.work.state == WorkState::pending);
        CHECK(made || queue.work->draining || thing.cancelling != 0 || (had && !change));
        if (made)
        {
            submissions[thing.pending].ended = true;
            counts.moved += thing.running != 0 && submissions[thing.running].queue != &queue;
            thing.pending = submissions.size();
            submissions.push_back({&queue, &thing});
        }
    }

    // Whether `queue` lists the thing now, not its timer.
    static bool listed(const Thing& thing)
    {
        return thing.pending != 0 && thing.work.target == nullptr;
    }

    void flush_thing(Thing& thing, const Thing* self, usize running)
    {
        const auto pending = thing.pending, outstanding = thing.running;
        // Refused for the function's own item, for one that needs its worker,
        // and for one an ordered queue may hold behind its next run.
        bool refused = &thing == self, behind = false;
        if (running != 0 && thing.pending != 0)
        {
            const auto* queue = submissions[thing.pending].queue;
            refused |= submissions[running].queue == queue && queue->work->workers == 1;
            behind = queue->work->kind == WorkQueueKind::ordered && self != nullptr && listed(*self)
                     && submissions[self->pending].queue == queue;
        }
        const bool circle =
            self != nullptr && thing.work.target != nullptr && thing.work.target->kind == WorkQueueKind::ordered;
        if (circle && self->work.target == thing.work.target)
        {
            ++counts.avoided; // Its own timer may do the same.
            return;
        }
        if (circle)
        {
            waiting_thing = self;
            waiting_queue = submissions[thing.pending].queue;
        }
        auto flushed = tasks.flush_work(thing.work.work);
        if (circle)
        {
            waiting_thing = nullptr;
            waiting_queue = nullptr;
        }
        if (!flushed)
        {
            CHECK((refused || behind) && flushed.status().code() == StatusCode::invalid_argument);
            ++counts.refused;
            return;
        }
        CHECK(!refused && flushed.value() == (pending != 0 || outstanding != 0));
        CHECK(submissions[pending].ended && submissions[outstanding].ended); // Number 0 always is.
    }

    void cancel_thing(Thing& thing, const Thing* self)
    {
        const auto pending = thing.pending, running = thing.running;
        const auto slot = thing.slot;
        const auto life = thing.life;
        const bool own = &thing == self;
        if (!own)
        {
            submissions[pending].ended = true;
            thing.pending = 0;
        }
        ++thing.cancelling;
        auto was = tasks.cancel_delayed_sync(thing.work);
        const bool lives_on = things[slot] == &thing && thing.life == life;
        if (lives_on)
        {
            --thing.cancelling;
        }
        if (own)
        {
            CHECK(!was && was.status().code() == StatusCode::invalid_argument);
            ++counts.refused;
            return;
        }
        CHECK(was && was.value() == (pending != 0));
        CHECK(running == 0 || submissions[running].ended);
        counts.joined_freed += !lives_on;
    }

    // What the calling function would wait for on this queue is itself.
    bool own_wait(const Queue& queue, const Thing* self, usize running) const
    {
        return running != 0
               && (submissions[running].queue == &queue
                   || (self != nullptr && listed(*self) && submissions[self->pending].queue == &queue));
    }

    void flush_queue(Queue& queue, const Thing* self, usize running)
    {
        if (queue.work == nullptr)
        {
            return;
        }
        std::vector<usize> targets;
        for (const auto* thing : things)
        {
            if (thing != nullptr)
            {
                for (const auto number : {listed(*thing) ? thing->pending : 0, thing->running})
                {
                    if (number != 0 && submissions[number].queue == &queue)
                    {
                        targets.push_back(number);
                    }
                }
            }
        }
        const bool refused = own_wait(queue, self, running);
        const auto status = tasks.flush(*queue.work);
        CHECK(status.ok() == !refused);
        counts.refused += refused;
        counts.flushed_inside += running != 0 && !refused;
        for (const auto number : targets)
        {
            CHECK(refused || submissions[number].ended);
        }
    }

    void stop_queue(Queue& queue, const Thing* self, usize running)
    {
        if (queue.work == nullptr || queue.closing)
        {
            return;
        }
        const bool refused = own_wait(queue, self, running);
        queue.closing = true;
        if (auto status = tasks.stop_work_queue(*queue.work); !status)
        {
            CHECK(status.code() == (refused ? StatusCode::invalid_argument : StatusCode::busy));
            counts.refused += refused;
            queue.closing = false;
            return;
        }
        CHECK(!refused);
        for (const auto& submission : submissions)
        {
            CHECK(submission.queue != &queue || submission.ended);
        }
        free_queue(queue.work);
        ++counts.stops;
        counts.stopped_inside += running != 0;
        // The next queue has a record of its own: old numbers stay ended.
        open(queue);
    }

    // One random call. A function passes its item, null once it ended it, and
    // the number of its run.
    void act(Thing* self, usize running)
    {
        auto& queue = queues[pick(2)];
        auto* thing = self != nullptr && pick(3) == 0 ? self : things[pick(thing_count)];
        const auto call = pick(12);
        const bool waits = call >= 5;
        if (running != 0 && waits)
        {
            if (function_waits)
            {
                return;
            }
            function_waits = true;
        }
        if (call < 4)
        {
            if (thing != nullptr)
            {
                submit(*thing, queue);
            }
        }
        else if (call == 4)
        {
            if (thing != nullptr)
            {
                const auto pending = thing->pending;
                submissions[pending].ended = true;
                thing->pending = 0;
                CHECK(tasks.cancel_delayed(thing->work) == (pending != 0));
            }
        }
        else if (call < 7)
        {
            if (thing != nullptr)
            {
                flush_thing(*thing, self, running);
            }
        }
        else if (call < 9)
        {
            if (thing != nullptr)
            {
                cancel_thing(*thing, self);
            }
        }
        else if (call < 11)
        {
            flush_queue(queue, self, running);
        }
        else
        {
            stop_queue(queue, self, running);
        }
        if (running != 0 && waits)
        {
            function_waits = false;
        }
    }

    static void run_thing(WorkItem* work)
    {
        auto* self = static_cast<Thing*>(work->data);
        auto& model = *self->model;
        const auto running = self->pending;
        CHECK(running != 0 && self->running == 0 && !model.submissions[running].ended);
        CHECK(model.submissions[running].thing == self && model.things[self->slot] == self);
        self->running = running;
        self->pending = 0;
        for (unsigned turns = model.pick(4); turns != 0; --turns)
        {
            tasks.yield();
            if (model.budget != 0)
            {
                --model.budget;
                model.act(self, running);
            }
        }
        if (model.budget != 0 && model.pick(3) == 0)
        {
            const auto slot = self->slot;
            model.submissions[self->pending].ended = true;
            CHECK(tasks.cancel_delayed(self->work) == (self->pending != 0));
            // Its bytes look pending to whoever still reads them.
            std::memset(static_cast<void*>(self), 1, sizeof(*self));
            if (model.pick(2) != 0)
            {
                auto* next = model.construct(self, slot);
                model.submit(*next, model.queues[model.pick(2)]);
                ++model.counts.reused;
            }
            else
            {
                ::operator delete(self);
                model.things[slot] = nullptr;
                ++model.counts.freed;
            }
            tasks.yield();
            if (model.budget != 0)
            {
                --model.budget;
                model.act(nullptr, running);
            }
            tasks.yield();
        }
        else
        {
            self->running = 0;
        }
        model.submissions[running].ended = true;
    }

    static int run_client(void* data)
    {
        auto& model = *static_cast<WaitModel*>(data);
        while (model.budget != 0)
        {
            --model.budget;
            const auto slot = model.pick(thing_count);
            if (model.things[slot] == nullptr)
            {
                model.construct(::operator new(sizeof(Thing)), slot);
            }
            model.act(nullptr, 0);
            if (model.pick(2) != 0)
            {
                tasks.yield();
            }
        }
        return 0;
    }

    template <typename Condition>
    void ends(Condition condition, unsigned seed, const char* what)
    {
        const u64 limit = now() + 5000 * ms;
        while (!condition())
        {
            static_cast<void>(tasks.run_pending(1));
            if (now() > limit)
            {
                std::fprintf(stderr, "wait model: seed %u: %s\n", seed, what);
                std::abort();
            }
        }
    }

    void run(unsigned seed)
    {
        random = {seed * 7919ull + 17};
        budget = 120;
        submissions.assign(1, {nullptr, nullptr, true});
        for (auto& queue : queues)
        {
            open(queue);
        }
        for (auto& client : clients)
        {
            client = &spawn(run_client, this, "client");
            CHECK(tasks.wake(*client));
        }
        for (auto* client : clients)
        {
            ends([&] { return client->state == KernelTaskState::exited; }, seed, "a caller still waits");
            CHECK(finish(*client) == 0);
        }
        const auto quiet = [&]
        {
            for (const auto& submission : submissions)
            {
                if (!submission.ended)
                {
                    return false;
                }
            }
            return true;
        };
        ends(quiet, seed, "a submission did not end");
        CHECK(!function_waits && tasks.armed_timers(model_module) == 0);
        for (auto& queue : queues)
        {
            auto& stopper = spawn(
                [](void* data) { return tasks.stop_work_queue(*static_cast<ModuleWorkQueue*>(data)).ok() ? 1 : 0; },
                queue.work,
                "stopper"
            );
            CHECK(tasks.wake(stopper));
            ends(
                [&] { return stopper.state == KernelTaskState::exited; },
                seed,
                "a worker or its queue's owner sleeps"
            );
            CHECK(finish(stopper) == 1);
            free_queue(queue.work);
        }
        for (auto*& thing : things)
        {
            ::operator delete(thing);
            thing = nullptr;
        }
        CHECK(tasks.statistics().live == 0);
    }

    static void runs(unsigned count)
    {
        WaitModel model{};
        for (unsigned seed = 1; seed <= count; ++seed)
        {
            model.run(seed);
        }
        const auto& c = model.counts;
        CHECK(c.freed && c.reused && c.moved && c.refused && c.joined_freed && c.stopped_inside && c.flushed_inside);
        CHECK(c.stops && !test::lock_violations());
        std::printf(
            "wait model: runs=%u freed=%u reused=%u joined_freed=%u moved=%u refused=%u flushed_inside=%u "
            "stops=%u stopped_inside=%u\n",
            count,
            c.freed,
            c.reused,
            c.joined_freed,
            c.moved,
            c.refused,
            c.flushed_inside,
            c.stops,
            c.stopped_inside
        );
    }
};

// Three CPUs cancel items whose functions free them on CPU 0 as soon as they
// notice the cancel: it took their next submission away, or refuses one.
void concurrent_free(unsigned rounds)
{
    struct Owned
    {
        DelayedWork work{};
        ModuleWorkQueue* queue{};
        std::atomic<bool>* started{};
    };

    std::atomic<bool> done{false};
    std::atomic<unsigned> freed{0};
    std::array queues{make_queue(WorkQueueKind::unbound, 3), make_queue(WorkQueueKind::unbound, 2)};
    std::thread callers(
        [&]
        {
            test::race(
                3,
                [&](unsigned cpu)
                {
                    for (unsigned i = 0; i < rounds; ++i)
                    {
                        std::atomic<bool> started{false};
                        auto* owned = new Owned{{}, queues[(i + 1) % 2], &started};
                        owned->work.work.data = owned;
                        owned->work.work.function = [](WorkItem* work)
                        {
                            auto* self = static_cast<Owned*>(work->data);
                            self->started->store(true);
                            while (tasks.queue_work(*self->queue, *work))
                            {
                                tasks.yield();
                                if (!tasks.cancel_delayed(self->work))
                                {
                                    break;
                                }
                            }
                            delete self;
                        };
                        CHECK(tasks.queue_work(*queues[i % 2], owned->work.work));
                        while (cpu != 1 && i % 4 != 0 && !started.load())
                        {
                            std::this_thread::yield();
                        }
                        CHECK(tasks.cancel_delayed_sync(owned->work));
                        if (started.load())
                        {
                            freed.fetch_add(1);
                        }
                        else
                        {
                            delete owned;
                        }
                    }
                }
            );
            done = true;
        }
    );
    drive([&] { return done.load(); });
    callers.join();
    destroy_queue(queues[0]);
    destroy_queue(queues[1]);
    CHECK(freed.load() != 0 && tasks.statistics().live == 0 && !test::lock_violations());
    std::printf("work freed under a cancel: %u of %u\n", freed.load(), 3 * rounds);
}

// The same calls from three host threads while timers expire and items run
// on CPU 0. Each item has one CPU that queues it, so a synchronous cancel
// there ends every use until that CPU queues it again. In the end one CPU
// unloads the module while the others go on.
void concurrent_work(unsigned rounds)
{
    struct Item
    {
        DelayedWork work{};
        std::array<ModuleWorkQueue*, 2> queues{};
        bool running{};
        unsigned calls{};
    };

    constexpr unsigned cpus = 3;

    struct Module
    {
        std::array<Item, 2 * cpus> items{};
        std::atomic<bool> stopped{false};
    };

    const auto function = [](WorkItem* work)
    {
        auto& self = *static_cast<Item*>(work->data);
        CHECK(!self.running);
        self.running = true;
        const auto call = ++self.calls;
        if (call % 2 != 0)
        {
            tasks.queue_delayed(*self.queues[call / 2 % 2], self.work, call % 4 / 2, model_module);
        }
        tasks.yield();
        self.running = false;
    };
    std::atomic<bool> done{false};
    std::atomic<unsigned> joined{0};
    const auto round = [&](unsigned seed)
    {
        auto* module = new Module{};
        const std::array queues{make_queue(WorkQueueKind::unbound, 3), make_queue(WorkQueueKind::ordered, 1)};
        for (auto& item : module->items)
        {
            item.queues = queues;
            item.work.work.data = &item;
            item.work.work.function = function;
        }
        const auto body = [&](unsigned cpu)
        {
            test::Sequence random{seed * 977 + cpu * 31337};
            for (unsigned i = 0; i < 400 || (cpu != 1 && !module->stopped.load()); ++i)
            {
                auto& own = module->items[cpu - 1 + cpus * (random.next() % 2)];
                auto& any = module->items[random.next() % module->items.size()];
                auto& queue = *queues[random.next() % 2];
                switch (random.next() % 8)
                {
                    case 0:
                        tasks.queue_work(queue, own.work.work);
                        break;
                    case 1:
                        tasks.modify_delayed(queue, own.work, random.next() % 20000, model_module);
                        break;
                    case 2:
                        tasks.queue_delayed(queue, own.work, 1, model_module);
                        break;
                    case 3:
                        tasks.cancel_delayed(any.work);
                        break;
                    case 4:
                        CHECK(tasks.cancel_delayed_sync(any.work));
                        break;
                    case 5:
                        CHECK(tasks.cancel_delayed_sync(own.work));
                        CHECK(!own.running); // Read without a lock: nothing runs it now.
                        ++own.calls;
                        joined.fetch_add(1);
                        break;
                    case 6:
                        CHECK(tasks.flush(queue));
                        break;
                    default:
                        CHECK(tasks.flush_work(any.work.work));
                }
            }
            if (cpu != 1)
            {
                return;
            }
            for (auto* queue : queues)
            {
                for (;;)
                {
                    auto status = tasks.stop_work_queue(*queue);
                    if (status)
                    {
                        break;
                    }
                    CHECK(status.code() == StatusCode::busy);
                    for (auto& item : module->items)
                    {
                        CHECK(tasks.cancel_delayed_sync(item.work));
                    }
                }
            }
            module->stopped = true;
        };
        test::race(cpus, body);
        for (auto& item : module->items)
        {
            CHECK(item.work.work.state == WorkState::idle && !item.running && item.work.target == nullptr);
        }
        CHECK(tasks.armed_timers(model_module) == 0);
        free_queue(queues[0]);
        free_queue(queues[1]);
        delete module;
    };
    std::thread callers(
        [&]
        {
            const smp::ScopedHostedCpu here(1);
            for (unsigned i = 0; i < rounds; ++i)
            {
                round(i);
            }
            done = true;
        }
    );
    drive([&] { return done.load(); });
    callers.join();
    CHECK(tasks.statistics().live == 0 && !test::lock_violations());
    std::printf("work race: rounds=%u joined=%u\n", rounds, joined.load());
}
#endif

// ---- RCU ---------------------------------------------------------------------------------

// No other CPU drives the period. Its final report raises no interrupt.
void remote_grace_wait()
{
    const smp::ScopedHostedCpu other(1);
    CHECK(domain.join());
    const auto target = domain.request_period();
    TaskWaitQueue queue{};
    unsigned probes{};
    ModelPlatform::admit = [](usize, u64) { CHECK(false); };
    CHECK(tasks.wait(
        queue,
        [](void* data)
        {
            auto& count = *static_cast<unsigned*>(data);
            if (++count == 2)
            {
                const smp::ScopedHostedCpu boot(0);
                domain.report_quiescent();
            }
            tasks.poll_grace_period();
            return !domain.work_pending();
        },
        &probes,
        WaitMode::uninterruptible,
        wait_forever
    ));
    ModelPlatform::admit = nullptr;
    CHECK(probes == 2 && domain.grace_periods() == target);
    CHECK(domain.depart());
}

void rcu()
{
    static std::atomic<int> callbacks{0};
    static RcuHead head{};
    const u64 periods = domain.grace_periods();
    smp::return_work[0].begin();
    domain.call_rcu(head, [](RcuHead*) { callbacks.fetch_add(1); }, 4);
    CHECK(smp::return_work[0].pending());
    CHECK(domain.pending_callbacks(4) == 1);
    CHECK(tasks.rcu_barrier(0).code() == StatusCode::would_block);
    CHECK(callbacks.load() == 0);
    CHECK(tasks.rcu_barrier());
    CHECK(callbacks.load() == 1 && domain.pending_callbacks(4) == 0 && domain.grace_periods() > periods);
    // synchronize_rcu from a task and from outside.
    auto& syncer = spawn(
        [](void*)
        {
            CHECK(tasks.synchronize_rcu());
            return 0;
        },
        nullptr
    );
    tasks.wake(syncer);
    drive([&] { return syncer.state == KernelTaskState::exited; });
    finish(syncer);
    CHECK(tasks.synchronize_rcu());
    // A second online CPU that never reports holds the period open; its
    // idle state or a report ends it.
    {
        const smp::ScopedHostedCpu other(1);
        CHECK(domain.join());
    }
    const u64 before = domain.grace_periods();
    static RcuHead held{};
    domain.call_rcu(held, [](RcuHead*) { callbacks.fetch_add(1); }, 4);
    for (int i = 0; i < 50; ++i)
    {
        tasks.run_pending();
    }
    CHECK(callbacks.load() == 1);
    {
        const smp::ScopedHostedCpu other(1);
        domain.report_quiescent();
    }
    drive([&] { return callbacks.load() == 2; });
    CHECK(domain.grace_periods() > before);
    {
        const smp::ScopedHostedCpu other(1);
        CHECK(model_state.enter(smp::RcuMode::idle));
    }
    CHECK(tasks.synchronize_rcu());
    {
        const smp::ScopedHostedCpu other(1);
        model_state.resume();
    }
    {
        const smp::ScopedHostedCpu other(1);
        CHECK(domain.depart());
    }
    // A request during an active period needs another full pass.
    CHECK(domain.read_lock());
    CHECK(domain.read_lock());
    const auto first = domain.request_period();
    tasks.poll_grace_period();
    domain.call_rcu(
        head,
        [](RcuHead* h)
        {
            CHECK(domain.pending_callbacks(4) == 1);
            CHECK(domain.callbacks_run() < domain.barrier_target());
            domain.call_rcu(*h, [](RcuHead*) { ++callbacks; }, 4);
            CHECK(domain.pending_callbacks(4) == 2);
        },
        4
    );
    CHECK(head.target == first + 1);
    domain.read_unlock();
    domain.report_quiescent();
    tasks.poll_grace_period();
    CHECK(domain.grace_periods() < first);
    domain.read_unlock();
    domain.report_quiescent();
    tasks.poll_grace_period();
    CHECK(domain.grace_periods() == first && !domain.ready());
    CHECK(tasks.rcu_barrier());
    CHECK(domain.pending_callbacks(4) == 1);
    CHECK(tasks.rcu_barrier());
    CHECK(callbacks.load() == 3);

#if defined(OK_HOSTED_LOCK_MODEL)
    // The barrier on CPU 1 has tested its prefix when it first relaxes.
    static std::atomic<bool> entered{}, returned{};
    std::thread waiter(
        []
        {
            const smp::ScopedHostedCpu other(1);
            while (!entered.load())
            {
                std::this_thread::yield();
            }
            CHECK(tasks.rcu_barrier());
            returned = true;
        }
    );
    domain.call_rcu(
        head,
        [](RcuHead*)
        {
            ModelPlatform::relaxed = false;
            entered = true;
            while (!ModelPlatform::relaxed.load() && !returned.load())
            {
                std::this_thread::yield();
            }
            CHECK(!returned.load() && domain.pending_callbacks(4) == 1);
        },
        4
    );
    CHECK(tasks.rcu_barrier());
    waiter.join();
    CHECK(returned.load());
#endif
    {
        const smp::ScopedHostedCpu other(1);
        smp::BklGuard locked;
        CHECK(tasks.rcu_barrier().code() == StatusCode::denied);
        CHECK(!tasks.may_wait());
        CHECK(tasks.sleep(0).code() == StatusCode::denied);
        CHECK(tasks.synchronize_rcu().code() == StatusCode::denied);
    }
    CHECK(!domain.work_pending());
#if defined(OK_LOCK_DEBUG)
    {
        smp::RankedSpinLock<smp::LockRank::files> spin;
        const decltype(spin)::Guard locked(spin);
        CHECK(tasks.synchronize_rcu().code() == StatusCode::denied);
        CHECK(tasks.rcu_barrier().code() == StatusCode::denied);
        CHECK(!tasks.may_wait());
    }
    CHECK(!domain.work_pending());
#endif

    // A read-side section refuses to block.
    CHECK(domain.read_lock());
    CHECK(tasks.sleep(1 * ms).code() == StatusCode::denied);
    domain.read_unlock();
    CHECK(tasks.statistics().read_side_blocks == 1);
    const auto live = tasks.statistics().live;
    auto& unstarted = spawn(
        [](void*)
        {
            std::abort();
            return 0;
        },
        nullptr
    );
    {
        decltype(domain)::ReadGuard reader(domain);
        CHECK(tasks.rollback_created(unstarted));
    }
    CHECK(!tasks.known(&unstarted) && tasks.statistics().live == live);
    auto* owned = static_cast<Owned*>(unstarted.storage);
    HostedSwitch::free(unstarted.context);
    std::free(owned->stack);
    delete owned;
#if defined(OK_LOCK_DEBUG)
    auto errors = [](smp::RcuCheck check) { return model_state.local().counts[static_cast<usize>(check)].load(); };
    {
        decltype(domain)::ReadGuard outer(domain);
        decltype(domain)::ReadGuard inner(domain);
        CHECK(!tasks.may_wait());
        CHECK(!tasks.synchronize_rcu());
        CHECK(!tasks.rcu_barrier());
        KernelMutex mutex{};
        CHECK(!tasks.lock(mutex, WaitMode::uninterruptible));
        CHECK(tasks.try_lock(mutex) && tasks.unlock(mutex));
        tasks.yield();
        CHECK(!tasks.run_pending());
        CHECK(errors(smp::RcuCheck::transition) == 2);
        CHECK(errors(smp::RcuCheck::block) == 4);
    }
    domain.call_rcu(head, [](RcuHead*) { CHECK(!tasks.rcu_barrier()); });
    CHECK(tasks.rcu_barrier());
    CHECK(errors(smp::RcuCheck::barrier) == 1);
#endif
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Three host CPUs and the task CPU at once: other CPUs complete what tasks
// wait for, lock a mutex tasks hold, and read an RCU-protected object that a
// task replaces and poisons after synchronize_rcu. No reader ever sees a
// poisoned object, no increment is lost.
struct Object
{
    std::atomic<u32> alive{0};
};

std::atomic<Object*> published{nullptr};
std::atomic<bool> stop_readers{false};
std::atomic<u64> poisoned_reads{0}, reads{0};
KernelMutex race_mutex;
u64 race_counter = 0;
Completion race_ping;
std::atomic<u32> pings{0};

// A CPU outside any task waits interruptibly for a completion while another
// CPU completes it and a third raises and clears the first one's signal: no
// completion is lost (every one is consumed by a successful wait or still
// pending afterwards) and some waits were interrupted.
void interrupted_race()
{
    static Completion ping;
    constexpr u32 rounds = 20000;
    std::atomic<u32> successes{0}, interruptions{0}, timeouts{0};
    std::atomic<bool> stop{false};
    test::race(
        3,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 104729u};
            if (cpu == 1)
            {
                while (!stop.load())
                {
                    const auto status = tasks.wait_for(ping, WaitMode::interruptible, 1 * ms);
                    if (status)
                    {
                        successes.fetch_add(1);
                    }
                    else if (status.code() == StatusCode::interrupted)
                    {
                        interruptions.fetch_add(1);
                    }
                    else
                    {
                        timeouts.fetch_add(1);
                    }
                }
            }
            else if (cpu == 2)
            {
                for (u32 i = 0; i < rounds; ++i)
                {
                    tasks.complete(ping, false);
                    if (random.next() % 8 == 0)
                    {
                        std::this_thread::yield();
                    }
                }
                stop = true;
            }
            else
            {
                while (!stop.load())
                {
                    interrupt_cpu(1, random.next() % 2 == 0);
                    std::this_thread::yield();
                }
            }
        }
    );
    interrupt_cpu(1, false);
    u32 left = 0;
    while (tasks.try_wait(ping))
    {
        ++left;
    }
    CHECK(successes.load() + left == rounds);
    CHECK(test::lock_violations() == 0);
    std::printf(
        "interrupted race: successes=%u left=%u interrupted=%u timeouts=%u\n",
        successes.load(),
        left,
        interruptions.load(),
        timeouts.load()
    );
}

[[maybe_unused]] void concurrent()
{
    for (smp::CpuId cpu = 1; cpu < 4; ++cpu)
    {
        const smp::ScopedHostedCpu other(cpu);
        CHECK(domain.join());
    }
    published = new Object{};
    published.load()->alive = 1;
    auto& updater = spawn(
        [](void*)
        {
            for (int round = 0; round < 200; ++round)
            {
                auto* fresh = new Object{};
                fresh->alive = 1;
                auto* old = published.exchange(fresh);
                CHECK(tasks.synchronize_rcu());
                old->alive = 0xdead; // Poison, then free: no reader may still hold it (ASan sees a late read).
                delete old;
                CHECK(tasks.lock(race_mutex, WaitMode::uninterruptible));
                ++race_counter;
                CHECK(tasks.unlock(race_mutex));
                CHECK(tasks.wait_for(race_ping, WaitMode::uninterruptible, wait_forever));
            }
            return 0;
        },
        nullptr
    );
    tasks.wake(updater);
    std::atomic<bool> done{false};
    std::thread cpu0(
        [&]
        {
            const smp::ScopedHostedCpu scoped(0);
            while (!done.load())
            {
                if (!tasks.run_pending())
                {
                    std::this_thread::yield();
                }
            }
        }
    );
    test::race(
        3,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 7919u};
            while (!stop_readers.load())
            {
                CHECK(domain.read_lock());
                auto* object = published.load();
                for (int i = 0; i < 8; ++i)
                {
                    if (object->alive.load() != 1)
                    {
                        poisoned_reads.fetch_add(1);
                    }
                }
                domain.read_unlock();
                reads.fetch_add(1);
                domain.report_quiescent();
                tasks.poll_grace_period();
                if (random.next() % 4 == 0)
                {
                    CHECK(tasks.lock(race_mutex, WaitMode::uninterruptible));
                    ++race_counter;
                    CHECK(tasks.unlock(race_mutex));
                }
                if (cpu == 1)
                {
                    tasks.complete(race_ping, false);
                    pings.fetch_add(1);
                }
                if (cpu == 2 && random.next() % 16 == 0)
                {
                    CHECK(model_state.enter(smp::RcuMode::idle));
                    std::this_thread::yield();
                    model_state.resume();
                }
                if (updater.state == KernelTaskState::exited)
                {
                    stop_readers = true;
                }
            }
        }
    );
    done = true;
    cpu0.join();
    CHECK(updater.state == KernelTaskState::exited);
    {
        const smp::ScopedHostedCpu scoped(0);
        finish(updater);
    }
    CHECK(poisoned_reads.load() == 0 && reads.load() > 0);
    delete published.exchange(nullptr);
    CHECK(race_counter >= 200 && race_mutex.owner == nullptr);
    CHECK(ModelPlatform::kicks.load() > 0); // Wakes from other CPUs kick the task CPU.
    CHECK(test::lock_violations() == 0);
    for (smp::CpuId cpu = 1; cpu < 4; ++cpu)
    {
        const smp::ScopedHostedCpu other(cpu);
        CHECK(domain.depart());
    }
    interrupted_race();
    std::printf(
        "race: reads=%llu grace_periods=%llu pings=%u\n",
        static_cast<unsigned long long>(reads.load()),
        static_cast<unsigned long long>(domain.grace_periods()),
        pings.load()
    );
}
#endif

} // namespace

int main()
{
    record_reused();
    lifecycle();
    wait_queues();
    mutexes();
    mutex_retry();
    completions();
    interruptions();
    late_timer();
    timers();
    work_queues();
    work_cancellation();
    work_between_queues();
    work_freed_under_waiters();
    flush_outlasts_cancel();
    work_storage_reused();
    waits_of_functions();
    stop_with_late_item(false);
    stop_with_late_item(true);
    delayed_lifetime();
    remote_grace_wait();
    rcu();
    CHECK(tasks.statistics().canary_failures == 0 && tasks.statistics().live == 0);
#if defined(OK_HOSTED_LOCK_MODEL)
    mutex_owners();
    remote_stop();
    remote_destroy();
    WorkModel{}.run(40000);
    WaitModel::runs(1500);
    concurrent_work(20);
    concurrent_free(3000);
#if !defined(__SANITIZE_THREAD__) // It looks at a task's state without the lock.
    concurrent();
#endif
    std::puts("kernel tasks race model: pass");
#else
    std::puts("kernel tasks model: pass");
#endif
    return 0;
}
