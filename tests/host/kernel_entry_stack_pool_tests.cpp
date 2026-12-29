#include "ok/memory/kernel_entry_stack_pool.hpp"

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <type_traits>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"

#include <atomic>
#endif

namespace ok::memory
{
struct KernelEntryStackPoolTestAccess
{
    static bool intact(const KernelEntryStackPool& pool, usize slot)
    {
        return pool.check_canaries(slot).ok();
    }

    static void last_generation(KernelEntryStackPool& pool)
    {
        pool.generation_ = ~u64{0} - 1;
    }

    static void last_epoch(KernelEntryStackPool& pool)
    {
        pool.epoch_ = ~u64{0} - 1;
    }
};
} // namespace ok::memory

namespace
{
using namespace ok;
using namespace ok::memory;
using Pool = KernelEntryStackPool;
using Owner = KernelEntryStackOwner;
using Handle = KernelEntryStackHandle;
using View = arch::execution::KernelEntryStackView;
static_assert(!std::is_copy_constructible_v<Pool> && !std::is_move_constructible_v<Pool>);
static_assert(std::is_trivially_copyable_v<Handle> && std::is_trivially_copyable_v<View>);
static_assert(Pool::fixture_slots == 256 && Pool::usable_bytes == 65536 && Pool::slot_stride == 73728);
static_assert(Pool::arena_bytes == 18 * 1024 * 1024);
alignas(Pool::page_size) std::array<std::byte, Pool::arena_bytes> backing{};
alignas(Pool::page_size) std::array<std::byte, Pool::arena_bytes> other_backing{};
// Atomic: the race models check from several host threads.
std::atomic<usize> checks{};

void check(bool condition, const char* message)
{
    ++checks;
    if (!condition)
    {
        std::fprintf(stderr, "FAIL kernel-entry-stack-pool checks=%zu: %s\n", checks.load(), message);
        std::exit(1);
    }
}

void status(Status result, StatusCode expected, const char* message)
{
    check(result.code() == expected, message);
}

void zero(std::span<const std::byte> bytes, const char* message)
{
    for (auto byte : bytes)
    {
        if (byte != std::byte{})
        {
            check(false, message);
            return;
        }
    }
    check(true, message);
}

void initialization_and_owner_checks()
{
    Pool pool, other;
    View empty;
    check(
        !empty.valid() && !empty.lower() && !empty.top() && !empty.owner_pid() && !empty.owner_tid(),
        "default view is inert"
    );
    status(pool.reserve({1, 1}).status(), StatusCode::not_initialized, "uninitialized reserve denied");
    status(pool.activate({}), StatusCode::invalid_argument, "null arena rejected");
    status(
        pool.activate(std::span(backing).first(backing.size() - 1)),
        StatusCode::invalid_argument,
        "short arena rejected"
    );
    status(
        pool.activate({backing.data() + 1, backing.size()}),
        StatusCode::invalid_argument,
        "misaligned arena rejected"
    );
    const uptr wrapping = ~uptr{0} - Pool::page_size + 1;
    status(
        pool.activate({reinterpret_cast<std::byte*>(wrapping), Pool::arena_bytes}),
        StatusCode::invalid_argument,
        "wrapping arena rejected before touching it"
    );
    check(pool.accounting().backing_bytes == 0, "failed initialization does not publish backing");
    check(pool.activate(backing).ok() && other.activate(other_backing).ok(), "two separately backed pools initialize");
    status(pool.activate(backing), StatusCode::already_exists, "reinitialization cannot revive stale views");
    status(pool.reserve({0, 1}).status(), StatusCode::invalid_argument, "PID zero rejected");
    status(pool.reserve({1, 0}).status(), StatusCode::invalid_argument, "TID zero rejected");
    auto first = pool.reserve({1, 2});
    check(first.ok(), "reserve first owner");
    const Handle handle = first.value();
    const auto top = pool.top(handle, {1, 2});
    check(
        top.ok() && top.value() == reinterpret_cast<uptr>(backing.data()) + Pool::canary_bytes + Pool::usable_bytes,
        "inactive top query uses canonical bounds"
    );
    check(pool.validate_inactive(handle, {1, 2}).ok(), "healthy inactive preflight succeeds");
    status(pool.reserve({1, 2}).status(), StatusCode::already_exists, "duplicate thread lease rejected");
    status(other.release(handle, {1, 2}), StatusCode::invalid_argument, "foreign pool handle rejected");
    status(pool.release(handle, {2, 2}), StatusCode::denied, "wrong PID cannot release lease");
    status(pool.release(handle, {1, 3}), StatusCode::denied, "wrong TID cannot release lease");
    Handle bad = handle;
    bad.slot = Pool::fixture_slots;
    status(pool.release(bad, {1, 2}), StatusCode::invalid_argument, "invalid slot rejected");
    bad = handle;
    ++bad.generation;
    status(pool.release(bad, {1, 2}), StatusCode::not_found, "forged generation rejected");
    status(
        pool.activate_entry(handle, {1, 2}, ok::smp::max_cpus).status(),
        StatusCode::invalid_argument,
        "out-of-range CPU rejected"
    );
    status(pool.activate_entry(handle, {9, 2}, 0).status(), StatusCode::denied, "foreign activation denied");
    status(pool.activate_entry(handle, {1, 2}, 0, 0).status(), StatusCode::fault, "zero cached top rejected");
    status(
        pool.activate_entry(handle, {1, 2}, 0, top.value() - 1).status(),
        StatusCode::fault,
        "wrong cached top rejected"
    );
    check(!pool.active_on(0) && !pool.accounting().activations, "bad top never activates");
    auto activated = pool.activate_entry(handle, {1, 2}, 0, top.value());
    check(activated.ok(), "activate owned lease");
    const View view = activated.value();
    check(view.valid() && view.owner_pid() == 1 && view.owner_tid() == 2, "view binds canonical owner");
    check(
        view.lower() % Pool::page_size == 0 && view.top() % Pool::page_size == 0
            && view.top() - view.lower() == Pool::usable_bytes,
        "view exposes full aligned 64 KiB stack"
    );
    status(pool.validate_inactive(handle, {1, 2}), StatusCode::busy, "inactive preflight rejects active lease");
    status(pool.top(handle, {1, 2}).status(), StatusCode::busy, "inactive top query rejects active lease");
    check(
        view.contains(view.lower()) && view.contains(view.top() - 1) && !view.contains(view.top())
            && !view.contains(view.lower() - 1) && !view.contains(view.lower(), ~usize{0}),
        "capture range bounds checked"
    );
    status(pool.release(handle, {1, 2}), StatusCode::busy, "active stack cannot be wiped");
    status(pool.activate_entry(handle, {1, 2}, 0).status(), StatusCode::busy, "nested activation denied");
    status(
        pool.activate_entry(handle, {1, 2}, 1).status(),
        StatusCode::busy,
        "active lease cannot run on a second CPU"
    );
    {
        auto second = pool.reserve({5, 6});
        check(second.ok(), "reserve a second CPU's lease");
        auto parallel = pool.activate_entry(second.value(), {5, 6}, 1);
        check(parallel.ok() && pool.accounting().active_slots == 2, "two CPUs hold one active lease each");
        check(pool.active_epoch(second.value(), {5, 6}, parallel.value()).ok(), "second CPU's view names its lease");
        status(
            pool.deactivate_entry(second.value(), {5, 6}, 0),
            StatusCode::denied,
            "another CPU cannot deactivate it"
        );
        check(
            pool.deactivate_entry(second.value(), {5, 6}, 1).ok() && view.valid(),
            "deactivating one CPU leaves the other active"
        );
        check(pool.release(second.value(), {5, 6}).ok(), "release the second CPU's lease");
    }
    status(pool.deactivate_entry(handle, {1, 2}, 1), StatusCode::denied, "wrong CPU cannot deactivate");
    check(view.valid(), "failed foreign deactivation preserves live view");
    check(pool.deactivate_entry(handle, {1, 2}, 0).ok(), "deactivate legitimate owner");
    check(!view.valid() && !view.lower() && !view.top() && !view.contains(0), "deactivation invalidates copied view");
    status(pool.deactivate_entry(handle, {1, 2}, 0), StatusCode::not_found, "double deactivation rejected");
    auto next = pool.activate_entry(handle, {1, 2}, 0);
    check(next.ok() && next.value().valid() && !view.valid(), "same lease gets a fresh activation epoch");
    check(pool.deactivate_entry(handle, {1, 2}, 0).ok(), "deactivate second epoch");
    unsigned detached{};
    const auto retire = [&]
    {
        ++detached;
        check(!pool.activate_entry(handle, {1, 2}, 0), "detached handle cannot reactivate");
        check(!pool.activate_entry(handle, {}, 0), "empty identity cannot claim the retiring row");
    };
    auto wrong_top = top.value() - 1;
    check(!pool.release_with(handle, {1, 2}, &wrong_top, retire) && !detached, "reject before retiring row");
#ifdef OK_HOSTED_LOCK_MODEL
    const auto scans = Pool::full_checks;
#endif
    check(pool.release_with(handle, {1, 2}, &top.value(), retire).ok() && detached == 1, "retire inactive owner once");
#ifdef OK_HOSTED_LOCK_MODEL
    check(Pool::full_checks == scans + 1, "one full guard check covers both row retirement and release");
#endif
    status(pool.release(handle, {1, 2}), StatusCode::not_found, "double release rejected");
    auto reused = pool.reserve({3, 4});
    check(
        reused.ok() && reused.value().slot == handle.slot && reused.value().generation != handle.generation,
        "released slot reuse receives fresh generation"
    );
    status(
        pool.activate_entry(handle, {1, 2}, 0).status(),
        StatusCode::not_found,
        "stale handle cannot activate reused slot"
    );
    check(pool.release(reused.value(), {3, 4}).ok(), "release reused slot");
    zero(std::span(backing).first(Pool::slot_stride), "release wipes full slot including canaries");
    const auto accounting = pool.accounting();
    check(
        accounting.leased_slots == 0 && accounting.active_slots == 0 && accounting.quarantined_slots == 0
            && accounting.reservations == 3 && accounting.releases == 3 && accounting.activations == 3
            && accounting.peak_slots == 2 && accounting.backing_bytes == Pool::arena_bytes,
        "ownership and activation accounting remains exact"
    );
}

void capacity_and_storage()
{
    Pool pool;
    check(pool.activate(backing).ok(), "capacity arena initialization");
    std::array<Handle, Pool::fixture_slots> handles{};
    std::array<View, Pool::fixture_slots> views{};
    for (usize i = 0; i < Pool::fixture_slots; ++i)
    {
        const Owner owner{7, i + 1};
        auto handle = pool.reserve(owner);
        check(handle.ok(), "reserve all 256 leases");
        handles[i] = handle.value();
        auto view = pool.activate_entry(handles[i], owner, 0);
        check(view.ok(), "activate each reserved lease");
        views[i] = view.value();
        auto* bytes = reinterpret_cast<std::byte*>(view.value().lower());
        zero({bytes, Pool::usable_bytes}, "new usable stack bytes are zero");
        bytes[0] = std::byte{0x13};
        bytes[Pool::usable_bytes - 1] = std::byte{0x37};
        if (i)
        {
            status(
                pool.activate_entry(handles[0], {7, 1}, 0).status(),
                StatusCode::busy,
                "only one active lease across owners"
            );
        }
        check(pool.deactivate_entry(handles[i], owner, 0).ok(), "complete each activation");
    }
    status(pool.reserve({9, 9}).status(), StatusCode::no_memory, "capacity exhaustion is explicit");
    check(
        pool.accounting().leased_slots == 256 && pool.accounting().leased_usable_bytes == 16 * 1024 * 1024,
        "canary backing charge distinct from usable stack bytes"
    );
    for (usize i = 0; i < Pool::fixture_slots; ++i)
    {
        check(!views[i].valid(), "saved activation stays inactive");
        auto bytes = std::span(backing).subspan(i * Pool::slot_stride + Pool::canary_bytes, Pool::usable_bytes);
        check(
            bytes.front() == std::byte{0x13} && bytes.back() == std::byte{0x37},
            "disjoint leases preserve their bytes"
        );
        check(pool.release(handles[i], {7, i + 1}).ok(), "release all leases");
    }
    zero(backing, "full retirement wipes arena");
    check(pool.accounting().releases == 256 && pool.accounting().peak_slots == 256, "capacity accounting exact");
}

void guard_coverage()
{
    Pool pool;
    check(pool.activate(backing).ok(), "guard arena initialization");
    const auto lease = pool.reserve({1, 1});
    check(lease.ok(), "guard lease");
    const auto slot = lease.value().slot;
    const auto intact = [&] { return KernelEntryStackPoolTestAccess::intact(pool, slot); };
    for (usize base : {usize{0}, Pool::canary_bytes + Pool::usable_bytes})
    {
        for (usize i = 0; i < Pool::canary_bytes; ++i)
        {
            auto& byte = backing[slot * Pool::slot_stride + base + i];
            byte ^= std::byte{1};
            check(!intact(), "every guard byte is checked");
            byte ^= std::byte{1};
        }
    }
    // Keep the original byte calculation as the hosted timing baseline.
    const auto byte_check = [&]
    {
        const auto* bytes = backing.data() + slot * Pool::slot_stride;
        for (usize i = 0; i < Pool::canary_bytes; ++i)
        {
            const usize offset = std::endian::native == std::endian::little ? i : (i ^ 7);
            const auto expected =
                std::byte{static_cast<u8>(0xa5u ^ slot ^ (lease.value().generation >> ((offset % 8) * 8)) ^ offset)};
            if (bytes[i] != expected || bytes[Pool::canary_bytes + Pool::usable_bytes + i] != expected)
            {
                return false;
            }
        }
        return true;
    };
    const auto measure = [](auto scan)
    {
        constexpr usize rounds = 10000;
        const auto start = std::chrono::steady_clock::now();
        for (usize i = 0; i < rounds; ++i)
        {
            std::atomic_signal_fence(std::memory_order_seq_cst);
            if (!scan())
            {
                check(false, "restored guards intact");
            }
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        return std::chrono::duration<double, std::nano>(elapsed).count() / rounds;
    };
    const auto before = measure(byte_check);
    std::printf("entry-stack canaries ns/check before=%.2f after=%.2f\n", before, measure(intact));
}

void guard_failure(bool suffix, unsigned path)
{
    Pool pool;
    check(pool.activate(backing).ok(), "corruption arena initialization");
    auto lease = pool.reserve({20, 21});
    auto healthy = pool.reserve({20, 22});
    check(lease.ok() && healthy.ok(), "two leases before corruption");
    View active;
    if (path == 1)
    {
        auto view = pool.activate_entry(lease.value(), {20, 21}, 0);
        check(view.ok(), "activate before corruption");
        active = view.value();
    }
    const usize index = path == 1 || path == 3
                            ? (suffix ? Pool::canary_bytes + Pool::usable_bytes : Pool::canary_bytes - 1)
                            : (suffix ? Pool::canary_bytes + Pool::usable_bytes + 731 : 511);
    backing[index] ^= std::byte{1};
    if (path == 1)
    {
        status(
            pool.activate_entry(lease.value(), {20, 21}, 1).status(),
            StatusCode::busy,
            "a second activation leaves the running CPU's lease alone"
        );
        status(
            pool.deactivate_entry(lease.value(), {20, 21}, 0),
            StatusCode::fault,
            "deactivation detects canary corruption"
        );
    }
    else if (path == 2)
    {
        status(
            pool.validate_inactive(lease.value(), {20, 21}),
            StatusCode::fault,
            "inactive preflight detects canary corruption"
        );
    }
    else if (path == 3)
    {
        status(
            pool.activate_entry(lease.value(), {20, 21}, 0).status(),
            StatusCode::fault,
            "activation detects canary corruption"
        );
    }
    else
    {
        status(pool.release(lease.value(), {20, 21}), StatusCode::fault, "release detects canary corruption");
    }
    check(
        !active.valid() && pool.accounting().active_slots == 0 && pool.accounting().quarantined_slots == 1,
        "corruption revokes views but keeps quarantined backing owned"
    );
    status(pool.reserve({30, 31}).status(), StatusCode::fault, "corrupted pool does not issue new leases");
    status(
        pool.activate_entry(healthy.value(), {20, 22}, 0).status(),
        StatusCode::fault,
        "corrupted pool cannot resume execution"
    );
    status(pool.release(lease.value(), {20, 21}), StatusCode::fault, "quarantined stack cannot be freed");
    check(pool.release(healthy.value(), {20, 22}).ok(), "unrelated healthy lease can still retire");
    check(
        pool.accounting().leased_slots == 1 && pool.accounting().releases == 1,
        "quarantine accounting does not pretend to reclaim"
    );
}

void transition_coverage(bool suffix, bool migrate)
{
    ok::memory::RowBits<Pool::capacity> bits;
    bits.set_active(31, true);
    bits.set_active(Pool::capacity - 1, true);
    check(
        !bits.active(30) && bits.active(31) && !bits.active(32) && bits.active(Pool::capacity - 1)
            && !bits.active(Pool::capacity),
        "point lookup never visits a neighbouring wait"
    );
    bits.set_active(31, false);
    check(!bits.active(31) && bits.active(Pool::capacity - 1), "wait owner cleared independently");
    Pool pool;
    constexpr Owner owner{11, 12};
    check(pool.activate(backing).ok(), "transition arena");
    const auto lease = pool.reserve(owner).value();
#ifdef OK_HOSTED_LOCK_MODEL
    const auto blocks = Pool::guard_blocks;
    check(KernelEntryStackPoolTestAccess::intact(pool, lease.slot), "both complete guards intact");
    check(Pool::guard_blocks - blocks == 16, "16 pairs of contiguous periods replace 512 word pairs");
    const auto scans = Pool::full_checks;
#endif
    const auto view = pool.activate_entry(lease, owner, 0).value();
    check(view.entry_top() == view.top() && view.entry_top(), "backend admits canonical bounds");
    check(
        pool.can_repeat(lease, owner, 0, view, view.lower(), view.top())
            && !pool.can_repeat(lease, owner, 0, view, view.top(), view.top())
            && !pool.can_repeat(lease, owner, 0, view, view.lower(), view.top() - 16),
        "repeat checks captured SP and cached top together"
    );
    Pool::RepeatEdges edges;
    const auto repeat = [&] { return pool.can_repeat(lease, owner, 0, view, 0, 0, &edges); };
    auto stale = lease;
    ++stale.generation;
    check(
        repeat() && !pool.can_repeat(lease, owner, 1, view) && !pool.can_repeat(stale, owner, 0, view)
            && !pool.can_repeat(lease, {11, 13}, 0, view),
        "repeat checks CPU, generation and identity"
    );
    const auto edge = suffix ? Pool::canary_bytes + Pool::usable_bytes : Pool::canary_bytes - 1;
    for (usize i = 0; i < 32; ++i)
    {
        auto& byte = backing[suffix ? edge + i : edge - i];
        byte ^= std::byte{1};
        check(!repeat(), "every inner byte vetoes repeat");
        byte ^= std::byte{1};
    }
    check(
        pool.suspend_entry(lease, owner, 0, view).ok() && !view.valid() && !view.entry_top(),
        "dispatch revokes hardware view"
    );
    const auto epoch = pool.inactive_epoch(lease, owner);
    check(epoch && pool.active_on(0) && !pool.release(lease, owner), "dispatch retains stack exclusively");
    check(
        !pool.continue_entry(stale, owner, 0, 0) && !pool.continue_entry(lease, owner, 1, 0),
        "reject foreign continuation"
    );
    const auto top = reinterpret_cast<uptr>(backing.data()) + Pool::canary_bytes + Pool::usable_bytes;
    auto next = pool.continue_entry(lease, owner, 0, top);
    check(next && !view.valid() && pool.accounting().activations == 1, "one activation, distinct views");
    check(pool.active_epoch(lease, owner, next.value()).value() != epoch.value(), "old epoch stays dead");
    check(!pool.inactive_epoch(lease, owner), "active view cannot authorize a wait");
    if (migrate)
    {
        check(pool.deactivate_entry(lease, owner, 0).ok(), "detach before service");
        backing[suffix ? edge + 32 : edge - 32] ^= std::byte{1};
        check(
            pool.inactive_epoch(lease, owner).ok() && !pool.inactive_epoch(stale, owner),
            "epoch lookup uses metadata"
        );
#ifdef OK_ENABLE_TEST_POINTS
        status(pool.activate_entry(lease, owner, 1).status(), StatusCode::fault, "debug activation checks gaps");
#else
        check(pool.activate_entry(lease, owner, 1).ok() && !next.value().valid(), "migration issues a fresh view");
        check(pool.deactivate_entry(lease, owner, 1).ok(), "migration keeps bounded checks");
#endif
    }
    else
    {
        backing[suffix ? edge + 32 : edge - 32] ^= std::byte{1};
#ifdef OK_ENABLE_TEST_POINTS
        status(pool.deactivate_entry(lease, owner, 0), StatusCode::fault, "debug deactivation checks gaps");
#else
        check(pool.deactivate_entry(lease, owner, 0).ok() && !next.value().valid(), "release checks edges");
#endif
    }
#ifndef OK_ENABLE_TEST_POINTS
#ifdef OK_HOSTED_LOCK_MODEL
    check(Pool::full_checks == scans, "no page scan on activation, repeat, dispatch or deactivation");
#endif
    status(pool.release(lease, owner), StatusCode::fault, "retirement checks gaps before reuse");
#elif defined(OK_HOSTED_LOCK_MODEL)
    check(Pool::full_checks > scans, "debug checks pages on transitions");
#endif
    check(pool.accounting().quarantined_slots == 1, "distant corruption quarantined");
}

void counter_exhaustion()
{
    Pool pool;
    check(pool.activate(backing).ok(), "overflow arena initialization");
    KernelEntryStackPoolTestAccess::last_generation(pool);
    auto last = pool.reserve({90, 91});
    check(last.ok() && last.value().generation == ~u64{0}, "final lease generation is usable");
    status(pool.reserve({90, 92}).status(), StatusCode::overflow, "lease generation never wraps");
    KernelEntryStackPoolTestAccess::last_epoch(pool);
    auto view = pool.activate_entry(last.value(), {90, 91}, 0);
    check(view.ok(), "final activation epoch is usable");
    check(pool.deactivate_entry(last.value(), {90, 91}, 0).ok(), "final epoch can deactivate");
    status(
        pool.activate_entry(last.value(), {90, 91}, 0).status(),
        StatusCode::overflow,
        "activation epoch never wraps"
    );
    check(!view.value().valid(), "exhausted activation cannot revive old view");
    check(pool.release(last.value(), {90, 91}).ok(), "counter exhaustion still permits retirement");
}
#if defined(OK_HOSTED_LOCK_MODEL)
// Four CPUs reserve, activate (each on itself), write their stacks,
// deactivate and release leases at once; a fifth reads the accounting. Every
// lease stays with its thread, its stack bytes with its owner, no canary is
// damaged and every slot comes back clean.
void concurrent_leases()
{
    static Pool pool;
    check(pool.activate(backing).ok(), "race arena activation");
    std::atomic<u64> foreign{0}, activations{0};
    std::atomic<bool> done{false};
    ok::test::race(
        5,
        [&](unsigned cpu)
        {
            if (cpu == 5)
            {
                while (!done.load())
                {
                    const auto accounting = pool.accounting();
                    check(accounting.active_slots <= 4 && accounting.quarantined_slots == 0, "race accounting");
                }
                return;
            }
            ok::test::Sequence random{cpu * 37u};
            for (u64 round = 1; round <= 3000; ++round)
            {
                const Owner owner{cpu, round};
                auto handle = pool.reserve(owner);
                check(handle.ok(), "race reserve");
                auto view = pool.activate_entry(handle.value(), owner, static_cast<u16>(cpu));
                check(view.ok() && view.value().valid() && view.value().owner_tid() == round, "race activation");
                auto* stack = reinterpret_cast<u64*>(view.value().top() - 64);
                for (usize i = 0; i < 8; ++i)
                {
                    stack[i] = round * 8 + i + cpu;
                }
                if (random.next() % 3 == 0)
                {
                    std::this_thread::yield();
                }
                for (usize i = 0; i < 8; ++i)
                {
                    if (stack[i] != round * 8 + i + cpu)
                    {
                        ++foreign;
                    }
                }
                check(pool.deactivate_entry(handle.value(), owner, static_cast<u16>(cpu)).ok(), "race deactivate");
                check(pool.release(handle.value(), owner).ok(), "race release");
                activations.fetch_add(1);
            }
            if (cpu == 4)
            {
                done.store(true);
            }
        }
    );
    done.store(true);
    const auto accounting = pool.accounting();
    check(
        foreign == 0 && accounting.leased_slots == 0 && accounting.active_slots == 0
            && accounting.quarantined_slots == 0 && accounting.releases == activations.load(),
        "race leases balance"
    );
    zero(backing, "race leaves the arena clean");
    check(ok::test::lock_violations() == 0 && ok::test::lock_checks() == 0, "race lock order");
    std::printf(
        "kernel-entry-stack-pool race cpus=4 leases=%llu foreign=0\n",
        static_cast<unsigned long long>(activations.load())
    );
}
#endif
} // namespace

int main()
{
    initialization_and_owner_checks();
    capacity_and_storage();
    guard_coverage();
    for (bool suffix : {false, true})
    {
        transition_coverage(suffix, false);
        transition_coverage(suffix, true);
    }
    for (unsigned path = 0; path < 4; ++path)
    {
        guard_failure(false, path);
        guard_failure(true, path);
    }
    counter_exhaustion();
#if defined(OK_HOSTED_LOCK_MODEL)
    concurrent_leases();
    std::printf("PASS kernel-entry-stack-pool race checks=%zu scope=hosted-model threads=4 guest=0\n", checks.load());
#else
    std::printf("PASS kernel-entry-stack-pool checks=%zu scope=hosted-model guest=0 smp=0\n", checks.load());
#endif
}
