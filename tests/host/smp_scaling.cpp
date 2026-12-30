// Real locks and subsystem operations. No user entry, hardware traps or I/O.
#include "hosted_race.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/net/socket_io.hpp"
#include "ok/net/tcp_endpoints.hpp"
#include "ok/posix/posix.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/time/interval_timer.hpp"
#include "ok/user/native_page_pool.hpp"
#include "user/runtime/futex_buckets.hpp"
#include "user/runtime/image_cache.hpp"
#include "user/runtime/timer_owner.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <source_location>

#include <sched.h>

using namespace ok;
using namespace ok::sched;
using namespace ok::user::native;

namespace
{
using Rank = smp::LockRank;
using Clock = std::chrono::steady_clock;
constexpr usize workers = 8;
using Times = std::array<u64, 100>;
thread_local Times waits;
using Tracker = smp::HostedLockWait;
std::array<int, workers> cores;

u64 now()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

void check(bool pass, std::source_location site = std::source_location::current())
{
    if (!pass)
    {
        std::fprintf(stderr, "scaling model failed at %u on CPU %u\n", site.line(), unsigned(smp::current_cpu()));
        std::abort();
    }
}

template <typename T>
T take(Result<T> result, std::source_location site = std::source_location::current())
{
    check(result.ok(), site);
    return result.value();
}

struct alignas(64) Sample
{
    Times times{}, acquisitions{}, contentions{};
    usize writes{};
    u64 end{}, completed{};
};

template <typename Body>
void measure(const char* name, usize iterations, Body body)
{
    for (usize n : {1, 2, 4, 8})
    {
        std::array<Sample, workers> samples{};
        u64 start{};
        std::atomic<usize> ready{0};
        std::atomic<bool> go{};
        std::vector<std::thread> threads;
        for (usize cpu = 0; cpu < n; ++cpu)
        {
            threads.emplace_back(
                [&, cpu]
                {
                    smp::ScopedHostedCpu on(cpu);
                    cpu_set_t set;
                    CPU_ZERO(&set);
                    CPU_SET(cores[cpu], &set);
                    check(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_getcpu() == cores[cpu]);
                    auto& sample = samples[cpu];
                    Tracker::acquisitions.fill(0);
                    Tracker::contentions.fill(0);
                    Tracker::writes = 0;
                    waits.fill(0);
                    if (ready.fetch_add(1) + 1 == n)
                    {
                        start = now();
                        go.store(true, std::memory_order_release);
                    }
                    while (!go.load(std::memory_order_acquire))
                    {
                        arch::ArchOperations::spin_pause();
                    }
                    for (usize i = 0; i < iterations; ++i)
                    {
                        body(cpu, i);
                        ++sample.completed;
                    }
                    sample.end = now();
                    sample.times = waits;
                    sample.acquisitions = Tracker::acquisitions;
                    sample.contentions = Tracker::contentions;
                    sample.writes = Tracker::writes;
                    check(!smp::lock_debug_depth(cpu));
                }
            );
        }
        for (auto& thread : threads)
        {
            thread.join();
        }
        Times total{}, acquisitions{}, contentions{};
        usize writes{};
        u64 end{}, done{};
        for (const auto& sample : samples)
        {
            done += sample.completed;
            writes += sample.writes;
            end = std::max(end, sample.end);
            for (usize k = 0; k < total.size(); ++k)
            {
                total[k] += sample.times[k];
                acquisitions[k] += sample.acquisitions[k];
                contentions[k] += sample.contentions[k];
            }
        }
        check(done == n * iterations && !test::lock_violations() && !test::lock_checks());
        const auto holds = [&](Rank rank) { return acquisitions[static_cast<usize>(rank)]; };
        const std::string_view path{name};
        if (path == "timer")
        {
            check(!holds(Rank::big_kernel) && !holds(Rank::deadline) && holds(Rank::timer_queue) == 2 * done);
        }
        if (path == "udp" || path == "tcp")
        {
            check(holds(Rank::socket) == 2 * done && holds(Rank::net_service) == done);
        }
        if (path == "mmap+munmap")
        {
            check(holds(Rank::page_pool) <= 2 * n && holds(Rank::frame) <= 2 * n);
        }
        std::printf("%s %zu %zu %.0f %zu", name, n, usize(done), done * 1e9 / (end - start), writes);
        for (usize k = 0; k < total.size(); ++k)
        {
            if (acquisitions[k] || contentions[k])
            {
                std::printf(" %zu=%zu/%zu/%zu", k, usize(acquisitions[k]), usize(contentions[k]), usize(total[k]));
            }
        }
        std::puts("");
        std::fflush(stdout);
    }
}

Scheduler scheduler;
driver::ConsoleDriver console;
fs::VirtualFileSystem vfs;
posix::PosixService service;
std::array<ProcessId, workers> parents;
std::array<ProcessResources*, workers> resources;

void processes()
{
    auto context = arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000);
    check(scheduler.configure_cpus(workers).ok());
    check(scheduler.set_online_cpus((1u << workers) - 1).ok());
    check(service.initialize(vfs, console, scheduler).ok());
    for (usize cpu = 0; cpu < workers; ++cpu)
    {
        smp::ScopedHostedCpu on(cpu);
        parents[cpu] = take(scheduler.create_user_process("owner", context));
        check(scheduler.activate(parents[cpu], cpu).ok());
        resources[cpu] = &scheduler.find(parents[cpu])->resources();
    }
    measure(
        "fork+exec",
        64,
        [&](usize cpu, usize)
        {
            ReapBatch reaps;
            const smp::BklGuard bkl;
            check(smp::signal_gate.enter().ok());
            auto child = take(scheduler.fork_process(parents[cpu]));
            check(scheduler.replace_image(child, context, {}).ok());
            check(scheduler.exit_process(child, 0).ok());
            check(scheduler.reap_process(child).ok());
            smp::signal_gate.leave();
        }
    );
}

void memory_paths()
{
    constexpr usize pages = 256;
    static memory::FrameMetadataStorage<pages> storage;
    alignas(4096) static std::array<std::byte, pages * 4096> backing;
    const memory::MemoryRegion region{
        reinterpret_cast<uptr>(backing.data()),
        backing.size(),
        memory::RegionType::usable
    };
    memory::FrameAllocator frames;
    NativePagePool pool;
    check(frames.initialize({&region, 1}, 4096, storage.bytes).ok());
    check(pool.activate(frames, NativePagePool::Source::linker_reserved).ok());
    measure(
        "mmap+munmap",
        1024,
        [&](usize cpu, usize)
        {
            const AddressSpaceGate::Hold hold(resources[cpu]->mm);
            check(pool.reserve_user(8).ok());
            auto& map = resources[cpu]->memory;
            check(map.add_area({0x100000, 8 * 4096, 3}).ok());
            check(map.contains(0x100000, 8 * 4096));
            map = {};
            check(pool.cancel_user(8).ok());
        }
    );
    for (bool shared : {false, true})
    {
        measure(
            shared ? "fault-one-mm" : "fault-many-mm",
            256,
            [&](usize cpu, usize)
            {
                const AddressSpaceGate::Hold hold(resources[shared ? 0 : cpu]->mm);
                std::array<memory::PhysicalFrame, 8> batch;
                check(pool.reserve_user(batch.size()).ok());
                check(take(pool.commit_user(batch)) == batch.size());
                for (auto& frame : batch)
                {
                    NativePagePool::clear_pages(frame.address, 1);
                }
                check(pool.check_user_frames(batch).ok());
                usize consumed = 0;
                check(pool.release_unmapped(batch, consumed).ok() && consumed == batch.size());
            }
        );
        check(!pool.charged() && !frames.used_frames() && pool.allocations() == pool.releases());
    }
}

void image_reuse()
{
    static ImageCache cache;
    static memory::FrameMetadataStorage<128> metadata;
    memory::FrameAllocator frames;
    NativePagePool pool;
    const memory::MemoryRegion region{0x100000, 128 * 4096, memory::RegionType::usable};
    check(frames.initialize({&region, 1}, 4096, metadata.bytes).ok());
    check(pool.activate(frames, NativePagePool::Source::qualified_firmware).ok());
    alignas(4096) static std::array<std::byte, 9 * 4096> archive{};
    arch::execution::PageMapping page{};
    page.image = archive.data();
    page.image_size = 4096;
    auto a = take(pool.allocate_frame());
    auto b = take(pool.allocate_frame());
    cache.remember(page, a);
    {
        smp::ScopedHostedCpu on(1);
        check(smp::rcu_join());
        auto hit = cache.retain(page, pool);
        check(hit && hit->index == a.index && pool.release_reference(*hit));
        {
            smp::ScopedHostedCpu writer(0);
            cache.remember(page, b);
        }
        // Still-live immutable bytes can be reused from the local slot.
        hit = cache.retain(page, pool);
        check(hit && hit->index == a.index && pool.release_reference(*hit));
        check(smp::rcu_depart());
    }
    auto conflict = page;
    conflict.image += 8 * 4096;
    cache.remember(conflict, a);
    test::race(
        8,
        [&](unsigned cpu)
        {
            check(smp::rcu_join());
            for (usize i = 0; i < 64; ++i)
            {
                if (cpu == 1)
                {
                    cache.remember(page, i % 2 ? a : b);
                }
                else
                {
                    if (auto hit = cache.retain(page, pool))
                    {
                        check((hit->index == a.index || hit->index == b.index) && pool.release_reference(*hit));
                    }
                    auto hit = cache.retain(conflict, pool);
                    check(hit && hit->index == a.index && pool.release_reference(*hit));
                }
                smp::rcu_report();
            }
            check(smp::rcu_depart());
        }
    );
    check(smp::rcu_barrier().ok());
    check(pool.release_reference(a).ok() && pool.release_reference(b).ok());
    const auto reused = take(pool.allocate_frame());
    check(!cache.retain(page, pool) && !cache.retain(conflict, pool));
    check(pool.release_reference(reused).ok() && !pool.charged());
    for (smp::CpuId cpu = 0; cpu <= workers; ++cpu)
    {
        check(!smp::rcu_diagnostics(cpu).first_site);
    }
}

using Payload = std::array<std::byte, 64>;

void files()
{
    constexpr std::array names{"/tmp/a", "/tmp/b", "/tmp/c", "/tmp/d", "/tmp/e", "/tmp/f", "/tmp/g", "/tmp/h"};
    const Payload input{};
    for (auto path : names)
    {
        check(vfs.create(path, fs::NodeType::regular).ok() && vfs.write_file(path, input).ok());
    }
    for (bool same : {false, true})
    {
        const auto path = [&](usize cpu) { return names[same ? 0 : cpu]; };
        measure(
            same ? "open-one" : "open-many",
            256,
            [&](usize cpu, usize)
            {
                const auto fd = take(service.open(path(cpu), posix::o_RDWR));
                check(service.close(fd).ok());
            }
        );
        measure(same ? "stat-one" : "stat-many", 1024, [&](usize cpu, usize) { check(vfs.stat(path(cpu)).ok()); });
        std::array<posix::Fd, workers> fds;
        for (usize cpu = 0; cpu < workers; ++cpu)
        {
            smp::ScopedHostedCpu on(cpu);
            fds[cpu] = take(service.open(path(cpu), posix::o_RDWR));
        }
        measure(
            same ? "read-one" : "read-many",
            1024,
            [&](usize cpu, usize)
            {
                Payload out;
                check(take(service.pread(fds[cpu], out, 0)) == input.size() && input == out);
            }
        );
        measure(
            same ? "write-one" : "write-many",
            1024,
            [&](usize cpu, usize) { check(take(service.pwrite(fds[cpu], input, 0)) == input.size()); }
        );
        for (usize cpu = 0; cpu < workers; ++cpu)
        {
            smp::ScopedHostedCpu on(cpu);
            check(service.close(fds[cpu]).ok());
        }
    }
}

void streams()
{
    for (bool local : {false, true})
    {
        std::array<std::array<i32, 2>, workers> fds;
        for (usize i = 0; i < workers; ++i)
        {
            fds[i] =
                take(local ? scheduler.create_unix_socketpair(*resources[i]) : scheduler.create_pipe(*resources[i]));
        }
        measure(
            local ? "unix" : "pipe",
            1024,
            [&](usize cpu, usize i)
            {
                auto writer = scheduler.pin_descriptor(*resources[cpu], fds[cpu][1], false);
                auto reader = scheduler.pin_descriptor(*resources[cpu], fds[cpu][0], false);
                auto pipe = reader.get()->pipe;
                check(pipe == (local ? writer.get()->unix_write_pipe : writer.get()->pipe));
                Payload in{std::byte(cpu), std::byte(i)}, out;
                check(take(scheduler.write_pipe(pipe, in, true)) == in.size());
                check(take(scheduler.read_pipe(pipe, out, true)) == in.size() && in == out);
            }
        );
        for (usize i = 0; i < workers; ++i)
        {
            for (auto fd : fds[i])
            {
                check(scheduler.close_descriptor(*resources[i], fd).ok());
            }
        }
    }
}

void loopback()
{
    constexpr net::IpAddress ip{127, 0, 0, 1};
    static net::NativeUdpService udp;
    std::array<u32, workers> sender, receiver;
    static net::tcp::EndpointTable<16, 8, 2, 512, 512, 128> tcp{{1}};
    std::array<net::tcp::Handle, workers> client, peer;
    auto iss = [](net::tcp::Endpoint, net::tcp::Endpoint) -> Result<u32> { return 400u; };
    for (usize i = 0; i < workers; ++i)
    {
        sender[i] = take(udp.open());
        receiver[i] = take(udp.open());
        check(udp.bind(receiver[i], ip, 8000 + i).ok());
        check(udp.bind(sender[i], ip, 9000 + i).ok());
        const net::tcp::Endpoint server{ip, static_cast<u16>(8000 + i)};
        auto listener = take(tcp.listen(server, 1));
        client[i] = take(tcp.connect({ip, static_cast<u16>(9000 + i)}, server, 200, 1));
        check(tcp.loopback(1, iss).ok());
        peer[i] = take(tcp.accept(listener));
    }
    measure(
        "udp",
        1024,
        [&](usize cpu, usize i)
        {
            Payload in{std::byte(cpu), std::byte(i)};
            const net::SocketAdmission admission(net::service_gate);
            auto sent =
                net::SocketIo::send(admission, udp, sender[cpu], ip, 8000 + cpu, in, [](auto) { return Status{}; });
            auto got = net::SocketIo::receive(
                admission,
                udp,
                receiver[cpu],
                in.size(),
                [&](auto bytes)
                {
                    check(std::ranges::equal(in, bytes));
                    return Status{};
                }
            );
            check(sent && got && take(*sent) == in.size() && take(*got) == in.size());
        }
    );
    measure(
        "tcp",
        512,
        [&](usize cpu, usize i)
        {
            Payload in{std::byte(cpu), std::byte(i)}, out;
            const net::SocketAdmission admission(net::service_gate);
            auto sent = net::SocketIo::transfer<true>(
                admission,
                tcp,
                client[cpu],
                in.size(),
                [&](auto first, auto tail)
                {
                    std::copy_n(in.begin(), first.size(), first.begin());
                    std::copy_n(in.begin() + first.size(), tail.size(), tail.begin());
                    return Status{};
                }
            );
            auto got = net::SocketIo::transfer<false>(
                admission,
                tcp,
                peer[cpu],
                out.size(),
                [&](auto first, auto tail)
                {
                    std::copy(first.begin(), first.end(), out.begin());
                    std::copy(tail.begin(), tail.end(), out.begin() + first.size());
                    return Status{};
                }
            );
            check(sent && got && take(*sent) == in.size() && take(*got) == out.size() && in == out);
        }
    );
}

struct Wait
{
    Wait *bucket_prev{}, *bucket_next{};
    u32 bucket{futex_no_bucket};
    u64 queue_sequence{};
};

void waits_and_timers()
{
    FutexBuckets<Wait, smp::FineLock<Rank::futex_bucket>> buckets;
    static_assert(alignof(decltype(buckets)::Bucket) >= 64);
    static_assert(alignof(smp::PerCpuSequence) >= 64);
    measure(
        "futex",
        1024,
        [&](usize cpu, usize)
        {
            const auto deadlines = Tracker::acquisitions[static_cast<usize>(Rank::deadline)];
            Wait wait;
            WaitTicket ticket;
            {
                const decltype(buckets)::Guard guard(buckets, cpu);
                ticket = take(scheduler.register_current_wait(ThreadWaitReason::futex, cpu));
                buckets.link_tail(cpu, wait);
            }
            u32 kicks = 0;
            {
                const decltype(buckets)::Guard guard(buckets, cpu);
                check(buckets[cpu].head == &wait);
                buckets.unlink(cpu, wait);
                check(scheduler.complete_wait(ticket, WaitCompletion::ready, WakeSource::thread, kicks));
            }
            scheduler.notify_cpus(kicks);
            check(scheduler.resume_current(cpu));
            check(Tracker::acquisitions[static_cast<usize>(Rank::deadline)] == deadlines);
        }
    );
    measure(
        "timed-wait",
        1024,
        [&](usize cpu, usize i)
        {
            const auto deadlines = Tracker::acquisitions[static_cast<usize>(Rank::deadline)];
            auto ticket = take(scheduler.register_current_wait(ThreadWaitReason::futex, cpu));
            check(scheduler.arm_wait_deadline(ticket, 100 + i));
            check(scheduler.complete_wait(ticket, WaitCompletion::ready));
            check(scheduler.resume_current(cpu));
            check(Tracker::acquisitions[static_cast<usize>(Rank::deadline)] == deadlines + 2);
        }
    );
    measure(
        "timer",
        1024,
        [&](usize cpu, usize i)
        {
            const TimerOwner owner(cpu);
            check(!smp::kernel_lock.owned_by_current_cpu() && !smp::signal_gate.owned_by_current_cpu());
            time::IntervalTimer timer;
            timer.set(i, {100, 0}, false);
            scheduler.set_process_deadline(cpu, i + 100);
            check(timer.expire(i + 100));
            scheduler.set_process_deadline(cpu, ~u64{});
        }
    );
}
} // namespace

namespace ok::smp
{
HostedLockWait::HostedLockWait(LockRank rank) noexcept
    : rank(rank)
    , start(now())
{
}

HostedLockWait::~HostedLockWait()
{
    waits[static_cast<usize>(rank)] += now() - start;
    ++contentions[static_cast<usize>(rank)];
}
} // namespace ok::smp

int main()
{
    cpu_set_t allowed;
    check(sched_getaffinity(0, sizeof(allowed), &allowed) == 0);
    usize assigned = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE && assigned < workers; ++cpu)
    {
        if (CPU_ISSET(cpu, &allowed))
        {
            cores[assigned++] = cpu;
        }
    }
    check(assigned != 0);
    // Fewer CPUs than workers share them: the checks hold, the rates mean little.
    for (usize worker = assigned; worker < workers; ++worker)
    {
        cores[worker] = cores[worker % assigned];
    }
    image_reuse();
    processes();
    memory_paths();
    files();
    streams();
    loopback();
    waits_and_timers();
    for (usize cpu = 0; cpu < workers; ++cpu)
    {
        scheduler.put_prev(cpu);
    }
    for (auto parent : parents)
    {
        check(scheduler.exit_process(parent, 0).ok());
        check(scheduler.reap_process(parent).ok());
    }
    check(!test::lock_violations() && !test::lock_checks());
}
