// Fixture module "ok-fixture-tasks": exercises the blocking-context exports
// a Linux-API compatibility layer builds kthreads, workqueues, timers,
// msleep, mutexes, wait queues, completions and RCU on
// (ok/core/module_services.hpp, GPU plan K1 rows 8 to 11). The kernel test
// point calls exercise() on CPU 0 outside any task, so every wait here
// drives the module's own tasks, timers and grace periods; the tasks block
// for real. Each step checks its results; the kernel check reads the report,
// the module's accounts and the kernel's task statistics.

#include "ok/arch/clock.hpp"
#include "tasks_fixture.hpp"

namespace
{
using namespace ok;
using namespace ok::test::tasks_fixture;

NativeModuleContext module_context{};
TasksReport* report = nullptr;

u64 now()
{
    auto value = arch::monotonic_nanoseconds();
    return value ? value.value() : 0;
}

// ---- Tasks ----------------------------------------------------------------------

int sleeper(void*)
{
    const u64 start = now();
    if (!native_module_msleep(sleep_ms))
    {
        return -1;
    }
    report->sleep_ns = now() - start;
    return 5;
}

TaskWaitQueue never_queue{};

bool never(void*)
{
    return false;
}

int timed_waiter(void*)
{
    const u64 start = now();
    const auto status =
        native_module_wait_event(never_queue, &never, nullptr, WaitMode::uninterruptible, timed_wait_ms * ms);
    report->timed_wait_ns = now() - start;
    report->timed_out = status.code() == StatusCode::would_block;
    return 0;
}

TaskWaitQueue stop_queue{};

int interruptible_waiter(void*)
{
    const auto status = native_module_wait_event(stop_queue, &never, nullptr, WaitMode::interruptible);
    report->interrupted = status.code() == StatusCode::interrupted && native_module_task_should_stop();
    return report->interrupted ? 9 : 8;
}

KernelMutex counter_mutex{};
u32 counter = 0;

int incrementer(void*)
{
    for (u32 i = 0; i < mutex_rounds; ++i)
    {
        if (!native_module_mutex_lock(counter_mutex))
        {
            return -1;
        }
        const u32 seen = counter;
        native_module_task_yield(); // The other task runs while this one holds the lock.
        counter = seen + 1;
        if (!native_module_mutex_unlock(counter_mutex))
        {
            return -1;
        }
    }
    return 0;
}

Completion gate{};
u32 woken = 0;

int gate_waiter(void*)
{
    if (!native_module_wait_for_completion(gate))
    {
        return -1;
    }
    ++woken;
    return 0;
}

int rcu_synchronizer(void*)
{
    report->synchronized_in_task = native_module_synchronize_rcu().ok();
    return 0;
}

Result<KernelTask*> spawn(KernelTaskEntry entry, std::string_view name)
{
    auto task = native_module_task_create(module_context, entry, nullptr, name);
    if (task)
    {
        ++report->tasks_created;
    }
    return task;
}

// Runs a task to its end; its exit code.
Result<int> run(KernelTaskEntry entry, std::string_view name)
{
    auto task = spawn(entry, name);
    if (!task)
    {
        return task.status();
    }
    if (auto status = native_module_task_wake(task.value()); !status)
    {
        return status;
    }
    return native_module_task_stop(module_context, task.value());
}

// ---- Work items -------------------------------------------------------------------

u32 ordered_seen[ordered_items]{};
u32 ordered_count = 0;

void ordered_item(WorkItem* item)
{
    static_cast<void>(native_module_msleep(1)); // Items may sleep.
    ordered_seen[ordered_count++] = static_cast<u32>(reinterpret_cast<uptr>(item->data));
}

Completion handoff{};
bool first_done = false;

void unbound_first(WorkItem*)
{
    first_done = native_module_wait_for_completion(handoff, WaitMode::uninterruptible, 1000 * ms).ok();
}

void unbound_second(WorkItem*)
{
    native_module_complete(handoff);
}

u64 delayed_queued_at = 0;

void delayed_item(WorkItem*)
{
    report->delayed_ns = now() - delayed_queued_at;
}

bool cancelled_ran = false;

void cancelled_item(WorkItem*)
{
    cancelled_ran = true;
}

// ---- Timers and RCU --------------------------------------------------------------

u64 timer_armed_at = 0;

void timer_fired(KernelTimer* timer)
{
    report->timer_ns = now() - timer_armed_at;
    // Callbacks are atomic: a wait is refused.
    report->callback_wait_denied = native_module_msleep(1).code() == StatusCode::denied && !native_module_may_wait();
    native_module_complete(*static_cast<Completion*>(timer->data));
}

bool cancelled_timer_ran = false;

void cancelled_timer(KernelTimer*)
{
    cancelled_timer_ran = true;
}

void rcu_callback(RcuHead*)
{
    ++report->rcu_callbacks;
}

class Device final : public TasksFixtureDevice
{
public:
    Status exercise(TasksReport& out) override
    {
        report = &out;
        static_cast<void>(arch::initialize_clock()); // Idempotent; debug kernels test before the runtime starts it.
        if (now() == 0)
        {
            return Status::not_initialized("the monotonic clock does not run");
        }

        // Row 8 and 9: a task sleeps and returns; a task never started;
        // a timed wait; an interruptible wait ended by stop.
        auto exit = run(&sleeper, "sleeper");
        if (!exit)
        {
            return exit.status();
        }
        out.exit_code = exit.value();
        auto unstarted = spawn(&sleeper, "unstarted");
        if (!unstarted)
        {
            return unstarted.status();
        }
        auto unstarted_code = native_module_task_stop(module_context, unstarted.value());
        if (!unstarted_code)
        {
            return unstarted_code.status();
        }
        out.unstarted_code = unstarted_code.value();
        if (auto timed = run(&timed_waiter, "timed"); !timed)
        {
            return timed.status();
        }
        auto interruptible = spawn(&interruptible_waiter, "interruptible");
        if (!interruptible)
        {
            return interruptible.status();
        }
        static_cast<void>(native_module_task_wake(interruptible.value()));
        static_cast<void>(native_module_msleep(5)); // It blocks meanwhile.
        auto interrupted = native_module_task_stop(module_context, interruptible.value());
        if (!interrupted || interrupted.value() != 9)
        {
            return Status::fault("an interruptible wait did not end with the stop request");
        }

        // Row 10: two tasks contend for a mutex across yields.
        auto first = spawn(&incrementer, "mutex-a");
        auto second = spawn(&incrementer, "mutex-b");
        if (!first || !second)
        {
            return Status::no_memory("mutex tasks");
        }
        static_cast<void>(native_module_task_wake(first.value()));
        static_cast<void>(native_module_task_wake(second.value()));
        auto first_code = native_module_task_stop(module_context, first.value());
        auto second_code = native_module_task_stop(module_context, second.value());
        if (!first_code || !second_code || first_code.value() != 0 || second_code.value() != 0)
        {
            return Status::fault("mutex tasks failed");
        }
        out.mutex_counter = counter;
        out.contentions = counter_mutex.contentions;

        // Row 10: complete_all wakes both waiters.
        auto a = spawn(&gate_waiter, "gate-a");
        auto b = spawn(&gate_waiter, "gate-b");
        if (!a || !b)
        {
            return Status::no_memory("gate tasks");
        }
        static_cast<void>(native_module_task_wake(a.value()));
        static_cast<void>(native_module_task_wake(b.value()));
        static_cast<void>(native_module_msleep(5));
        native_module_complete_all(gate);
        if (!native_module_task_stop(module_context, a.value()) || !native_module_task_stop(module_context, b.value()))
        {
            return Status::fault("gate tasks failed");
        }
        out.completion_woken = woken;

        // Row 8: work queues.
        auto ordered = native_module_workqueue_create(module_context, "ordered", WorkQueueKind::ordered, 1);
        auto unbound = native_module_workqueue_create(module_context, "unbound", WorkQueueKind::unbound, 2);
        if (!ordered || !unbound)
        {
            return Status::no_memory("work queues");
        }
        WorkItem items[ordered_items]{};
        for (u32 i = 0; i < ordered_items; ++i)
        {
            items[i].function = &ordered_item;
            items[i].data = reinterpret_cast<void*>(static_cast<uptr>(i));
            if (!native_module_queue_work(ordered.value(), items[i]))
            {
                return Status::fault("ordered work was not queued");
            }
        }
        // Queueing a pending item does nothing.
        out.refusals += !native_module_queue_work(ordered.value(), items[ordered_items - 1]);
        if (auto status = native_module_flush_workqueue(ordered.value()); !status)
        {
            return status;
        }
        for (u32 i = 0; i < ordered_count; ++i)
        {
            out.ordered_in_order += ordered_seen[i] == i;
        }
        WorkItem one{}, two{};
        one.function = &unbound_first;
        two.function = &unbound_second;
        if (!native_module_queue_work(unbound.value(), one) || !native_module_queue_work(unbound.value(), two))
        {
            return Status::fault("unbound work was not queued");
        }
        if (auto status = native_module_flush_workqueue(unbound.value()); !status)
        {
            return status;
        }
        out.unbound_overlap = first_done;
        DelayedWork later{}, cancelled{};
        later.work.function = &delayed_item;
        cancelled.work.function = &cancelled_item;
        delayed_queued_at = now();
        if (!native_module_queue_delayed_work(module_context, unbound.value(), later, delayed_ms * ms)
            || !native_module_queue_delayed_work(module_context, unbound.value(), cancelled, 2 * delayed_ms * ms))
        {
            return Status::fault("delayed work was not queued");
        }
        auto was = native_module_cancel_delayed_work_sync(cancelled);
        if (!was || !was.value())
        {
            return Status::fault("pending delayed work was not cancelled");
        }
        if (auto flushed = native_module_flush_work(later.work); !flushed)
        {
            return flushed.status();
        }
        static_cast<void>(native_module_msleep(delayed_ms));
        if (auto status = native_module_flush_workqueue(unbound.value()); !status)
        {
            return status;
        }
        out.cancelled_work_ran = cancelled_ran;

        // Row 9: a timer fires; a cancelled one does not.
        Completion fired{};
        KernelTimer timer{}, disarmed{};
        timer.data = &fired;
        timer.callback = &timer_fired;
        disarmed.callback = &cancelled_timer;
        timer_armed_at = now();
        static_cast<void>(native_module_timer_arm(module_context, timer, timer_armed_at + timer_ms * ms));
        static_cast<void>(native_module_timer_arm(module_context, disarmed, timer_armed_at + 2 * timer_ms * ms));
        if (!native_module_timer_cancel(disarmed))
        {
            return Status::fault("an armed timer was not cancelled");
        }
        // Keep the observation window for the cancelled timer. A clock jump
        // can end the sleep before the task CPU dispatches pending callbacks.
        const auto slept = native_module_msleep(3 * timer_ms);
        const auto completed = native_module_wait_for_completion(fired, WaitMode::uninterruptible, 1000 * ms);
        auto sync = native_module_timer_cancel_sync(timer);
        out.cancelled_timer_ran = cancelled_timer_ran;
        if (!slept || !completed)
        {
            return Status::fault("timer callback did not complete after sleep");
        }
        if (!sync || sync.value())
        {
            return Status::fault("a fired timer reported pending");
        }

        // Row 11: a callback after a grace period, synchronize in a task and here.
        RcuHead head{};
        native_module_call_rcu(module_context, head, &rcu_callback);
        if (auto status = native_module_rcu_barrier(); !status)
        {
            return status;
        }
        if (auto synchronized = run(&rcu_synchronizer, "rcu"); !synchronized)
        {
            return synchronized.status();
        }
        if (auto status = native_module_synchronize_rcu(); !status)
        {
            return status;
        }
        native_module_rcu_read_lock();
        out.read_side_wait_denied = native_module_msleep(1).code() == StatusCode::denied;
        native_module_rcu_read_unlock();

        // Refusals.
        KernelMutex unowned{};
        out.refusals += native_module_mutex_unlock(unowned).code() == StatusCode::denied;
        out.refusals += native_module_usleep_range(10, 5).code() == StatusCode::invalid_argument;
        out.refusals +=
            native_module_workqueue_create(module_context, "none", WorkQueueKind::unbound, 0).status().code()
            == StatusCode::invalid_argument;
        out.refusals +=
            native_module_workqueue_create(module_context, "many", WorkQueueKind::unbound, 9).status().code()
            == StatusCode::invalid_argument;
        auto* forged = reinterpret_cast<ModuleWorkQueue*>(&unowned);
        out.refusals += !native_module_queue_work(forged, items[0]);
        out.refusals +=
            native_module_task_wake(reinterpret_cast<KernelTask*>(&unowned)).code() == StatusCode::invalid_argument;
        out.refusals +=
            native_module_task_stop(module_context, nullptr).status().code() == StatusCode::invalid_argument;
        out.refusals += native_module_task_create(module_context, nullptr, nullptr, "null").status().code()
                        == StatusCode::invalid_argument;
        // A sleep outside a task here drives; it still takes its time.
        const u64 before = now();
        if (!native_module_usleep_range(2000, 3000) || now() - before < 2 * ms)
        {
            return Status::fault("usleep_range returned early");
        }

        if (auto status = native_module_workqueue_destroy(module_context, ordered.value()); !status)
        {
            return status;
        }
        if (auto status = native_module_workqueue_destroy(module_context, unbound.value()); !status)
        {
            return status;
        }
        return Status::success();
    }
};

Device device;

Status init(NativeModuleContext& context)
{
    module_context = context;
    return native_module_publish_device(
        context,
        ModuleDeviceClass::generic,
        device_name,
        interface_name,
        static_cast<TasksFixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    return native_module_withdraw_device(context, device_name);
}
} // namespace

OK_NATIVE_MODULE("ok-fixture-tasks", "1", init, exit);
