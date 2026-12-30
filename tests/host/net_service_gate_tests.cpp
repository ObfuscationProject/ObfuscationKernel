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
#include "ok/net/socket_io.hpp"
#include "ok/net/tcp_endpoints.hpp"
#include "ok/net/transmit_backlog.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <atomic>
#include <barrier>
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

// An interrupt on the last retry lets the holder finish the second wait.
void bounded_wait()
{
    const smp::ScopedHostedCpu cpu{0};
    {
        const smp::ScopedHostedCpu holder{1};
        CHECK(net::service_gate.try_enter());
    }
    constexpr auto work = smp::mode_bkl_held | smp::mode_kernel_work;
    smp::set_cpu_mode(0, work);
    const auto spins = smp::cpu_modes[0].spins.load();
    const auto waits = smp::lock_stat_total(smp::LockStat::net_stack, true);
    static usize served{};
    smp::spin_service = []
    {
        CHECK((smp::cpu_mode(0) & smp::mode_spinning) && !smp::productive(0));
        if (++served == 2 * net::ServiceScope::attempts)
        {
            const smp::ScopedHostedCpu holder{1};
            net::service_gate.leave();
        }
    };
    {
        const net::ServiceScope refused{net::ServiceEntry::attempt};
        CHECK(!refused.held() && served == net::ServiceScope::attempts && smp::productive(0));
    }
    {
        const net::ServiceScope acquired{net::ServiceEntry::attempt};
        CHECK(acquired.held() && smp::productive(0));
        const net::ServiceScope borrowed{net::ServiceEntry::attempt};
        CHECK(borrowed.held());
    }
    const net::ServiceScope immediate{net::ServiceEntry::attempt};
    CHECK(immediate.held() && served == 2 * net::ServiceScope::attempts);
    CHECK(smp::cpu_modes[0].spins.load() == spins + 2);
    CHECK(smp::lock_stat_total(smp::LockStat::net_stack, true) == waits + 2);
    smp::spin_service = nullptr;
    smp::clear_cpu_mode(0, work);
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
            // The first pass follows a refusal: the ring filled directly, then
            // the backlog, however the host runs these threads.
            while (!refused.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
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

void datagram_receivers()
{
    static net::NativeUdpService service;
    const net::IpAddress ip{127, 0, 0, 1};
    std::array<u32, 4> source{}, sink{};
    for (usize i = 0; i < 4; ++i)
    {
        source[i] = service.open().value();
        sink[i] = service.open().value();
        CHECK(service.bind(source[i], ip, 7100 + i));
        CHECK(service.bind(sink[i], ip, 7200 + i));
    }
    std::barrier ready{4};
    std::array<std::thread, 4> threads;
    for (usize i = 0; i < 4; ++i)
    {
        threads[i] = std::thread(
            [&, i]
            {
                const smp::ScopedHostedCpu cpu{static_cast<smp::CpuId>(i + 1)};
                const net::SocketAdmission reader(net::service_gate);
                std::array<std::byte, 64> packet{};
                for (usize round = 0; round < 32; ++round)
                {
                    u32 notice{};
                    auto sent = net::SocketIo::send(
                        reader,
                        service,
                        source[i],
                        ip,
                        7200 + i,
                        packet,
                        [&](auto bytes)
                        {
                            ready.arrive_and_wait();
                            bytes[0] = std::byte(i);
                            bytes[63] = std::byte(round);
                            return Status{};
                        },
                        &notice
                    );
                    CHECK(notice == sink[i]);
                    CHECK(sent && sent->value() == 64);
                    auto got = net::SocketIo::receive(
                        reader,
                        service,
                        sink[i],
                        64,
                        [&](auto bytes)
                        {
                            CHECK(bytes[0] == std::byte(i) && bytes[63] == std::byte(round));
                            return round ? Status{} : Status::fault();
                        }
                    );
                    CHECK(got && (round ? got->value() == 64 : !*got));
                }
            }
        );
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    const net::ServiceScope exclusive;
    for (usize i = 0; i < 4; ++i)
    {
        CHECK(!service.peek(sink[i]));
        CHECK(service.close(source[i]) && service.close(sink[i]));
    }
    CHECK(!service.active_sockets());
}

void local_pairs()
{
    constexpr usize count = 8;
    static_assert(smp::max_cpus >= count);
    net::tcp::EndpointTable<> table{net::tcp::TableIdentity{12}};
    std::array<net::tcp::Handle, count> ends{};
    const net::tcp::Endpoint local{{127, 1, 2, 3}, 8000};
    auto iss = [](auto, auto) -> Result<u32> { return 1234; };
    {
        const smp::ScopedHostedCpu cpu{0};
        const net::ServiceScope gate;
        auto listener = table.listen(local, 4);
        CHECK(listener);
        for (usize i = 0; i < count; i += 2)
        {
            auto client = table.connect({{127, 0, 0, 1}, static_cast<u16>(50000 + i)}, local, 100, 0);
            CHECK(client);
            CHECK(table.loopback(0, iss));
            auto child = table.accept(listener.value());
            CHECK(child);
            ends[i] = client.value();
            ends[i + 1] = child.value();
        }
        CHECK(table.release(listener.value(), 0));
    }
    // All four pairs must be in their copy callbacks together. A poller
    // cannot recycle a connection between admission and publication.
    std::barrier copies{count / 2};
    std::array<std::thread, count / 2> senders;
    for (usize i = 0; i < count; i += 2)
    {
        senders[i / 2] = std::thread(
            [&, i]
            {
                const smp::ScopedHostedCpu cpu{static_cast<smp::CpuId>(i)};
                const net::SocketAdmission reader(net::service_gate);
                unsigned edges{};
                const auto sent = net::SocketIo::transfer<true>(
                    reader,
                    table,
                    ends[i],
                    1,
                    [&](auto first, auto)
                    {
                        CHECK(!net::service_gate.owned_by_current_cpu());
                        copies.arrive_and_wait();
                        if (!i)
                        {
                            const smp::ScopedHostedCpu poller{1};
                            CHECK(!net::service_gate.try_enter());
                        }
                        first[0] = std::byte(i);
                        copies.arrive_and_wait();
                        return Status{};
                    },
                    [&](net::tcp::Handle peer, bool)
                    {
                        CHECK(peer == ends[i] || peer == ends[i + 1]);
                        ++edges;
                        return true;
                    }
                );
                CHECK(edges == 2 && sent && sent->value() == 1);
            }
        );
    }
    for (auto& worker : senders)
    {
        worker.join();
    }
    {
        const net::ServiceScope exclusive;
        for (usize i = 1; i < count; i += 2)
        {
            std::array<std::byte, 1> data{};
            CHECK(table.read(ends[i], data).value() == 1 && data[0] == std::byte(i - 1));
        }
    }
    std::barrier rendezvous{count};
    std::array<std::thread, count> workers;
    for (smp::CpuId i = 0; i < count; ++i)
    {
        workers[i] = std::thread(
            [&, i]
            {
                const smp::ScopedHostedCpu cpu{i};
                for (unsigned round = 0; round < 64; ++round)
                {
                    {
                        const net::ServiceScope gate;
                        const std::array payload{std::byte(i), std::byte(round)};
                        CHECK(table.write(ends[i], payload).value() == payload.size());
                        CHECK(table.loopback(0, iss));
                    }
                    rendezvous.arrive_and_wait();
                    {
                        const net::ServiceScope gate;
                        std::array<std::byte, 2> bytes{};
                        CHECK(table.read(ends[i], bytes).value() == bytes.size());
                        CHECK(bytes[0] == std::byte(i ^ 1) && bytes[1] == std::byte(round));
                    }
                    rendezvous.arrive_and_wait();
                }
                const net::ServiceScope gate;
                CHECK(table.release(ends[i], 0));
            }
        );
    }
    for (auto& worker : workers)
    {
        worker.join();
    }
    const smp::ScopedHostedCpu cpu{0};
    const net::ServiceScope gate;
    CHECK(table.loopback(0, iss));
    CHECK(!table.pools().connections);
    for (smp::CpuId i = 0; i < count; ++i)
    {
        CHECK(!smp::lock_violation_count(i));
    }
}
} // namespace

int main()
{
    scope_nesting();
    {
        const smp::ScopedHostedCpu boot{0};
        smp::return_work[0].begin();
        sched::idle_window.begin();
        CHECK(smp::return_work[0].try_idle());
        static unsigned wakes{};
        smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
        {
            CHECK(cpu == 0 && smp::return_work[0].pending());
            ++wakes;
        };
        const smp::ScopedHostedCpu other{1};
        {
            const net::ServiceScope read;
        }
        CHECK(sched::idle_window.valid() && !smp::return_work[0].pending());
        {
            const net::ServiceScope write{net::ServiceScope::Access::update};
        }
        CHECK(!sched::idle_window.valid() && smp::return_work[0].pending());
        {
            const net::ServiceScope again{net::ServiceScope::Access::update};
        }
        CHECK(wakes == 1);
        smp::detail::ipi_sender = nullptr;
        sched::idle_window.end();
    }
    bounded_wait();
    transmit_versus_poller();
    datagram_receivers();
    local_pairs();
    std::printf("OK_NET_SERVICE_GATE scope=model checks=%zu model_cpus=8 guest=0 hardware_smp=0\n", checks.load());
}
