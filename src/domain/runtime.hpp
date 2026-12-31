#pragma once

#include "boot.hpp"
#include "memory.hpp"
#include "network.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/smp/rcu_state.hpp"
#include "pci_board.hpp"

namespace ok::domain
{
void log(std::string_view text);
memory::FrameAllocator& frames();
bool connect(Port& port);
extern Port port;

struct Progress
{
    bool attached{}, timer{}, irq{}, transmitted{}, failed{}, ended{};
};

extern Progress progress;

template <class Device>
class Route final
{
public:
    explicit Route(Device& device)
        : device_(device)
        , binding_(*this, handle)
    {
    }

    bool bind(interrupt::PlatformLine line, u64 generation)
    {
        generation_ = generation;
        // Others may use the line too. Every handler asks its own device first.
        return interrupt::bind_device_irq(binding_, line.line, line.trigger).ok();
    }

    bool close()
    {
        return !binding_.bound() || interrupt::unbind_device_irq(binding_).ok();
    }

    u64 take()
    {
        return pending_.exchange(0, std::memory_order_acquire);
    }

private:
    static void handle(void* opaque, interrupt::IrqLine)
    {
        auto& route = *static_cast<Route*>(opaque);
        if (route.device_.acknowledge())
        {
            route.pending_.store(route.generation_, std::memory_order_release);
            wake();
        }
    }

    Device& device_;
    interrupt::DeviceIrq<interrupt::DeviceWait::transmit> binding_;
    std::atomic<u64> pending_{};
    u64 generation_{};
};

namespace package
{
#include "net.inc"
} // namespace package

namespace function
{
#include "pci.inc"
} // namespace function

#if defined(OK_LIBLINUX_DRIVER)
namespace driver
{
#include "driver.inc"
} // namespace driver
#endif

struct Package
{
    Bytes file;
    Bytes manifest;
    Policy policy;

    // The device profile in the sixth word of the manifest.
    [[nodiscard]] bool pci() const
    {
        return manifest.size() > 64 && (manifest[20] & LL_PCI);
    }
};

template <usize ImageSize, usize ManifestSize>
constexpr Package approve(
    const u8 (&file)[ImageSize],
    const u8 (&manifest)[ManifestSize],
    const u8 (&image_digest)[32],
    const u8 (&manifest_digest)[32]
)
{
    Package result{file, manifest, {.authority = Authority::exact}};
    __builtin_memcpy(result.policy.image.data(), image_digest, 32);
    __builtin_memcpy(result.policy.manifest.data(), manifest_digest, 32);
    return result;
}

// Why a domain ended and the last thing its driver said.
void report(std::string_view kind, End end, u64 calls, std::string_view text);

// The next worker runs the PCI fixture instead of a network driver.
extern bool trials;

// The driver that was loaded from a file, if any. Its bytes stay for a restart.
extern Package loaded;

// Names the function that a domain gets, and what protects the rest of the machine from it.
void announce(const PciDevice& device);

// Only the fixtures know how to misbehave for the trials.
inline Package select(u32 scenario)
{
    if (!loaded.file.empty())
    {
        return loaded;
    }
    if (trials)
    {
        return approve(function::fixture, function::manifest, function::approved_image, function::approved_manifest);
    }
#if defined(OK_LIBLINUX_DRIVER)
    if (!scenario)
    {
        return approve(driver::fixture, driver::manifest, driver::approved_image, driver::approved_manifest);
    }
#endif
    static_cast<void>(scenario);
    return approve(package::fixture, package::manifest, package::approved_image, package::approved_manifest);
}

// Runs one domain until it ends.
template <class Service, class Board>
void serve(Service& service, Board& board, bool trial)
{
    while (service.live())
    {
        u64 timeout{};
        {
            const net::ServiceScope gate;
            const auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                service.finish(End::timeout);
                break;
            }
            service.interrupt(board.take());
            service.resume(now.value(), stopping());
            while (service.live() && !service.waiting())
            {
                if (!smp::rcu_enter(smp::RcuMode::idle))
                {
                    service.finish(End::fault);
                    break;
                }
                const auto reason = board.enter();
                smp::rcu_resume();
                service.trap(reason);
            }
            if (!service.live())
            {
                break;
            }
            if (service.attached())
            {
                if (trial || (!progress.attached && !connect(port)))
                {
                    service.finish(End::protocol);
                    break;
                }
                if (!progress.attached)
                {
                    progress.attached = true;
                    log("OK_LIBLINUX net=attached\n");
                }
                progress.irq |= service.interrupts() != 0;
                progress.timer |= service.timers() != 0;
                progress.transmitted |= service.transmitted();
                interrupt::post_event(interrupt::EventSource::network);
            }
            timeout = service.deadline() - now.value();
        }
        const auto status = park(timeout);
        if (!status && status.code() != StatusCode::would_block && !stopping())
        {
            const net::ServiceScope gate;
            service.finish(End::fault);
        }
    }
}

// Starts a domain again after a failure, as often as its supervisor allows.
// Trials ask the fixture for failures first: 1 loops, 2 leaves its memory and
// 3 ends while a transfer runs.
template <class Service, class Backing, class Make, class Start>
int supervise(Memory<Backing>& memory, std::string_view kind, u32 failures, Make make, Start start)
{
    constexpr std::array<std::string_view, 3> names{"spin", "guard", "dma"};
    if (!memory.storage())
    {
        progress.failed = true;
        log("OK_LIBLINUX net=refused reason=memory\n");
        return -1;
    }
    Supervisor owner{};
    u32 lingering{};
    for (;;)
    {
        auto board = make();
        Service service(owner, *memory.storage(), board, port);
        const u32 scenario = owner.generation < failures ? static_cast<u32>(owner.generation) + 1 : 0;
        {
            const net::ServiceScope gate;
            if (!start(service, scenario))
            {
                log("OK_LIBLINUX net=refused\n");
            }
        }
        serve(service, board, scenario != 0);
        const auto end = service.end();
        if (end != End::stopped || trials)
        {
            report(kind, end, service.calls(), service.text());
        }
        if (end == End::unsafe)
        {
            board.fail_stop();
        }
        if (end == End::quarantined)
        {
            memory.abandon();
        }
        memory.trim();
        // The next driver enables bus mastering before it resets its card. Until then the
        // card may write to the old buffers, so they are lost. That happens only a few times.
        const bool renewed = !service.lingering() || (++lingering < 4 && memory.renew());
        if (end == End::stopped)
        {
            log(trials ? "OK_LIBLINUX pci=pass charged=0\n" : "OK_LIBLINUX net=stopped charged=0\n");
            return 0;
        }
        const bool as_asked = scenario == 1   ? service.watchdog_fired()
                              : scenario == 2 ? service.guard_fault()
                              : scenario == 3 ? end == End::fault
                                              : true;
        if (owner.blocked || !renewed || stopping() || end == End::refused || owner.attempts >= 4 || !as_asked)
        {
            progress.failed = true;
            return !progress.attached && end == End::refused ? 0 : -1;
        }
        log("OK_LIBLINUX ");
        log(kind);
        if (scenario)
        {
            log("_");
            log(names[scenario - 1]);
            log("=retired\n");
        }
        else
        {
            log("=restart\n");
        }
    }
}

template <NetBoard Board, class Cpu, u32 Target>
int run_domain()
{
    const auto chosen = select(0);
    u32 failures{};
#if defined(OK_ENABLE_TEST_POINTS)
    failures = trials ? 3 : loaded.file.empty() && !chosen.pci() ? 2 : 0;
#endif
    if (!chosen.pci())
    {
        Memory<NetStorage> memory(frames(), LL_HEAP_PAGES);
        return supervise<Network<Board>>(
            memory,
            "net",
            failures,
            [] { return Board{}; },
            [](auto& service, u32 scenario)
            {
                const auto part = select(scenario);
                return service.start(part.file, part.manifest, part.policy, Target, scenario);
            }
        );
    }
    const auto package = describe_pci(chosen.manifest, chosen.policy, Target);
    const auto device = package ? find_function(chosen.manifest, package.value().matches) : package.status();
    if (!device)
    {
        log("OK_LIBLINUX pci=absent\n");
        progress.failed = true;
        return 0;
    }
    announce(device.value());
    Memory<PciStorage> memory(frames(), package.value().heap_pages);
    return supervise<PciFunction<FunctionBoard<Cpu>>>(
        memory,
        trials ? "pci" : "net",
        failures,
        [&] { return FunctionBoard<Cpu>(memory, device.value().address); },
        [&](auto& service, u32 scenario)
        { return service.start(chosen.file, chosen.policy, package.value(), Target, scenario); }
    );
}
} // namespace ok::domain
