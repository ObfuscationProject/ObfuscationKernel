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

void RcuPlatform::kick()
{
}
#if defined(OK_LOCK_DEBUG)
static u64 now;
static RcuStall last_stall;
static unsigned warnings;

u64 RcuPlatform::now_ns()
{
    return now;
}

void RcuPlatform::report_stall(const RcuStall& stall)
{
    last_stall = stall;
    ++warnings;
}
#endif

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
auto invoke = [](auto fn, RcuHead* head) { fn(head); };

void deferred()
{
    static bool ran;
    auto* head = new RcuHead{};
    {
        RcuReadGuard guard;
        rcu.call_rcu(
            *head,
            [](RcuHead* record)
            {
                ran = true;
                delete record;
            }
        );
        assert(rcu.work_pending() && !rcu.poll_grace_period());
        rcu.report_quiescent();
        assert(!rcu.poll_grace_period() && !ran);
    }
    rcu.report_quiescent();
    assert(rcu.poll_grace_period() && !ran);
    assert(rcu.run_callbacks(invoke) && ran && !rcu.work_pending());
}

#if defined(OK_HOSTED_LOCK_MODEL)
void start_period()
{
    const auto goal = rcu.request_period();
    assert(!rcu.poll_grace_period());
    assert(rcu.grace_periods() + 1 == goal);
    rcu_checkpoint();
}

void boundaries()
{
    RankedSpinLock<LockRank::frame> high;
    {
        ScopedHostedCpu other(1);
        assert(rcu.join());
    }
#if defined(OK_LOCK_DEBUG)
    {
        ScopedHostedCpu other(1);
        rcu.report_quiescent("before hold");
        assert(rcu.read_lock("held"));
    }
    static bool reclaimed{};
    RcuHead held{};
    rcu.call_rcu(held, [](RcuHead*) { reclaimed = true; });
    start_period();
    for (auto elapsed : {100'000'000u, 500'000'000u, 1'000'000'000u, 2'000'000'000u})
    {
        now = elapsed;
        assert(!rcu.poll_grace_period() && !rcu.ready() && !reclaimed);
    }
    assert(warnings == 2 && last_stall.cpu == 1 && last_stall.period == held.target && last_stall.depth == 1);
    assert(std::string_view(last_stall.reader) == "held" && std::string_view(last_stall.checkpoint) == "before hold");
    {
        ScopedHostedCpu other(1);
        rcu.read_unlock();
        serve_while_spinning();
    }
    assert(rcu.poll_grace_period() && rcu.run_callbacks(invoke) && reclaimed);
#endif
    for (const auto mode : {RcuMode::idle, RcuMode::user})
    {
        // Enter after sampling, then stay out for several whole periods.
        start_period();
        assert(!rcu.poll_grace_period());
        {
            ScopedHostedCpu other(1);
            assert(rcu_state.enter(mode));
        }
        assert(rcu.poll_grace_period());
        for (int i = 0; i < 8; ++i)
        {
            start_period();
            assert(rcu.poll_grace_period());
        }
        // Leave after sampling. A new reader cannot delay that period.
        start_period();
        {
            ScopedHostedCpu other(1);
            rcu_state.resume();
            rcu_state.resume();
            assert(rcu.read_lock());
        }
        assert(rcu.poll_grace_period());
        start_period();
        {
            ScopedHostedCpu other(1);
            assert(!rcu_state.enter(mode));
            assert(rcu_state.active());
            assert(!rcu.depart() && !rcu.join());
            rcu_checkpoint();
            rcu.report_quiescent();
        }
        // A failed stop or timeout does not release a reader.
        assert(!rcu.poll_grace_period());
        {
            ScopedHostedCpu other(1);
            rcu.read_unlock();
            const RankedSpinLock<LockRank::frame>::Guard held(high);
            rcu_checkpoint();
        }
        assert(rcu.poll_grace_period());
    }

    // The final pass discharges only the old incarnation. A fresh join
    // cannot delay an older period or inherit credit in the next one.
    static usize calls{};
    for (usize cycle = 0; cycle < 1000; ++cycle)
    {
        RcuHead head{};
        {
            ScopedHostedCpu other(1);
            rcu.call_rcu(head, [](RcuHead*) { ++calls; }, 7);
        }
        const auto prefix = rcu.barrier_target();
        assert(!rcu.poll_grace_period());
        rcu_checkpoint();
        assert(!rcu.poll_grace_period());
        {
            ScopedHostedCpu other(1);
            assert(rcu.depart() && !rcu.participating(1));
            assert(rcu.join() && rcu.participating(1));
            assert(rcu_state.local().incarnation == cycle + 2);
            assert(rcu.read_lock());
        }
        assert(rcu.poll_grace_period());
        {
            ScopedHostedCpu other(1);
            assert(!rcu.run_callbacks(invoke));
        }
        assert(rcu.callbacks_run() < prefix && rcu.pending_callbacks(7) == 1);
        assert(rcu.run_callbacks(invoke) && calls == cycle + 1 && rcu.callbacks_run() == prefix);
        start_period();
        assert(!rcu.poll_grace_period());
        {
            ScopedHostedCpu other(1);
            rcu.read_unlock();
            serve_while_polling();
        }
        assert(rcu.poll_grace_period());
    }
    {
        ScopedHostedCpu other(1);
        assert(rcu.depart());
    }
    assert(!rcu.depart());
#if defined(OK_LOCK_DEBUG)
    assert(count(RcuCheck::hotplug) == 1);
    ScopedHostedCpu other(1);
    assert(count(RcuCheck::hotplug) == 4);
#endif
}

struct Version
{
    RcuHead head{};
    usize number{};
    std::atomic<bool> live{true};
};

void publication()
{
    constexpr usize rounds = 1'000'000;
    static usize retired{};
    std::atomic<Version*> root{new Version{}};
    std::atomic<bool> ready{}, stop{};
    usize reads = 0;
    std::thread reader(
        [&]
        {
            ScopedHostedCpu other(1);
            assert(rcu.join());
            do
            {
                {
                    RcuReadGuard outer;
                    auto* version = outer.load(root);
                    RcuReadGuard inner;
                    const auto number = version->number;
                    assert(number <= rounds && version->live.load());
                    rcu_checkpoint();
                    assert(version->number == number && version->live.load());
                }
                ++reads;
                ready.store(true);
                assert(rcu_state.enter(reads % 2 ? RcuMode::user : RcuMode::idle));
                if (reads % 8 == 0)
                {
                    std::this_thread::yield();
                }
                rcu_state.resume();
                if (reads % 1024 == 0)
                {
                    assert(rcu.depart());
                    std::this_thread::yield();
                    assert(rcu.join());
                }
            } while (!stop.load());
            assert(rcu.depart());
        }
    );
    while (!ready.load())
    {
        std::this_thread::yield();
    }
    for (usize i = 1; i <= rounds; ++i)
    {
        auto* old = root.load(std::memory_order_relaxed);
        rcu_publish(root, new Version{{}, i});
        rcu.call_rcu(
            old->head,
            [](RcuHead* h)
            {
                auto* version = reinterpret_cast<Version*>(h);
                assert(version->live.exchange(false) && version->number == retired++);
                delete version;
            }
        );
        if (i % 32 == 0)
        {
            assert(!rcu.poll_grace_period());
            rcu_checkpoint();
            while (!rcu.poll_grace_period())
            {
                std::this_thread::yield();
            }
            assert(rcu.run_callbacks(invoke));
            assert(retired == i);
        }
    }
    stop.store(true);
    reader.join();
    delete root.load();
    assert(!rcu.work_pending() && reads > 0 && retired == rounds);
    assert(lock_violation_count(0) == 0 && lock_violation_count(1) == 0);
    std::printf("RCU model: reads=%zu retired=%zu hotplug=1000\n", reads, retired);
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
    rcu_publish(root, nullptr);
    assert(!root.load());
    rcu_state.local().passes.store(~u32{0} - 7);
    deferred();
#if defined(OK_HOSTED_LOCK_MODEL)
    boundaries();
    publication();
#endif
    std::printf("RCU model: concurrent=%d debug=%d pass\n", concurrent_locks, lock_debug_enabled);
}
