// Include the defining unit for counter exhaustion and membership injection.
#include "../../src/core/module_tasks.cpp"
#include "../../src/smp/rcu_lifecycle.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/resources.hpp"
#include "rcu_trap.hpp"

#include <cstdio>
#include <thread>

using namespace ok;
using namespace ok::smp;

bool boot_idle(void (*inspect)());
int sdk_lookup(const std::atomic<int*>& root, void (*inspect)());
void module_reader(void (*inspect)());

namespace
{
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

void mixed_clients()
{
    static_assert(decltype(rcu_state)::capacity == max_cpus);
    static_assert(std::is_same_v<decltype(rcu)::Coordinator, RankedSpinLock<LockRank::module_rcu>>);
    ScopedHostedCpu target(1);
    auto& record = cpu_record(1);
    record.hardware_id = 47;
    record.state = static_cast<u8>(CpuState::starting);
    assert(!smp::detail::admit_secondary(record, 1, 48));
    assert(smp::detail::finish_start(record) == CpuState::halted && !rcu_participating(1));
    record.state = static_cast<u8>(CpuState::starting);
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
    int data = 42;
    std::atomic<int*> root{&data};
    assert(sdk_lookup(root, check_reader) == 42);
    module_reader(check_reader);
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
        record.state = static_cast<u8>(CpuState::starting);
        rcu.rcu_lock_.lock();
        std::thread ap(
            [&]
            {
                ScopedHostedCpu worker(1);
                assert(!smp::detail::admit_secondary(record, 1, 47));
            }
        );
        while (record.state == static_cast<u8>(CpuState::starting))
        {
            std::this_thread::yield();
        }
        assert(smp::detail::finish_start(record) == CpuState::halted);
        rcu.rcu_lock_.unlock();
        ap.join();
        assert(!rcu_participating(1));
    }
    record.state = static_cast<u8>(CpuState::starting);
    rcu_state.local().incarnation = ~u64{0};
    assert(!smp::detail::admit_secondary(record, 1, 47));
    assert(smp::detail::finish_start(record) == CpuState::halted && !rcu_participating(1));
    record.state = static_cast<u8>(CpuState::joining);
    assert(smp::detail::finish_start(record) == CpuState::halted);
    record.state = static_cast<u8>(CpuState::starting);
    assert(smp::detail::finish_start(record) == CpuState::offline);
    assert(!smp::detail::admit_secondary(record, 1, 47));
}

bool destroyed;

void destructor()
{
    destroyed = true;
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
        sched::set_rcu_owner_generation(owner.slot, owner.generation);
        RcuHead head{};
        native_module_call_rcu(owner, head, [](RcuHead*) { assert(!destroyed); });
        assert(head.target);
        if (state == NativeModuleState::initializing)
        {
            assert(!loader.discard(entry, owner.slot, true));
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
    sched::set_rcu_owner_generation(3, 44);
    table[0] = []
    {
        static RcuHead late{};
        native_module_call_rcu({3, 44}, late, [](RcuHead*) { assert(false); });
        assert(!late.target);
        destroyed = true;
    };
    assert(loader.discard(clean, 3, true) && destroyed);
    sched::set_rcu_owner_generation(3, 45);
    RcuHead head{};
    native_module_call_rcu({3, 44}, head, [](RcuHead*) { assert(false); });
    assert(!head.target);
    native_module_call_rcu({3, 45}, head, [](RcuHead*) {});
    assert(head.target && native_module_rcu_barrier());
    sched::set_rcu_owner_generation(3, 0);
}
} // namespace

int main()
{
    mixed_clients();
    teardown();
    std::puts("RCU mixed clients, loader and lifecycle: pass");
}
