// Hosted model. CPU identities and transitions are simulated.
#include "../../src/fs/mapped_file.hpp"
#include "../../src/smp/rcu_pool.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/rcu.hpp"
#include "rcu_trap.hpp"

#include <cassert>
#include <cstdio>
#include <thread>

using namespace ok;
using namespace ok::smp;

struct RcuPlatform
{
    static constexpr bool concurrent = concurrent_locks;

    static inline thread_local usize lookups{};

    static CpuId cpu()
    {
        ++lookups;
        return concurrent ? current_cpu() : 0;
    }

    static void kick()
    {
    }
#if defined(OK_LOCK_DEBUG)
    static u64 now_ns();
    static void report_stall(const RcuStall& stall);
#endif
};

static RcuState<RcuPlatform> rcu_state;
static BasicRcu<RcuPlatform> rcu{rcu_state};

struct ModelGuard : decltype(rcu)::ReadGuard
{
    explicit ModelGuard(const char* site = __builtin_FUNCTION())
        : ReadGuard(rcu, site)
    {
    }
};

void ok::smp::detail::rcu_checkpoint(const char* site)
{
    rcu_state.checkpoint(site);
}

bool ok::smp::detail::rcu_check(RcuCheck check, const char* site)
{
    return rcu_state.outside(check, site);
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
        ModelGuard outer("outer");
        ModelGuard inner("inner");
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
        assert(position.try_lock());
        position.unlock();
        assert(bkl_try_lock());
        bkl_unlock();
        expect_trap([&] { position.lock(); });
        expect_trap([] { fs::mapped::Hold hold; });
        expect_trap([] { bkl_lock(); });
        expect_trap([] { quiesce_root(0); });
        expect_trap([] { interrupt::lock_kernel_serving_interrupts(); });
        assert(!interrupt::wait_for_interrupt());
        expect_trap([] { serve_while_polling(); });
        expect_trap([] { begin_user(1); });
        assert(count(RcuCheck::block) == 5);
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
        ModelGuard interrupted;
        TopHalfScope irq;
        assert(!rcu.read_lock());
        rcu.read_unlock();
        assert(rcu_state.reading());
    }
    assert(count(RcuCheck::context) == 2);
    auto* guard = new ModelGuard();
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

struct Index : RcuHead
{
    u32 value{};
};

template <usize Slots, usize Limit>
void optional_reservations()
{
    RcuPool<Index, Slots, Limit> pool;
    static_assert(pool.max_charge == 4 * sizeof(Index));
    auto first = pool.reserve_optional();
    auto second = pool.reserve_optional();
    assert(first.get() && second.get() && !pool.under_pressure());
    {
        auto third = pool.reserve_optional();
        assert(third.get() && pool.under_pressure());
        assert(!pool.reserve_optional().get() && pool.reserve().get());
        assert(pool.charged_bytes() == 3 * sizeof(Index));
    }
    assert(!pool.under_pressure() && pool.reserve_optional().get());
}

template <usize Slots, usize Limit>
void pressure()
{
    static RcuPool<Index, Slots, Limit> pool;
    static usize callbacks{};
    std::atomic<Index*> root{};
    {
        // Abandon construction after a successful reservation.
        auto pending = pool.reserve();
        assert(pending.get() && pool.charged_bytes() == sizeof(Index));
    }
    assert(!root.load() && !pool.charged_bytes());
    {
        ModelGuard held;
        for (u32 n = 1; n <= 2; ++n)
        {
            auto next = pool.reserve();
            assert(next.get());
            next.get()->value = n;
            next.publish(root);
            auto* old = held.load(root);
            rcu_publish(root, nullptr);
            rcu.call_rcu(
                *old,
                [](RcuHead* head)
                {
                    auto* index = static_cast<Index*>(head);
                    assert(index->value == ++callbacks);
                    index->value = 0;
                    pool.reclaim(head);
                }
            );
            assert(!rcu.poll_grace_period() && !rcu.run_callbacks(invoke));
            assert(old->value == n);
        }
        assert(!pool.reserve().get() && !root.load());
        assert(pool.charged_bytes() == 2 * sizeof(Index));
    }
    const auto prefix = rcu.barrier_target();
    for (usize n = 1; n <= 2; ++n)
    {
        rcu.report_quiescent();
        assert(rcu.poll_grace_period());
        assert(pool.charged_bytes() == (3 - n) * sizeof(Index));
        assert(rcu.run_callbacks(invoke) && callbacks == n);
        assert(pool.charged_bytes() == (2 - n) * sizeof(Index));
    }
    assert(rcu.callbacks_run() == prefix && pool.reserve().get());
}

void deferred()
{
    static bool ran;
    auto* head = new RcuHead{};
    {
        ModelGuard guard;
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
    assert(rcu.take_longest_period_ns() == 2'000'000'000);
    assert(rcu.take_longest_period_ns() == 0);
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
                    ModelGuard outer;
                    auto* version = outer.load(root);
                    ModelGuard inner;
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
    RcuPlatform::lookups = 0;
    assert(rcu_state.enter(RcuMode::user));
    rcu_state.resume();
    assert(RcuPlatform::lookups == 2);
    int value = 42;
    std::atomic<int*> root{};
    rcu_publish(root, &value);
    {
        ModelGuard guard;
        assert(*guard.load(root) == 42);
    }
#if defined(OK_LOCK_DEBUG)
    discipline();
#endif
    rcu_publish(root, nullptr);
    assert(!root.load());
    rcu_state.local().passes.store(~u32{0} - 7);
    deferred();
    optional_reservations<4, 6 * sizeof(Index)>();
    optional_reservations<6, 4 * sizeof(Index)>();
    pressure<2, 3 * sizeof(Index)>();
    pressure<3, 3 * sizeof(Index) - 1>();
#if defined(OK_HOSTED_LOCK_MODEL)
    boundaries();
    publication();
#endif
    std::printf("RCU model: concurrent=%d debug=%d pass\n", concurrent_locks, lock_debug_enabled);
}
