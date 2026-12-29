// Include the defining unit for counter exhaustion and membership injection.
#include "../../src/core/module_tasks.cpp"
#include "../../src/smp/rcu_lifecycle.hpp"
#include "../kernel/points/rcu_stress.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/resources.hpp"
#include "rcu_trap.hpp"

#include <cstdio>
#include <thread>

using namespace ok;
using namespace ok::smp;

bool boot_idle(void (*inspect)());
int sdk_lookup(const std::atomic<int*>& root, void (*inspect)());
void module_reader(void (*inspect)(), const char* site);

std::span<const ModuleExportRecord> ok::kernel_module_exports()
{
    return {};
}

namespace ok::arch::smp
{
bool fail_start;
unsigned resets, setups;

Status start(ok::smp::CpuId cpu, u64, uptr, uptr)
{
    assert(cpu_record(cpu).state == static_cast<u8>(CpuState::starting));
    return fail_start ? Status::io_error("late clock answer") : Status::success();
}

void abandon(ok::smp::CpuId cpu, u64) noexcept
{
    assert(cpu_record(cpu).state == static_cast<u8>(CpuState::offline));
    ++resets;
}

void setup_local(ok::smp::CpuId) noexcept
{
    ++setups;
}
} // namespace ok::arch::smp

namespace
{
void stress_checks()
{
    namespace stress = ok::test::rcu_stress;
    stress::PublicationWindow single{0, false};
    assert(!single.restart_due(800'000'000) && !single.finished(1'599'999'999, 64));
    assert(single.finished(1'600'000'000, 64));
    stress::PublicationWindow multi{0, true};
    assert(!multi.restart_due(799'999'999) && multi.restart_due(800'000'000));
    multi.restarted(1'650'000'000, 64);
    assert(!multi.restart_due(2'450'000'000));
    assert(!multi.finished(1'650'000'001, 64) && !multi.finished(2'449'999'999, 127));
    assert(!multi.finished(2'450'000'000, 64) && multi.finished(2'450'000'000, 127));
    auto& version = stress::pool.front();
    version.sequence.store(1);
    rcu_publish(stress::root, &version);
    stress::start(1);
    assert(stress::read(0) && stress::covered(1, 1) && !stress::covered(3, 1));
    assert(!stress::failed.load());
    // Deliberately poison a still-published version.
    stress::poison(&version.head);
    assert(!stress::failed.load() && stress::read(0) && stress::failed.exchange(false));
    version.sequence.store(3);
    stress::poison(&version.head);
    assert(stress::failed.load() && stress::callbacks == 2);
    stress::start(0);
    rcu_publish(stress::root, nullptr);
}

void check_reader()
{
    assert(rcu_state.cpus[1].nesting == 1 && !rcu_state.cpus[0].nesting);
    assert(!boot_idle([] { assert(false); }));
    assert(!native_module_may_wait());
    auto& slot = native_module_loader().modules_[0];
    slot.state = NativeModuleState::live;
    slot.generation = 1;
    assert(
        native_module_workqueue_create({0, 1}, "reader", WorkQueueKind::ordered, 1).status().code()
        == StatusCode::denied
    );
}

void consumed_park_kick()
{
    auto& record = cpu_record(1);
    const auto online = smp::detail::online.exchange(3);
    const auto sender = smp::detail::ipi_sender;
    smp::detail::ipi_sender = [](CpuId cpu, u64) noexcept
    {
        assert(cpu == 1 && return_work[cpu].pending());
        assert(cpu_record(cpu).state.load() == static_cast<u8>(CpuState::stopping));
    };
    for (bool admitted : {false, true})
    {
        record.state.store(static_cast<u8>(CpuState::online));
        {
            ScopedHostedCpu target(1);
            return_work[1].begin();
            assert(record.state.load() == static_cast<u8>(CpuState::online));
            if (admitted)
            {
                assert(return_work[1].try_idle());
            }
        }
        const auto before = record.user_generation.load();
        assert(smp::detail::request_park(1) == before);
        ScopedHostedCpu target(1);
        assert((receive_ipi() & (ipi_kick | ipi_reschedule)) == (ipi_kick | ipi_reschedule));
        assert(!return_work[1].try_idle());
        return_work[1].begin();
        assert(record.state.load() == static_cast<u8>(CpuState::stopping));
    }
    smp::detail::online.store(online);
    smp::detail::ipi_sender = sender;
}

void mixed_clients()
{
    static_assert(decltype(rcu_state)::capacity == max_cpus);
    static_assert(std::is_same_v<decltype(rcu)::Coordinator, RankedSpinLock<LockRank::module_rcu>>);
    ScopedHostedCpu target(1);
    auto& record = cpu_record(1);
    record.hardware_id = 47;
    arch::smp::fail_start = true;
    assert(!smp::detail::launch_secondary(1));
    assert(arch::smp::resets == 1 && !smp::detail::admit_secondary(record, 1, 47));
    assert(!arch::smp::setups && !rcu_participating(1));
    arch::smp::fail_start = false;
    assert(smp::detail::launch_secondary(1));
    assert(!smp::detail::finish_admission(1) && arch::smp::resets == 2);
    assert(!smp::detail::admit_secondary(record, 1, 47) && !arch::smp::setups);
    assert(smp::detail::launch_secondary(1));
    assert(!smp::detail::admit_secondary(record, 1, 48));
    assert(smp::detail::finish_start(record) == CpuState::halted && !rcu_participating(1));
    assert(smp::detail::launch_secondary(1));
    assert(smp::detail::admit_secondary(record, 1, 47));
    assert(smp::detail::finish_start(record) == CpuState::online && rcu_participating(1));
    assert(boot_idle(
        []
        {
            assert(!rcu_state.active() && rcu_state.cpus[0].passes == 0);
            const ScopedHostedCpu boot(0);
            static_cast<void>(rcu.request_period());
            rcu.poll_grace_period();
            rcu_checkpoint();
            assert(rcu.poll_grace_period());
        }
    ));
    assert(rcu_state.active() && !(rcu_state.local().passes & RcuCpu::sampled));
    // CPU 0 has passed its last pending check. No timer advances it.
    {
        static unsigned calls{};
        RcuHead head{};
        const ScopedHostedCpu boot(0);
        return_work[0].begin();
        sched::idle_window.begin();
        assert(!sched::kernel_tasks_pending() && sched::kernel_timer_deadline() == ~u64{0});
        assert(rcu_enter(RcuMode::idle));
        {
            const ScopedHostedCpu producer(1);
            call_rcu(head, [](RcuHead*) { ++calls; });
            assert(!sched::idle_window.valid() && return_work[0].pending());
            assert(!rcu.poll_grace_period());
            rcu_report();
            assert(rcu.poll_grace_period());
        }
        assert(!calls && sched::kernel_tasks_pending());
        rcu_resume();
        sched::idle_window.end();
        assert(sched::run_kernel_tasks() && calls == 1 && !sched::kernel_tasks_pending());
    }
    sched::set_task_owner_generation(0, 1);
    int data = 42;
    std::atomic<int*> root{&data};
    char site[] = "module";
    rcu_state.local().passes.fetch_or(RcuCpu::sampled);
    module_reader(check_reader, site);
    const auto diagnostic = rcu_diagnostics(1);
    const auto* checkpoint = rcu_state.local().last_checkpoint.load();
    site[0] = 'X';
    assert(diagnostic.first_reader && std::string_view(diagnostic.first_reader) == "rcu_guard_enter");
    assert(diagnostic.first_site && std::string_view(diagnostic.first_site) == "rcu_check");
    assert(checkpoint && std::string_view(checkpoint) == "rcu_checkpoint");
    assert(sdk_lookup(root, check_reader) == 42);
    assert(!rcu_state.reading());
    assert(
        native_module_workqueue_create({0, 1}, "outside", WorkQueueKind::ordered, 1).status().code()
        != StatusCode::denied
    );
    expect_trap(
        []
        {
            rcu_state.local().nesting = ~u32{0};
            native_module_rcu_read_lock();
        }
    );
    {
        RcuReadGuard guard;
        expect_trap(
            []
            {
                sched::AddressSpaceGate mm;
                sched::AddressSpaceGate::Hold scope(mm);
            }
        );
        expect_trap([] { net::ServiceScope scope; });
        expect_trap([&] { smp::detail::retire_participant(record); });
    }
    {
        net::ServiceScope outer;
        {
            net::ServiceScope inner;
        }
        assert(net::service_gate.owned_by_current_cpu());
    }
    smp::detail::retire_participant(record);
    assert(!rcu_participating(1));
    {
        // Cancel while the AP is trying to acquire the coordinator.
        ScopedHostedCpu boot(0);
        record.state = static_cast<u8>(CpuState::admitted);
        rcu.rcu_lock_.lock();
        std::thread ap(
            [&]
            {
                ScopedHostedCpu worker(1);
                assert(!smp::detail::admit_secondary(record, 1, 47));
            }
        );
        while (record.state == static_cast<u8>(CpuState::admitted))
        {
            std::this_thread::yield();
        }
        assert(smp::detail::finish_start(record) == CpuState::halted);
        rcu.rcu_lock_.unlock();
        ap.join();
        assert(!rcu_participating(1));
    }
    record.state = static_cast<u8>(CpuState::admitted);
    rcu_state.local().incarnation = ~u64{0};
    assert(!smp::detail::admit_secondary(record, 1, 47));
    assert(smp::detail::finish_start(record) == CpuState::halted && !rcu_participating(1));
    record.state = static_cast<u8>(CpuState::joining);
    assert(smp::detail::finish_start(record) == CpuState::halted);
    record.state = static_cast<u8>(CpuState::admitted);
    assert(smp::detail::finish_start(record) == CpuState::offline);
    assert(!smp::detail::admit_secondary(record, 1, 47));
}

bool destroyed;

void destructor()
{
    destroyed = true;
}

void submissions()
{
    auto& loader = native_module_loader();
    auto& entry = loader.modules_[4];
    entry.state = NativeModuleState::initializing;
    entry.generation = 51;
    sched::set_task_owner_generation(4, 51);
    const NativeModuleContext owner{4, 51};
    KernelTimer timer{[](KernelTimer*) { assert(false); }};
    {
        const Submission producer(owner);
        assert(producer);
        assert(!loader.discard(entry, 4, true) && entry.state == NativeModuleState::defunct);
        assert(!Submission(owner));
        tasks_instance.arm_timer(timer, 10, 4);
    }
    assert(!sched::kernel_tasks_clean(4));
    assert(native_module_timer_cancel(timer) && sched::kernel_tasks_clean(4));

    ModuleWorkQueue queue{};
    queues[0] = &queue;
    queue.owner = 5;
    DelayedWork work{};
    work.work.function = [](WorkItem*) { assert(false); };
    sched::set_task_owner_generation(5, 52);
    auto& live = loader.modules_[5];
    live.state = NativeModuleState::live;
    live.generation = 52;
    return_work[0].begin();
    sched::idle_window.begin();
    assert(native_module_queue_delayed_work({5, 52}, &queue, work, 10));
    assert(return_work[0].pending() && !sched::idle_window.valid() && sched::kernel_timer_deadline() == 10);
    sched::idle_window.end();
    // The timer still has to use the queue, which stays open and allocated.
    assert(native_module_workqueue_destroy({5, 52}, &queue).code() == StatusCode::busy);
    assert(native_module_mod_delayed_work({5, 52}, &queue, work, 10));
    live.state = NativeModuleState::empty;
    sched::set_task_owner_generation(5, 0);
    assert(!native_module_mod_delayed_work({5, 52}, &queue, work, 20));
    assert(work.timer.deadline == 10 && !sched::kernel_tasks_clean(5));
    assert(native_module_cancel_delayed_work(work) && sched::kernel_tasks_clean(5));
    assert(!native_module_queue_work(&queue, work.work));
    sched::set_task_owner_generation(5, 53);
    native_module_timer_arm({5, 52}, timer, 10);
    assert(!native_module_queue_delayed_work({5, 52}, &queue, work, 10));
    assert(sched::kernel_tasks_clean(5));
    native_module_timer_arm({5, 53}, timer, 10);
    assert(native_module_timer_cancel(timer));
    // Destroying a queue waits for a call that found it before.
    live.state = NativeModuleState::live;
    live.generation = 53;
    std::atomic<bool> pinned{}, released{};
    std::thread user(
        [&]
        {
            ScopedHostedCpu here(1);
            const QueueUse use(&queue);
            assert(use);
            pinned = true;
            while (true)
            {
                RegistryLock::Guard guard(registry_lock);
                if (!known_queue(&queue))
                {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            released = true;
        }
    );
    while (!pinned)
    {
        std::this_thread::yield();
    }
    // This queue lives on the stack, so only the last step fails.
    assert(!native_module_workqueue_destroy({5, 53}, &queue) && released && queue.stopping && !queues[0]);
    user.join();
    assert(!native_module_queue_work(&queue, work.work));
    live.state = NativeModuleState::empty;
    sched::set_task_owner_generation(5, 0);

    alignas(16) u8 stack[4096]{};
    KernelTask task{};
    assert(tasks_instance.create(
        task,
        reinterpret_cast<uptr>(stack),
        sizeof(stack),
        [](void*) { return 0; },
        nullptr,
        "unstarted",
        5,
        nullptr
    ));
    assert(!sched::kernel_tasks_clean(5));
    assert(tasks_instance.rollback_created(task) && sched::kernel_tasks_clean(5));
}

void teardown()
{
    auto& loader = native_module_loader();
    static void (*table[])() = {destructor};
    for (auto state : {NativeModuleState::initializing, NativeModuleState::exiting})
    {
        const NativeModuleContext owner{state == NativeModuleState::initializing ? 1u : 2u, 42};
        auto& entry = loader.modules_[owner.slot];
        entry.state = state;
        entry.generation = owner.generation;
        entry.base = reinterpret_cast<uptr>(table);
        entry.fini_sections = entry.fini_counts[0] = 1;
        sched::set_task_owner_generation(owner.slot, owner.generation);
        if (state == NativeModuleState::initializing)
        {
            assert(loader.publish_device(owner, ModuleDeviceClass::generic, "unused", "test", &entry));
        }
        RcuHead head{};
        native_module_call_rcu(owner, head, [](RcuHead*) { assert(!destroyed); });
        assert(head.target);
        if (state == NativeModuleState::initializing)
        {
            assert(!loader.discard(entry, owner.slot, true));
            assert(entry.devices == 0);
            assert(loader.publish_device({0, 1}, ModuleDeviceClass::generic, "unused", "test", &loader));
            assert(loader.withdraw_device({0, 1}, "unused"));
            assert(native_module_rcu_barrier());
        }
        else
        {
            rcu.poll_grace_period();
            rcu_report();
            assert(rcu.poll_grace_period());
            assert(rcu.run_callbacks(
                [&](auto fn, auto* h)
                {
                    assert(!loader.discard(entry, owner.slot, true));
                    fn(h);
                }
            ));
        }
        assert(!destroyed && entry.state == NativeModuleState::defunct);
        native_module_call_rcu(owner, head, [](RcuHead*) { assert(false); });
        assert(!head.target);
    }
    // A destructor cannot submit. Reopening a slot must reject old contexts.
    auto& clean = loader.modules_[3];
    clean.state = NativeModuleState::exiting;
    clean.generation = 44;
    clean.base = reinterpret_cast<uptr>(table);
    clean.fini_sections = clean.fini_counts[0] = 1;
    sched::set_task_owner_generation(3, 44);
    table[0] = []
    {
        static KernelTimer timer{[](KernelTimer*) { assert(false); }};
        native_module_timer_arm({3, 44}, timer, 10);
        assert(timer.state == sched::TimerState::idle);
        ModuleWorkQueue queue{};
        queue.owner = 3;
        queues[0] = &queue;
        DelayedWork work{};
        work.work.function = [](WorkItem*) { assert(false); };
        assert(!native_module_queue_delayed_work({3, 44}, &queue, work, 10));
        assert(!native_module_mod_delayed_work({3, 44}, &queue, work, 10));
        assert(work.work.state == sched::WorkState::idle && !work.target);
        queues[0] = nullptr;
        static RcuHead late{};
        native_module_call_rcu({3, 44}, late, [](RcuHead*) { assert(false); });
        assert(!late.target);
        destroyed = true;
    };
    assert(loader.discard(clean, 3, true) && destroyed);
    sched::set_task_owner_generation(3, 45);
    RcuHead head{};
    native_module_call_rcu({3, 44}, head, [](RcuHead*) { assert(false); });
    assert(!head.target);
    native_module_call_rcu({3, 45}, head, [](RcuHead*) {});
    assert(head.target && native_module_rcu_barrier());
    sched::set_task_owner_generation(3, 0);
}

void device_names()
{
    auto& loader = native_module_loader();
    auto& owner = loader.modules_[6];
    owner.state = NativeModuleState::live;
    owner.generation = 55;
    assert(owner.name.assign("defunct"));
    const auto kind = ModuleDeviceClass::generic;
    assert(loader.publish_device({6, 55}, kind, "held", "test", &owner));
    assert(loader.publish_device({6, 55}, kind, "free", "test", &owner));
    auto reference = loader.acquire_device(kind, "held", "test");
    assert(reference);
    // Inject a retained consumer before an unused publication.
    assert(!loader.discard(owner, 6, true));
    assert(loader.find("defunct") == &owner && owner.devices == 1);
    assert(loader.publish_device({0, 1}, kind, "free", "test", &loader));
    assert(loader.publish_device({0, 1}, kind, "held", "test", &loader).code() == StatusCode::already_exists);
    assert(loader.release_device(reference.value()) && owner.devices == 0);
    assert(loader.publish_device({0, 1}, kind, "held", "test", &loader));

    auto& live = loader.modules_[0];
    assert(live.name.assign("publisher"));
    live.exit = [](NativeModuleContext&) { return Status::busy("retry"); };
    assert(!loader.unload("publisher") && live.state == NativeModuleState::live);
    assert(Submission({0, 1}));
    live.exit = [](NativeModuleContext&) { return Status::success(); };
    assert(!loader.unload("publisher") && live.state == NativeModuleState::defunct);
    assert(!live.devices && !Submission({0, 1}));
}

void exhaustion()
{
    static NativeModuleLoader loader;
    static memory::FrameAllocator frames;
    loader.frames_ = &frames;
    auto& owner = loader.modules_[0];
    owner.state = NativeModuleState::live;
    owner.generation = 1;
    loader.next_generation_ = ~u32{0};
    auto publish = [&](const char* name)
    { return loader.publish_device({0, 1}, ModuleDeviceClass::generic, name, "test", &owner); };
    assert(publish("last"));
    assert(loader.devices_[0].generation == ~u32{0});
    assert(publish("wrapped").code() == StatusCode::overflow);
    assert(loader.load({}).status().code() == StatusCode::overflow);
    assert(!loader.next_generation_ && loader.module_count() == 1);
    assert(owner.devices == 1 && !loader.devices_[1].generation);
    assert(loader.withdraw_device({0, 1}, "last"));
    assert(publish("last").code() == StatusCode::overflow);
}
} // namespace

int main()
{
    stress_checks();
    consumed_park_kick();
    mixed_clients();
    const BklGuard guard;
    submissions();
    teardown();
    device_names();
    exhaustion();
    std::puts("RCU mixed clients, loader and lifecycle: pass");
}
