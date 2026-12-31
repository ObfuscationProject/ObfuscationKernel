#pragma once

#include "boot.hpp"
#include "graphics_host.hpp"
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
            wake(Place::network);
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

    [[nodiscard]] bool graphics() const
    {
        return pci() && (manifest[20] & LL_GRAPHICS);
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

// What the kernel knows of the domain in a place.
struct Resident
{
    // The driver that was loaded from a file, if any. Its bytes stay for a restart.
    Package loaded{};
    Progress progress{};
    bool registered{};
};

extern std::array<Resident, places> residents;

inline Resident& resident(Place place)
{
    return residents[static_cast<usize>(place)];
}

// Names the function that a domain gets, and what protects the rest of the machine from it.
void announce(const PciDevice& device);

// Only the fixtures know how to misbehave for the trials.
inline Package select(Place place, u32 scenario)
{
    if (const auto& loaded = resident(place).loaded; !loaded.file.empty())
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

// How a network domain runs: inside the gate of the network services, which use its port.
struct NetworkHost
{
    using Scope = net::ServiceScope;
    static constexpr Place place = Place::network;

    static bool trials()
    {
        return domain::trials;
    }

    // After each entry. False ends the domain.
    template <class Service>
    static bool settle(const Service& service, bool trial)
    {
        auto& progress = resident(place).progress;
        if (!service.link().attached())
        {
            return true;
        }
        if (trial || (!progress.attached && !connect(port)))
        {
            return false;
        }
        if (!progress.attached)
        {
            progress.attached = true;
            log("OK_LIBLINUX net=attached\n");
        }
        progress.irq |= service.interrupts() != 0;
        progress.timer |= service.timers() != 0;
        progress.transmitted |= service.link().transmitted();
        interrupt::post_event(interrupt::EventSource::network);
        return true;
    }
};

// How a graphics domain runs. Its service has a lock of its own.
struct ScreenHost
{
    struct Scope
    {
        Scope()
        {
        }
    };

    static constexpr Place place = Place::graphics;

    static constexpr bool trials()
    {
        return false;
    }

    template <class Service>
    static bool settle(const Service& service, bool)
    {
        auto& progress = resident(place).progress;
        if (service.service().attached() && published != service.generation())
        {
            published = service.generation();
            publish_nodes(service.region(), device);
            log("OK_LIBLINUX graphics=attached\n");
            progress.attached = true;
        }
        return true;
    }

    static inline constinit u64 published{};
    static inline constinit PciDevice device{};
};

// Runs one domain until it ends.
template <class Host, class Service, class Board>
void serve(Service& service, Board& board, bool trial)
{
    while (service.live())
    {
        u64 timeout{};
        bool ran{};
        {
            const typename Host::Scope gate;
#if defined(OK_ENABLE_TEST_POINTS)
            if constexpr (Host::place == Place::graphics)
            {
                // End between slices, after any copy through the shared window has finished.
                if (service.service().fault_requested())
                {
                    log("OK_LIBLINUX graphics=inject-fault\n");
                    service.finish(End::fault);
                    break;
                }
            }
#endif
            const auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                service.finish(End::timeout);
                break;
            }
            service.interrupt(board.take());
            service.resume(now.value(), stopping());
            ran = !service.waiting();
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
            if (!Host::settle(service, trial))
            {
                service.finish(End::protocol);
                break;
            }
            timeout = service.deadline() - now.value();
        }
        // One wake can stand for several events, and each turn delivers one. Sleep only when none was left.
        if (ran)
        {
            continue;
        }
        const auto status = park(Host::place, timeout);
        if (!status && status.code() != StatusCode::would_block && !stopping())
        {
            const typename Host::Scope gate;
            service.finish(End::fault);
        }
    }
}

// Starts a domain again after a failure, as often as its supervisor allows.
// Trials ask the fixture for failures first: 1 loops, 2 leaves its memory and
// 3 ends while a transfer runs. Make(board) gives the service, and the kind names it in reports.
template <class Host, class Backing, class MakeBoard, class Make, class Start>
int supervise(
    Memory<Backing>& memory,
    std::string_view kind,
    u32 failures,
    MakeBoard make_board,
    Make make,
    Start start
)
{
    constexpr std::array<std::string_view, 3> names{"spin", "guard", "dma"};
    auto& progress = resident(Host::place).progress;
    const auto say = [&](std::string_view text)
    {
        log("OK_LIBLINUX ");
        log(kind);
        log(text);
    };
    if (!memory.storage())
    {
        progress.failed = true;
        say("=refused reason=memory\n");
        return -1;
    }
    Supervisor owner{};
    u32 lingering{};
    for (;;)
    {
        auto board = make_board();
        auto service = make(owner, *memory.storage(), board);
        const u32 scenario = owner.generation < failures ? static_cast<u32>(owner.generation) + 1 : 0;
        {
            const typename Host::Scope gate;
            if (!start(service, scenario))
            {
                say("=refused\n");
            }
        }
        serve<Host>(service, board, scenario != 0);
        if constexpr (requires { service.retire(); })
        {
            service.retire();
        }
        const auto end = service.end();
        if (end != End::stopped || Host::trials())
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
            say(Host::trials() ? "=pass charged=0\n" : "=stopped charged=0\n");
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
        if (scenario)
        {
            say("_");
            log(names[scenario - 1]);
            log("=retired\n");
        }
        else
        {
            say("=restart\n");
        }
    }
}

template <NetBoard Board, class Cpu, u32 Target>
int run_place(Place place)
{
    const auto chosen = select(place, 0);
    u32 failures{};
#if defined(OK_ENABLE_TEST_POINTS)
    failures = trials ? 3 : resident(place).loaded.file.empty() && !chosen.pci() ? 2 : 0;
#endif
    if (!chosen.pci())
    {
        Memory<NetStorage> memory(frames(), LL_HEAP_PAGES);
        return supervise<NetworkHost>(
            memory,
            "net",
            failures,
            [] { return Board{Place::network}; },
            [](auto& owner, auto& storage, auto& board) { return Network<Board>(owner, storage, board, port); },
            [](auto& service, u32 scenario)
            {
                const auto part = select(Place::network, scenario);
                return service.start(part.file, part.manifest, part.policy, Target, scenario);
            }
        );
    }
    const auto package = describe_pci(chosen.manifest, chosen.policy, Target);
    const auto device = package ? find_function(chosen.manifest, package.value().matches) : package.status();
    if (!device)
    {
        log("OK_LIBLINUX pci=absent\n");
        resident(place).progress.failed = true;
        return 0;
    }
    announce(device.value());
    if (place == Place::graphics)
    {
        auto* const service = graphics_service();
        using Card = FunctionBoard<Cpu, GraphicsStorage>;
        Memory<GraphicsStorage> memory(frames(), service ? package.value().heap_pages : ~usize{0});
        ScreenHost::device = device.value();
        ScreenHost::published = 0;
        return supervise<ScreenHost>(
            memory,
            "graphics",
            0,
            [&] { return Card(place, memory, device.value().address); },
            [&](auto& owner, auto& storage, auto& board)
            { return GraphicsFunction<Card, GraphicsService>(owner, storage, board, *service); },
            [&](auto& service, u32) { return service.start(chosen.file, chosen.policy, package.value(), Target); }
        );
    }
    const auto start = [&](auto& service, u32 scenario)
    { return service.start(chosen.file, chosen.policy, package.value(), Target, scenario); };
    using Function = FunctionBoard<Cpu, PciStorage>;
    Memory<PciStorage> memory(frames(), package.value().heap_pages);
    return supervise<NetworkHost>(
        memory,
        trials ? "pci" : "net",
        failures,
        [&] { return Function(place, memory, device.value().address); },
        [](auto& owner, auto& storage, auto& board) { return PciFunction<Function>(owner, storage, board, port); },
        start
    );
}

template <NetBoard Board, class Cpu, u32 Target>
int run_domain(Place place)
{
    const int code = run_place<Board, Cpu, Target>(place);
    resident(place).progress.ended = true;
    return code;
}
} // namespace ok::domain
