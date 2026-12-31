#pragma once

#include "boot.hpp"
#include "memory.hpp"
#include "network.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/smp/rcu_state.hpp"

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
        return !interrupt::platform_irq_bound(line.line)
               && interrupt::bind_device_irq(binding_, line.line, line.trigger).ok();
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
void report(End end, u64 calls, std::string_view text);

// The driver that was loaded from a file, if any. Its bytes stay for a restart.
extern Package loaded;

// Only the fixture knows how to misbehave for the two trials.
inline Package select(u32 scenario)
{
    if (!loaded.file.empty())
    {
        return loaded;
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

template <NetBoard Board, u32 Target>
int run_network()
{
    NetMemory memory(frames());
    if (!memory.storage())
    {
        progress.failed = true;
        log("OK_LIBLINUX net=refused reason=memory\n");
        return -1;
    }
    auto& storage = *memory.storage();
    Supervisor owner{};
    for (;;)
    {
        Board board{};
        Network service(owner, storage, board, port);
        u32 scenario = 0;
#if defined(OK_ENABLE_TEST_POINTS)
        if (loaded.file.empty() && owner.generation < 2)
        {
            scenario = owner.generation + 1;
        }
#endif
        {
            const net::ServiceScope gate;
            const auto chosen = select(scenario);
            if (!service.start(chosen.file, chosen.manifest, chosen.policy, Target, scenario))
            {
                log("OK_LIBLINUX net=refused\n");
            }
        }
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
                service.interrupt(board.route.take());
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
                if (scenario || stopping() || (!progress.attached && !connect(port)))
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
                progress.transmitted |= storage.net.link.stats.tx_packets != 0;
                interrupt::post_event(interrupt::EventSource::network);
                timeout = service.deadline() - now.value();
            }
            const auto status = park(timeout);
            if (!status && status.code() != StatusCode::would_block && !stopping())
            {
                const net::ServiceScope gate;
                service.finish(End::fault);
            }
        }
        if (service.end() != End::stopped)
        {
            report(service.end(), service.calls(), service.text());
        }
        if (service.end() == End::unsafe)
        {
            board.fail_stop();
        }
        if (service.end() == End::quarantined)
        {
            memory.abandon();
        }
        if (service.end() == End::stopped)
        {
            log("OK_LIBLINUX net=stopped charged=0\n");
            return 0;
        }
        if (owner.blocked || stopping() || service.end() == End::refused || owner.attempts >= 4
            || (scenario == 1 && !service.watchdog_fired()) || (scenario == 2 && !service.guard_fault()))
        {
            progress.failed = true;
            return !progress.attached && service.end() == End::refused ? 0 : -1;
        }
        log(scenario == 1   ? "OK_LIBLINUX net_spin=retired\n"
            : scenario == 2 ? "OK_LIBLINUX net_guard=retired\n"
                            : "OK_LIBLINUX net=restart\n");
    }
}
} // namespace ok::domain
