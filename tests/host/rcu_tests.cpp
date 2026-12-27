// Hosted model. CPU identities and transitions are simulated.
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/rcu.hpp"

#include <cassert>
#include <cstdio>
#include <thread>

using namespace ok;
using namespace ok::smp;

u32 RcuPlatform::online_mask()
{
    return 1;
}

namespace
{
#if defined(OK_LOCK_DEBUG)
uptr count(RcuCheck check)
{
    return rcu_state.local().counts[static_cast<usize>(check)].load();
}

void discipline()
{
    auto& self = rcu_state.local();
    {
        RcuReadGuard outer("outer");
        RcuReadGuard inner("inner");
        assert(!check_class_wait("first wait"));
        ServingGate<LockRank::signal> gate;
        assert(gate.try_enter());
        gate.leave();
        assert(count(RcuCheck::block) == 1);
        assert(!gate.enter());
        SharedGate<LockRank::vfs_namespace> shared;
        assert(!shared.enter_shared());
        assert(!shared.enter_exclusive());
        RankedSpinLock<LockRank::ofd_position> position;
        position.lock();
        position.unlock();
        bkl_lock();
        bkl_unlock();
        quiesce_root(0);
        assert(count(RcuCheck::block) == 7);
        interrupt::lock_kernel_serving_interrupts();
        bkl_unlock();
        assert(!interrupt::wait_for_interrupt());
        serve_while_polling();
        assert(count(RcuCheck::block) == 10);
        begin_user(1);
        end_user();
        assert(count(RcuCheck::transition) == 1);
        assert(std::string_view(self.first_site.load()) == "first wait");
        assert(std::string_view(self.first_reader.load()) == "outer");
    }
    rcu.read_unlock();
    assert(count(RcuCheck::depth) == 1 && !rcu_state.reading());
    self.nesting.store(~u32{0});
    assert(!rcu.read_lock() && self.nesting.load() == ~u32{0});
    self.nesting.store(0);
    assert(count(RcuCheck::depth) == 2);
    {
        RcuReadGuard interrupted;
        TopHalfScope irq;
        assert(!rcu.read_lock());
        rcu.read_unlock();
        assert(rcu_state.reading());
    }
    assert(count(RcuCheck::context) == 2);
    auto* guard = new RcuReadGuard();
    {
        ScopedHostedCpu other(1);
        int value{};
        std::atomic<int*> root{&value};
        assert(!guard->load(root));
        delete guard;
        assert(count(RcuCheck::transition) == 2);
    }
    assert(rcu_state.reading());
    rcu.read_unlock();
    RcuHead head{};
    rcu.call_rcu(head, [](RcuHead*) { assert(!rcu.read_lock()); });
    rcu.call_rcu(head, [](RcuHead*) { assert(false); });
    assert(count(RcuCheck::retire) == 1);
    rcu.poll_grace_period();
    rcu.report_quiescent();
    rcu.poll_grace_period();
    assert(rcu.run_callbacks([](auto fn, auto* h) { fn(h); }));
    assert(count(RcuCheck::context) == 3);
}
#endif
} // namespace

int main()
{
    int value = 42;
    std::atomic<int*> root{};
    rcu_publish(root, &value);
    {
        RcuReadGuard guard;
        assert(*guard.load(root) == 42);
    }
#if defined(OK_LOCK_DEBUG)
    discipline();
#endif
    std::printf("RCU model: concurrent=%d debug=%d pass\n", concurrent_locks, lock_debug_enabled);
}
