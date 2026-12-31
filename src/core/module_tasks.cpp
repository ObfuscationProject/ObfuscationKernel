#if defined(OK_LIBLINUX_NET)
#include "../domain/boot.hpp"
#endif

// Blocking kernel contexts for native modules (ok/sched/kernel_tasks.hpp,
// GPU plan K1 rows 8 to 11): the kernel's BasicKernelTasks instance, the
// glue that charges task records, stacks and work queues to the calling
// module, the hooks the CPU loops call, and the exported calls of
// ok/core/module_services.hpp.

#include "../fs/storage_work.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/module_services.hpp"
#include "ok/sched/kernel_task_loop.hpp"

#if defined(OK_KERNEL_FREESTANDING)
#include "ok/arch/arch.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/kernel_mappings.hpp"
#include "ok/arch/task_switch.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"

namespace ok::user::native
{
// Images without a native runtime have no scheduler tickets to expire.
bool wait_for_module_event(interrupt::EventSequence&, usize, u64) __attribute__((weak));
} // namespace ok::user::native
#endif

#include <new>

#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_KERNEL_FREESTANDING)
extern "C" void ok_platform_console_write_char(char value);
#endif

// Weak: a build without the native runtime has no module call to interrupt.
namespace ok::sched
{
bool module_call_interrupted() noexcept __attribute__((weak));
} // namespace ok::sched

namespace ok
{
namespace
{
using sched::TaskContext;

bool calling_thread_interrupted()
{
    return &sched::module_call_interrupted != nullptr && sched::module_call_interrupted();
}

#if defined(OK_KERNEL_FREESTANDING)
struct Platform
{
    static u64 now_ns()
    {
        auto now = arch::monotonic_nanoseconds();
        // Debug kernels reach module tasks before the runtime starts the
        // clock; initialization is idempotent and belongs to the boot CPU.
        if (!now && smp::current_cpu() == 0 && arch::initialize_clock())
        {
            now = arch::monotonic_nanoseconds();
        }
        return now ? now.value() : 0;
    }

    static smp::CpuId cpu()
    {
        return smp::current_cpu();
    }

    static void kick(smp::CpuId cpu)
    {
        smp::send_ipi(cpu, smp::ipi_kick);
    }

    static void relax()
    {
        arch::ArchOperations::spin_pause();
        // A CPU waiting with interrupts masked still takes its lines and IPIs.
        if (interrupt::platform_irqs_started())
        {
            interrupt::serve_local_interrupts();
        }
    }

    // Outside tasks there is no task record for wake_up to enqueue.
    static inline constinit interrupt::EventSequence progress{};

    static usize observe()
    {
        return progress.observe();
    }

    static void notify()
    {
        interrupt::signal_event(progress);
    }

    static void await(usize expected, u64 deadline)
    {
        const bool owner = cpu() == 0 && &user::native::wait_for_module_event != nullptr;
        if (owner ? user::native::wait_for_module_event(progress, expected, deadline)
                  : interrupt::wait_for_event(progress, expected, deadline))
        {
            interrupt::service_slice_interrupts();
        }
        else
        {
            relax();
        }
    }

    // Before CPU 0 switches to a task: module code another CPU published,
    // and the floating-point state the switch saves (RISC-V mstatus.FS).
    static void synchronize_code()
    {
        arch::synchronize_published_code();
        arch::enable_task_floating_point();
    }

    static bool interrupted()
    {
        return calling_thread_interrupted();
    }
};

using Switch = arch::KernelTaskSwitch;
#else
// Hosted kernel models never run kernel tasks (creation is refused).
struct Platform
{
    static u64 now_ns()
    {
        return 0;
    }

    static smp::CpuId cpu()
    {
        return smp::current_cpu();
    }

    static void kick(smp::CpuId)
    {
    }

    static void relax()
    {
    }

    static void synchronize_code()
    {
    }

    // Hosted runtime models interrupt a module call's wait as the kernel does.
    static bool interrupted()
    {
        return calling_thread_interrupted();
    }
};

struct Switch
{
    static void prepare(TaskContext& to, uptr top, void (*)(void*), void*)
    {
        to.sp = top;
    }

    static void switch_to(TaskContext&, TaskContext&)
    {
    }
};
#endif

struct RcuPlatform
{
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_LOCK_MODEL)
    static constexpr bool concurrent = true;
#else
    static constexpr bool concurrent = false;
#endif
    static_assert(concurrent == smp::concurrent_locks);

    static smp::CpuId cpu()
    {
        if constexpr (concurrent)
        {
            const auto id = smp::current_cpu();
            if (id >= smp::max_cpus)
            {
                __builtin_trap();
            }
            return id;
        }
        return 0;
    }

    static void kick()
    {
        // A callback can arrive after the last pending check, before halt.
        static_cast<void>(sched::idle_window.interrupt());
        Platform::kick(0);
    }
#if defined(OK_LOCK_DEBUG)
    static u64 now_ns();
    static void report_stall(const smp::RcuStall& stall);
#endif
};

constinit smp::RcuState<RcuPlatform> rcu_state{};
constinit smp::BasicRcu<RcuPlatform> rcu{rcu_state};
using KernelTasks = sched::BasicKernelTasks<sched::FifoTaskPolicy, Switch, Platform, decltype(rcu)>;
constinit KernelTasks tasks_instance{rcu};

constexpr usize stack_order = 2; // 16 KiB.
constexpr usize max_work_queues = 32;

// A task's record and the page run of its stack, one heap object.
struct TaskAllocation
{
    KernelTask task{};
    memory::PhysicalFrame stack{};
};

struct WorkerArgument
{
    ModuleWorkQueue* queue{nullptr};
    usize index{0};
};

struct QueueAllocation
{
    ModuleWorkQueue queue{};
    std::array<WorkerArgument, sched::work_queue_max_active> workers{};
};

using RegistryLock = smp::FineLock<smp::LockRank::module_tasks>;
constinit RegistryLock registry_lock{};
constinit std::array<ModuleWorkQueue*, max_work_queues> queues{};

struct TaskOwner
{
    u32 generation{};
    usize submitting{};
};

constinit std::array<TaskOwner, max_native_modules> owners{};

// Cover the gap between checking the generation and publishing to any queue.
// Never hold the registry lock across allocation, enqueue or a wake.
class Submission final : NonCopyable
{
public:
    explicit Submission(const NativeModuleContext& context)
    {
        RegistryLock::Guard guard(registry_lock);
        if (context.slot < owners.size() && context.generation && owners[context.slot].generation == context.generation)
        {
            owner_ = &owners[context.slot];
            ++owner_->submitting;
        }
    }

    ~Submission()
    {
        if (owner_)
        {
            RegistryLock::Guard guard(registry_lock);
            --owner_->submitting;
        }
    }

    explicit operator bool() const
    {
        return owner_ != nullptr;
    }

private:
    TaskOwner* owner_{};
};

memory::ModuleMemory& services()
{
    return native_module_loader().module_memory();
}

Result<usize> slot_of(const NativeModuleContext& context)
{
    return native_module_loader().memory_slot(context);
}

Result<KernelTask*> create_task(usize slot, KernelTaskEntry entry, void* argument, std::string_view name)
{
#if !defined(OK_KERNEL_FREESTANDING)
    static_cast<void>(slot);
    static_cast<void>(entry);
    static_cast<void>(argument);
    static_cast<void>(name);
    return Status::unsupported("hosted kernel models run no kernel tasks");
#else
    if (entry == nullptr)
    {
        return Status::invalid_argument("kernel task needs an entry");
    }
    auto object = services().allocate(slot, sizeof(TaskAllocation), memory::AllocationContext::kernel);
    if (!object)
    {
        return object.status();
    }
    auto* allocation = new (object.value()) TaskAllocation{};
    auto stack = services().allocate_pages(slot, stack_order, memory::AllocationContext::kernel);
    if (!stack)
    {
        static_cast<void>(services().free(slot, object.value(), sizeof(TaskAllocation)));
        return stack.status();
    }
    allocation->stack = stack.value();
    const usize bytes = services().frames()->page_size() << stack_order;
    if (auto status = tasks_instance.create(
            allocation->task,
            stack.value().address,
            bytes,
            entry,
            argument,
            name,
            static_cast<u8>(slot),
            allocation
        );
        !status)
    {
        static_cast<void>(services().put_pages(stack.value()));
        static_cast<void>(services().free(slot, object.value(), sizeof(TaskAllocation)));
        return status;
    }
    return &allocation->task;
#endif
}

// Unregister before freeing the stack and task record.
Status destroy_task(KernelTask& task, bool unstarted = false)
{
    auto* allocation = static_cast<TaskAllocation*>(task.storage);
    const usize slot = task.owner;
    if (auto status = unstarted ? tasks_instance.rollback_created(task) : tasks_instance.release(task); !status)
    {
        return status;
    }
    const auto stack = allocation->stack;
    if (auto status = services().put_pages(stack); !status)
    {
        return status;
    }
    return services().free(slot, allocation, sizeof(TaskAllocation));
}

int worker_entry(void* argument)
{
    auto* worker = static_cast<WorkerArgument*>(argument);
    return tasks_instance.run_worker(*worker->queue, worker->index);
}

// Under registry_lock.
[[nodiscard]] bool known_queue(const ModuleWorkQueue* queue)
{
    if (queue == nullptr)
    {
        return false;
    }
    for (const auto* entry : queues)
    {
        if (entry == queue)
        {
            return queue->owner < owners.size() && owners[queue->owner].generation != 0;
        }
    }
    return false;
}

constinit sched::TaskWaitQueue queue_users{}; // Destroy waits here for the last use.

// Keeps a queue allocated from its lookup until the call returns.
class QueueUse final : NonCopyable
{
public:
    explicit QueueUse(ModuleWorkQueue* queue)
    {
        RegistryLock::Guard guard(registry_lock);
        if (known_queue(queue))
        {
            queue_ = queue;
            ++queue_->users;
        }
    }

    ~QueueUse()
    {
        bool last = false;
        if (queue_)
        {
            RegistryLock::Guard guard(registry_lock);
            last = --queue_->users == 0 && queue_->destroying;
        }
        if (last)
        {
            tasks_instance.wake_up(queue_users, 0);
        }
    }

    explicit operator bool() const
    {
        return queue_ != nullptr;
    }

private:
    ModuleWorkQueue* queue_{};
};
} // namespace

// Hosted models have no kernel image bounds (both are null) and load no modules.
extern "C" char _kernel_start[] __attribute__((weak)), _kernel_file_end[] __attribute__((weak));

static const char* diagnostic_site(const char* site, [[maybe_unused]] const char* fallback)
{
#if defined(OK_LOCK_DEBUG)
    // A module may unload before a diagnostic or stall snapshot is printed.
    const auto address = reinterpret_cast<uptr>(site);
    const auto end = reinterpret_cast<uptr>(_kernel_file_end);
    if (end && (address < reinterpret_cast<uptr>(_kernel_start) || address >= end))
    {
        return fallback;
    }
#endif
    return site;
}

namespace smp::detail
{
void rcu_checkpoint(const char* site)
{
    rcu_state.checkpoint(diagnostic_site(site, __func__));
}

bool rcu_check(RcuCheck check, const char* site)
{
    return rcu_state.outside(check, diagnostic_site(site, __func__));
}

bool rcu_enter(RcuMode mode, const char* site)
{
    return rcu_state.enter(mode, site);
}

void rcu_resume(const char* site)
{
    rcu_state.resume(site);
}
} // namespace smp::detail

bool smp::rcu_join()
{
    return rcu.join();
}

bool smp::rcu_depart()
{
    return rcu.depart();
}

bool smp::rcu_participating(CpuId cpu)
{
    return rcu.participating(cpu);
}

void smp::rcu_report(const char* site)
{
    rcu.report_quiescent(site);
}

void smp::call_rcu(RcuHead& head, void (*function)(RcuHead*))
{
    rcu.call_rcu(head, function);
}

#if defined(OK_RAM_DIRECTORY_INDEX)
namespace smp
{
bool rcu_reader_available()
{
    const auto& cpu = rcu_state.local();
    const auto id = RcuPlatform::cpu();
    return !cpu.callback && (id == 0 || cpu.joined) && rcu_state.active() && !(cpu_mode(id) & cpu_mode_top_half)
           && cpu.nesting.load(std::memory_order_relaxed) != ~u32{0};
}
} // namespace smp
#endif

smp::CpuId smp::rcu_guard_enter(const char* site)
{
    if (!rcu.read_lock(diagnostic_site(site, __func__)))
    {
        __builtin_trap();
    }
    return RcuPlatform::cpu();
}

bool smp::rcu_guard_valid(CpuId cpu)
{
    if (cpu != RcuPlatform::cpu() || !rcu_state.reading())
    {
        rcu_state.violation(RcuCheck::transition, "invalid RCU guard");
        return false;
    }
    return true;
}

void smp::rcu_guard_leave(CpuId cpu)
{
    if (!rcu_guard_valid(cpu))
    {
        __builtin_trap();
    }
    rcu.read_unlock();
}

#if defined(OK_LOCK_DEBUG)
smp::RcuDiagnostics smp::rcu_diagnostics(CpuId cpu)
{
    RcuDiagnostics result{};
    if (cpu < rcu_state.cpus.size())
    {
        const auto& record = rcu_state.cpus[cpu];
        result.first_site = record.first_site.load(std::memory_order_acquire);
        result.first_reader = record.first_reader.load(std::memory_order_relaxed);
        for (usize i = 0; i < result.counts.size(); ++i)
        {
            result.counts[i] = record.counts[i].load(std::memory_order_relaxed);
        }
    }
    return result;
}
#if defined(OK_ENABLE_TEST_POINTS)
void smp::reset_local_rcu_diagnostics()
{
    auto& local = rcu_state.local();
    for (auto& count : local.counts)
    {
        count.store(0);
    }
    local.first_site.store(nullptr);
    local.first_reader.store(nullptr);
}
#endif
#endif

Status smp::synchronize_rcu()
{
    return tasks_instance.synchronize_rcu();
}

Status smp::rcu_barrier()
{
    return tasks_instance.rcu_barrier();
}

// ---- Hooks of the CPU loops (ok/sched/kernel_task_loop.hpp) ------------------

namespace sched
{
bool run_kernel_tasks()
{
    return tasks_instance.run_pending();
}

bool kernel_tasks_pending()
{
    return tasks_instance.pending() || (Platform::cpu() == KernelTasks::task_cpu && fs::storage_deadline == 0);
}

u64 kernel_timer_deadline()
{
    const auto timer = tasks_instance.next_timer_deadline();
    return Platform::cpu() == KernelTasks::task_cpu && fs::storage_deadline < timer ? fs::storage_deadline : timer;
}

void set_task_owner_generation(usize slot, u32 generation)
{
    RegistryLock::Guard guard(registry_lock);
    if (slot >= owners.size() || (generation && (owners[slot].generation || owners[slot].submitting)))
    {
        __builtin_trap();
    }
    owners[slot].generation = generation;
}

bool kernel_tasks_clean(usize slot)
{
    {
        RegistryLock::Guard guard(registry_lock);
        if (slot >= owners.size() || owners[slot].submitting)
        {
            return false;
        }
    }
    const auto owner = static_cast<u8>(slot);
    return !tasks_instance.owns_tasks(owner) && tasks_instance.armed_timers(owner) == 0
           && rcu.pending_callbacks(owner) == 0;
}

KernelTaskStatistics kernel_task_statistics()
{
    return tasks_instance.statistics();
}

u64 kernel_grace_periods()
{
    return rcu.grace_periods();
}
} // namespace sched

#if defined(OK_LIBLINUX_NET)
namespace domain
{
namespace
{
struct Worker
{
    KernelTask task{};
    TaskWaitQueue waiters{};
    std::atomic<bool> pending{};
    alignas(16) u8 stack[64 * 1024]{};
};

constinit std::array<Worker, places> workers{};
constexpr std::array<std::string_view, places> names{"liblinux-net", "liblinux-gpu"};
} // namespace

Status create_worker(Place place)
{
    auto& own = workers[static_cast<usize>(place)];
    if (auto status = tasks_instance.create(
            own.task,
            reinterpret_cast<uptr>(own.stack),
            sizeof(own.stack),
            worker,
            reinterpret_cast<void*>(static_cast<uptr>(place)),
            names[static_cast<usize>(place)],
            0xff,
            nullptr
        );
        !status)
    {
        return status;
    }
    if (!tasks_instance.wake(own.task))
    {
        static_cast<void>(tasks_instance.rollback_created(own.task));
        return Status::busy("driver task could not start");
    }
    return {};
}

void wake(Place place)
{
    auto& own = workers[static_cast<usize>(place)];
    own.pending.store(true, std::memory_order_release);
    tasks_instance.wake_up(own.waiters, 1);
}

Status park(Place place, u64 timeout)
{
    auto& own = workers[static_cast<usize>(place)];
    return tasks_instance.wait(
        own.waiters,
        [](void* data) { return static_cast<Worker*>(data)->pending.exchange(false, std::memory_order_acquire); },
        &own,
        WaitMode::interruptible,
        timeout
    );
}

bool stopping()
{
    return tasks_instance.should_stop();
}

Status join_worker(Place place)
{
    auto& own = workers[static_cast<usize>(place)];
    const auto code = tasks_instance.stop(own.task);
    if (!code)
    {
        return code.status();
    }
    if (auto status = tasks_instance.release(own.task); !status)
    {
        return status;
    }
    __builtin_memset(own.stack, 0, sizeof(own.stack));
    return code.value() ? Status::io_error("domain stopped after failure") : Status{};
}
} // namespace domain
#endif

// ---- Row 8: kernel tasks --------------------------------------------------------

Result<KernelTask*> native_module_task_create(
    const NativeModuleContext& context,
    KernelTaskEntry entry,
    void* argument,
    std::string_view name
)
{
    const Submission submission(context);
    if (!submission)
    {
        return Status::denied("module task admission is closed");
    }
    return create_task(context.slot, entry, argument, name);
}

Status native_module_task_wake(KernelTask* task)
{
    if (!tasks_instance.known(task))
    {
        return Status::invalid_argument("not a kernel task");
    }
    static_cast<void>(tasks_instance.wake(*task));
    return Status::success();
}

Result<int> native_module_task_stop(const NativeModuleContext& context, KernelTask* task)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    if (!tasks_instance.known(task) || task->owner != slot.value())
    {
        return Status::invalid_argument("not a kernel task of this module");
    }
    auto code = tasks_instance.stop(*task);
    if (!code)
    {
        return code.status();
    }
    if (auto status = destroy_task(*task); !status)
    {
        return status;
    }
    return code.value();
}

bool native_module_task_should_stop()
{
    return tasks_instance.should_stop();
}

KernelTask* native_module_task_current()
{
    return tasks_instance.current_task();
}

void native_module_task_yield()
{
    tasks_instance.yield();
}

bool native_module_may_wait()
{
    return tasks_instance.may_wait();
}

// ---- Row 8: work queues -------------------------------------------------------------

Result<ModuleWorkQueue*> native_module_workqueue_create(
    const NativeModuleContext& context,
    std::string_view name,
    WorkQueueKind kind,
    usize max_active
)
{
    if (!smp::check_class_wait(__func__) || !tasks_instance.may_wait())
    {
        return Status::denied("cannot create a work queue in this context");
    }
    const Submission submission(context);
    if (!submission)
    {
        return Status::denied("module task admission is closed");
    }
    const usize workers = kind == WorkQueueKind::ordered ? 1 : max_active;
    if ((kind != WorkQueueKind::ordered && kind != WorkQueueKind::unbound) || workers == 0
        || workers > sched::work_queue_max_active)
    {
        return Status::invalid_argument("work queue kind or max_active is invalid");
    }
    auto object = services().allocate(context.slot, sizeof(QueueAllocation), memory::AllocationContext::kernel);
    if (!object)
    {
        return object.status();
    }
    auto* allocation = new (object.value()) QueueAllocation{};
    auto& queue = allocation->queue;
    for (usize i = 0; i < name.size() && i + 1 < queue.name.size(); ++i)
    {
        queue.name[i] = name[i];
    }
    std::array<KernelTask*, sched::work_queue_max_active> created{};
    Status status{};
    usize made = 0;
    for (; made < workers; ++made)
    {
        allocation->workers[made] = {&queue, made};
        auto task = create_task(context.slot, &worker_entry, &allocation->workers[made], name);
        if (!task)
        {
            status = task.status();
            break;
        }
        created[made] = task.value();
    }
    bool registered = false;
    if (status)
    {
        RegistryLock::Guard guard(registry_lock);
        for (auto& entry : queues)
        {
            if (entry == nullptr)
            {
                entry = &queue;
                registered = true;
                break;
            }
        }
        if (!registered)
        {
            status = Status::overflow("work queue table is full");
        }
    }
    if (status)
    {
        status = tasks_instance.start_work_queue(queue, kind, {created.data(), workers}, static_cast<u8>(context.slot));
    }
    if (!status)
    {
        for (usize i = 0; i < made; ++i)
        {
            if (!destroy_task(*created[i], true))
            {
                // A registered worker could still reach the allocation.
                __builtin_trap();
            }
        }
        if (registered)
        {
            RegistryLock::Guard guard(registry_lock);
            for (auto& entry : queues)
            {
                if (entry == &queue)
                {
                    entry = nullptr;
                }
            }
        }
        if (auto freed = services().free(context.slot, object.value(), sizeof(QueueAllocation)); !freed)
        {
            return freed;
        }
        return status;
    }
    return &queue;
}

Status native_module_workqueue_destroy(const NativeModuleContext& context, ModuleWorkQueue* queue)
{
    auto slot = slot_of(context);
    if (!slot)
    {
        return slot.status();
    }
    {
        RegistryLock::Guard guard(registry_lock);
        if (!known_queue(queue) || queue->owner != slot.value())
        {
            return Status::invalid_argument("not a work queue of this module");
        }
        if (queue->destroying)
        {
            return Status::busy("work queue is being destroyed");
        }
        queue->destroying = true;
    }
    if (auto status = tasks_instance.stop_work_queue(*queue); !status)
    {
        RegistryLock::Guard guard(registry_lock);
        queue->destroying = false;
        return status;
    }
    {
        // No call finds the queue from here on; those that did still use it.
        RegistryLock::Guard guard(registry_lock);
        for (auto& entry : queues)
        {
            if (entry == queue)
            {
                entry = nullptr;
            }
        }
    }
    if (auto status = tasks_instance.wait(
            queue_users,
            [](void* data)
            {
                RegistryLock::Guard guard(registry_lock);
                return static_cast<ModuleWorkQueue*>(data)->users == 0;
            },
            queue,
            WaitMode::uninterruptible,
            sched::wait_forever
        );
        !status)
    {
        return status;
    }
    for (usize i = 0; i < queue->workers; ++i)
    {
        if (auto status = destroy_task(*queue->worker[i]); !status)
        {
            return status;
        }
    }
    auto* allocation = reinterpret_cast<QueueAllocation*>(queue);
    return services().free(slot.value(), allocation, sizeof(QueueAllocation));
}

bool native_module_queue_work(ModuleWorkQueue* queue, WorkItem& item)
{
    const QueueUse use(queue);
    return use && item.function != nullptr && tasks_instance.queue_work(*queue, item);
}

bool native_module_queue_delayed_work(
    const NativeModuleContext& context,
    ModuleWorkQueue* queue,
    DelayedWork& work,
    u64 delay_ns
)
{
    const Submission submission(context);
    const QueueUse use(queue);
    if (!submission || !use || queue->owner != context.slot || work.work.function == nullptr)
    {
        return false;
    }
    return tasks_instance.queue_delayed(*queue, work, delay_ns, static_cast<u8>(context.slot));
}

bool native_module_mod_delayed_work(
    const NativeModuleContext& context,
    ModuleWorkQueue* queue,
    DelayedWork& work,
    u64 delay_ns
)
{
    const Submission submission(context);
    const QueueUse use(queue);
    if (!submission || !use || queue->owner != context.slot || work.work.function == nullptr)
    {
        return false;
    }
    return tasks_instance.modify_delayed(*queue, work, delay_ns, static_cast<u8>(context.slot));
}

Status native_module_flush_workqueue(ModuleWorkQueue* queue)
{
    const QueueUse use(queue);
    if (!use)
    {
        return Status::invalid_argument("not a work queue");
    }
    return tasks_instance.flush(*queue);
}

Result<bool> native_module_flush_work(WorkItem& item)
{
    return tasks_instance.flush_work(item);
}

Result<bool> native_module_cancel_work_sync(WorkItem& item)
{
    return tasks_instance.cancel_work_sync(item);
}

bool native_module_cancel_delayed_work(DelayedWork& work)
{
    return tasks_instance.cancel_delayed(work);
}

Result<bool> native_module_cancel_delayed_work_sync(DelayedWork& work)
{
    return tasks_instance.cancel_delayed_sync(work);
}

// ---- Row 9: timers and sleeps -----------------------------------------------------------

bool native_module_timer_arm(const NativeModuleContext& context, KernelTimer& timer, u64 deadline_ns)
{
    const Submission submission(context);
    if (!submission || timer.callback == nullptr)
    {
        return false;
    }
    return tasks_instance.arm_timer(timer, deadline_ns, static_cast<u8>(context.slot));
}

bool native_module_timer_cancel(KernelTimer& timer)
{
    return tasks_instance.cancel_timer(timer);
}

Result<bool> native_module_timer_cancel_sync(KernelTimer& timer)
{
    return tasks_instance.cancel_timer_sync(timer);
}

Status native_module_msleep(u64 milliseconds)
{
    return tasks_instance.sleep(milliseconds * 1'000'000);
}

Status native_module_usleep_range(u64 min_us, u64 max_us)
{
    if (max_us < min_us)
    {
        return Status::invalid_argument("usleep_range maximum is below its minimum");
    }
    return tasks_instance.sleep(min_us * 1'000);
}

// ---- Row 10: sleeping synchronization -------------------------------------------------

Status native_module_wait_event(
    TaskWaitQueue& queue,
    WaitCondition condition,
    void* data,
    WaitMode mode,
    u64 timeout_ns
)
{
    return tasks_instance.wait(queue, condition, data, mode, timeout_ns);
}

usize native_module_wake_up(TaskWaitQueue& queue, usize count)
{
    return tasks_instance.wake_up(queue, count);
}

void native_module_complete(Completion& completion)
{
    tasks_instance.complete(completion, false);
}

void native_module_complete_all(Completion& completion)
{
    tasks_instance.complete(completion, true);
}

Status native_module_wait_for_completion(Completion& completion, WaitMode mode, u64 timeout_ns)
{
    return tasks_instance.wait_for(completion, mode, timeout_ns);
}

bool native_module_try_wait_for_completion(Completion& completion)
{
    return tasks_instance.try_wait(completion);
}

Status native_module_mutex_lock(KernelMutex& mutex, WaitMode mode)
{
    return tasks_instance.lock(mutex, mode);
}

bool native_module_mutex_trylock(KernelMutex& mutex)
{
    return tasks_instance.try_lock(mutex);
}

Status native_module_mutex_unlock(KernelMutex& mutex)
{
    return tasks_instance.unlock(mutex);
}

// ---- Row 11: RCU ------------------------------------------------------------------------------

void native_module_rcu_read_lock()
{
    static_cast<void>(smp::rcu_guard_enter(__func__));
}

void native_module_rcu_read_unlock()
{
    rcu.read_unlock();
}

Status native_module_synchronize_rcu()
{
    return smp::synchronize_rcu();
}

void native_module_call_rcu(const NativeModuleContext& context, RcuHead& head, void (*function)(RcuHead*))
{
    const Submission submission(context);
    if (!submission)
    {
        rcu_state.violation(smp::RcuCheck::retire, "native_module_call_rcu");
        return;
    }
    rcu.call_rcu(head, function, static_cast<u8>(context.slot));
}

Status native_module_rcu_barrier()
{
    return smp::rcu_barrier();
}

// ---- Debug evidence with every secondary CPU online ---------------------------

#if defined(OK_ENABLE_TEST_POINTS)
namespace test
{
namespace
{
#if defined(OK_KERNEL_FREESTANDING)
alignas(4096) constinit u8 shootdown_page[4096]{};
#endif
void smp_emit(std::string_view text)
{
#if defined(OK_KERNEL_FREESTANDING)
    for (char value : text)
    {
        ok_platform_console_write_char(value);
    }
#else
    static_cast<void>(text);
#endif
}

void smp_emit_number(u64 value)
{
    char digits[24];
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
    {
        const char one[1] = {digits[--count]};
        smp_emit({one, 1});
    }
}
} // namespace

#if defined(OK_LOCK_DEBUG) && defined(OK_ARCH_SMP_START)
u64 take_longest_period_ns()
{
    return rcu.take_longest_period_ns();
}

Status stress_barrier(u64 timeout_ns)
{
    return tasks_instance.rcu_barrier(timeout_ns);
}
#endif

// After secondary bring-up (debug SMP boots): a grace period that every
// online CPU passes (the secondaries idle in their loops, an extended
// quiescent state), and on the window profiles a kernel window shootdown
// that every other online CPU completes (x86_64: the IPI and its flush in
// receive_ipi; aarch64: the broadcast invalidation).
void module_services_smp_check()
{
    const u64 periods = rcu.grace_periods();
    const bool grace_period = smp::synchronize_rcu().ok() && rcu.grace_periods() > periods;
    std::string_view shootdown = "none";
    bool flushed = true;
    u32 pending = 0;
#if defined(OK_KERNEL_FREESTANDING)
    using Ops = arch::KernelMappingOps;
    if constexpr (Ops::window)
    {
        auto window = Ops::prepare();
        if (!window)
        {
            flushed = false;
            smp_emit("OK_SMP_MODULE_SERVICES_WINDOW failed=");
            smp_emit(window.status().message());
            smp_emit("\n");
        }
        else
        {
            // The window's last page, which no live mapping holds here (the
            // test points released theirs).
            const uptr va = window.value().base + (window.value().pages - 1) * memory::kernel_mapping_page;
            Ops::install(va, arch::physical_address(shootdown_page), memory::MappingAttribute::cached);
            static_cast<void>(*reinterpret_cast<volatile const u8*>(va));
            Ops::clear(va);
            Ops::flush_local(va, 1);
            const u64 generation = Ops::shootdown();
            const u64 deadline = Ops::now_ns() + memory::kernel_mapping_flush_timeout_ns;
            while (!Ops::flushed(generation) && Ops::now_ns() < deadline)
            {
                Ops::kick(generation);
            }
            flushed = Ops::flushed(generation);
#if defined(__x86_64__)
            shootdown = "ipi";
            const u32 online = smp::online_mask();
            for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
            {
                if ((online & (u32{1} << cpu)) != 0
                    && arch::detail::kernel_mapping_flushed[cpu].load(std::memory_order_acquire) < generation)
                {
                    pending |= u32{1} << cpu;
                }
            }
#elif defined(__aarch64__)
            shootdown = "broadcast";
#else
            shootdown = "local";
#endif
        }
    }
#endif
    smp_emit("OK_SMP_MODULE_SERVICES scope=hardware cpus=");
#if defined(OK_KERNEL_FREESTANDING)
    smp_emit_number(smp::cpu_count(smp::online_mask()));
#else
    smp_emit_number(1);
#endif
    smp_emit(" grace_period=");
    smp_emit(grace_period ? "pass" : "fail");
    smp_emit(" shootdown=");
    smp_emit(shootdown);
    smp_emit(" flushed=");
    smp_emit(flushed ? "pass" : "fail");
    smp_emit(" pending=");
    smp_emit_number(pending);
    smp_emit("\n");
}
} // namespace test
#endif

#if defined(OK_LOCK_DEBUG)
u64 RcuPlatform::now_ns()
{
#if defined(OK_KERNEL_FREESTANDING)
    const auto time = arch::monotonic_nanoseconds();
    return time ? time.value() : 0;
#else
    return 0;
#endif
}

void RcuPlatform::report_stall([[maybe_unused]] const smp::RcuStall& stall)
{
#if defined(OK_ENABLE_TEST_POINTS)
    test::smp_emit("OK_RCU_STALL cpu=");
    test::smp_emit_number(stall.cpu);
    test::smp_emit(" period=");
    test::smp_emit_number(stall.period);
    test::smp_emit(" elapsed_ns=");
    test::smp_emit_number(stall.elapsed_ns);
    test::smp_emit(" depth=");
    test::smp_emit_number(stall.depth);
    test::smp_emit(" reader=");
    test::smp_emit(stall.reader ? stall.reader : "none");
    test::smp_emit(" checkpoint=");
    test::smp_emit(stall.checkpoint ? stall.checkpoint : "none");
    test::smp_emit("\n");
#endif
}
#endif
} // namespace ok
