// The network service gate (smp-scaling WP7a, net/service_gate.hpp) and the
// datagram transmit backlog against the link poller, on host threads with the
// real locks (OK_HOSTED_LOCK_MODEL) and the lock-order checks (OK_LOCK_DEBUG).
// Two CPUs send datagrams as Kernel::transmit_datagram does (the gate, then
// net_stack, then the backlog's offer to a NIC ring that fills up); a third
// polls as Kernel::poll_network does (the gate, the ring reaped, then
// net_stack and the backlog flushed). Every frame reaches the NIC once or is
// refused (ENOBUFS), each sender's frames arrive in order, the counters add
// up, and no two CPUs are ever inside the gate at once. Host threads stand in
// for CPUs; no NIC, AP, IPI or guest executes (scope=model).
#include "ok/net/service_gate.hpp"
#include "ok/net/transmit_backlog.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#if !defined(OK_HOSTED_LOCK_MODEL) || !defined(OK_LOCK_DEBUG)
#error "the network service gate model needs the real locks and their checks"
#endif

using namespace ok;

namespace
{
std::atomic<usize> checks{};
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        checks.fetch_add(1, std::memory_order_relaxed);                                                                \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

// Nested scopes on the holding CPU take nothing; the gate is a class B rank
// below every other gate, so a spin lock may be taken inside it.
void scope_nesting()
{
    const smp::ScopedHostedCpu cpu{0};
    CHECK(!net::service_gate.held());
    {
        const net::ServiceScope outer;
        CHECK(net::service_gate.owned_by_current_cpu());
        {
            const net::ServiceScope inner;
            CHECK(net::service_gate.owned_by_current_cpu());
            smp::RankedSpinLock<smp::LockRank::net_stack> stack;
            const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard guard(stack);
            net::check_service_gate("scope_nesting");
        }
        CHECK(net::service_gate.owned_by_current_cpu());
    }
    CHECK(!net::service_gate.held());
    static_assert(smp::lock_class(smp::LockRank::net_service) == smp::LockClass::serving);
    static_assert(
        smp::LockRank::big_kernel < smp::LockRank::net_service
        && smp::LockRank::net_service < smp::LockRank::vfs_namespace && smp::LockRank::net_service < smp::LockRank::mm
    );
}

// One frame: its sender (1 or 2) and its number, in its first bytes.
struct Delivered
{
    u8 sender{};
    u32 sequence{};
};

void transmit_versus_poller()
{
    constexpr usize per_sender = 20000;
    constexpr usize ring_capacity = 2;
    net::TransmitBacklog<4, 64> backlog;
    smp::RankedSpinLock<smp::LockRank::net_stack> net_stack;
    smp::RankedSpinLock<smp::LockRank::device> device;
    usize in_ring = 0;                // Under device.
    std::vector<Delivered> delivered; // Under device.
    delivered.reserve(2 * per_sender);
    std::atomic<usize> inside{0}, overlaps{0}, refused{0}, direct_or_queued{0};
    std::atomic<bool> senders_done{false};
    std::atomic<usize> passes{0};
    // The NIC's try-transmit: its ring takes a frame or would block.
    const auto nic = [&](std::span<const std::byte> frame) -> Status
    {
        const smp::RankedSpinLock<smp::LockRank::device>::Guard ring(device);
        if (in_ring == ring_capacity)
        {
            return Status::would_block("ring full");
        }
        ++in_ring;
        Delivered record{std::to_integer<u8>(frame[0]), 0};
        for (usize byte = 0; byte < 4; ++byte)
        {
            record.sequence |= std::to_integer<u32>(frame[1 + byte]) << (8 * byte);
        }
        delivered.push_back(record);
        return {};
    };
    const auto enter = [&]
    {
        if (inside.fetch_add(1, std::memory_order_acq_rel) != 0)
        {
            overlaps.fetch_add(1);
        }
    };
    const auto leave = [&] { inside.fetch_sub(1, std::memory_order_acq_rel); };
    std::vector<std::thread> senders;
    for (u8 sender = 1; sender <= 2; ++sender)
    {
        senders.emplace_back(
            [&, sender]
            {
                const smp::ScopedHostedCpu cpu{sender};
                for (u32 sequence = 0; sequence < per_sender; ++sequence)
                {
                    std::array<std::byte, 16> frame{};
                    frame[0] = std::byte{sender};
                    for (usize byte = 0; byte < 4; ++byte)
                    {
                        frame[1 + byte] = static_cast<std::byte>(sequence >> (8 * byte));
                    }
                    Status offered;
                    {
                        const net::ServiceScope service;
                        enter();
                        {
                            const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack);
                            offered = backlog.offer(frame, nic);
                        }
                        leave();
                    }
                    if (!offered)
                    {
                        CHECK(offered.code() == StatusCode::no_space);
                        refused.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        direct_or_queued.fetch_add(1, std::memory_order_relaxed);
                    }
                    // A sender that met a full backlog waits for a poller pass
                    // (a real one returns ENOBUFS to its caller and retries).
                    if (!offered)
                    {
                        for (const auto seen = passes.load(std::memory_order_acquire);
                             passes.load(std::memory_order_acquire) == seen;)
                        {
                            std::this_thread::yield();
                        }
                    }
                }
            }
        );
    }
    std::thread poller(
        [&]
        {
            const smp::ScopedHostedCpu cpu{3};
            for (bool last = false;;)
            {
                const bool finishing = senders_done.load(std::memory_order_acquire);
                const net::ServiceScope service;
                enter();
                {
                    // The pass reaps finished transmits, then offers the backlog.
                    const smp::RankedSpinLock<smp::LockRank::device>::Guard ring(device);
                    in_ring = 0;
                }
                bool empty = false;
                {
                    const smp::RankedSpinLock<smp::LockRank::net_stack>::Guard stack(net_stack);
                    empty = backlog.flush(nic);
                }
                leave();
                passes.fetch_add(1, std::memory_order_release);
                if (last && empty)
                {
                    break;
                }
                last = finishing;
                std::this_thread::yield();
            }
        }
    );
    for (auto& thread : senders)
    {
        thread.join();
    }
    senders_done.store(true, std::memory_order_release);
    poller.join();
    CHECK(overlaps.load() == 0);
    CHECK(backlog.empty());
    // Every accepted frame reached the NIC exactly once; refusals were ENOBUFS.
    CHECK(delivered.size() == direct_or_queued.load());
    CHECK(delivered.size() + refused.load() == 2 * per_sender);
    CHECK(backlog.refused() == refused.load());
    CHECK(backlog.direct() + backlog.flushed() == delivered.size());
    CHECK(backlog.queued() == backlog.flushed() + backlog.dropped() && backlog.dropped() == 0);
    std::array<i64, 3> last{-1, -1, -1};
    for (const auto& record : delivered)
    {
        CHECK(record.sender == 1 || record.sender == 2);
        CHECK(static_cast<i64>(record.sequence) > last[record.sender]);
        last[record.sender] = record.sequence;
    }
    CHECK(refused.load() > 0 && backlog.flushed() > 0 && backlog.direct() > 0);
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        CHECK(smp::lock_violation_count(cpu) == 0);
    }
    CHECK(smp::check_total(smp::KernelCheck::held) == 0 && smp::check_total(smp::KernelCheck::class_rule) == 0);
    std::printf(
        "transmit_vs_poller offered=%zu direct=%llu flushed=%llu refused=%zu\n",
        2 * per_sender,
        static_cast<unsigned long long>(backlog.direct()),
        static_cast<unsigned long long>(backlog.flushed()),
        refused.load()
    );
}
} // namespace

int main()
{
    scope_nesting();
    transmit_versus_poller();
    std::printf("OK_NET_SERVICE_GATE scope=model checks=%zu model_cpus=4 guest=0 hardware_smp=0\n", checks.load());
}
