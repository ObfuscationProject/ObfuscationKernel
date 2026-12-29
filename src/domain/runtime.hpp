#pragma once

#include "boot.hpp"
#include "network.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/smp/rcu_state.hpp"

namespace ok::domain
{
void log(std::string_view text);
bool connect(Port& port);
extern Port port;

struct Progress
{
    bool attached{}, timer{}, irq{}, transmitted{}, failed{};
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

template <NetBoard Board, u32 Target>
int run_network()
{
    using namespace package;
    static constinit NetStorage storage{};
    Supervisor owner{};
    Policy policy{.authority = Authority::exact};
    __builtin_memcpy(policy.image.data(), approved_image, 32);
    __builtin_memcpy(policy.manifest.data(), approved_manifest, 32);
    for (;;)
    {
        Board board{};
        Network service(owner, storage, board, port);
        u32 scenario = 0;
#if defined(OK_ENABLE_TEST_POINTS)
        if (owner.generation < 2)
        {
            scenario = owner.generation + 1;
        }
#endif
        {
            const net::ServiceScope gate;
            if (!service.start(fixture, manifest, policy, Target, scenario))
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
                progress.attached = true;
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
        if (service.end() == End::unsafe)
        {
            board.fail_stop();
        }
        if (service.end() == End::stopped)
        {
            log("OK_LIBLINUX net=stopped charged=0\n");
            return 0;
        }
        if (owner.blocked || stopping() || service.end() == End::refused || owner.generation >= 4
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
