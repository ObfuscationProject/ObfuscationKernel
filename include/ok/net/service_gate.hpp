#pragma once

// The network services' gate (WP7a; a deviation from spec 2, which puts the
// services under the class A net_stack lock). The UDP and TCP services, the
// socket waits (TcpStreamWaits, the UDP receive owners), the TCP immediate
// runtime, the Ethernet executor and the link poller run under this one class
// B gate instead: the Linux and native socket operations copy user memory
// (and may resolve a page under mm) between service calls, which no class A
// holder may do. Socket calls of every CPU serialize on it; they no longer
// need the big kernel lock. The transmit backlog stays under net_stack,
// taken inside the gate. Rank net_service (13) sits above the signal gate
// (12, WP7b: a signal holder may tear down socket state) and below every
// other gate, so the holder may take mm, a provider gate or any spin lock,
// and a kernel-lock holder may enter it; its holder never takes the kernel
// lock or the signal gate.
#include "ok/sched/idle_window.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/return_work.hpp"

namespace ok::net
{
inline constinit smp::ServingGate<smp::LockRank::net_service> service_gate{};

// Holds the gate for a scope; nested scopes on the holding CPU take nothing.
class ServiceScope final
{
public:
    enum class Access
    {
        inspect,
        update
    };

    explicit ServiceScope(Access access = Access::inspect) noexcept
        : access_(access)
    {
        entered_ = service_gate.enter_scope();
    }

    ~ServiceScope()
    {
        if (entered_)
        {
            service_gate.leave();
        }
        // A socket call can advance the deadline cached by CPU 0.
        if (access_ == Access::update)
        {
            smp::return_work[0].post_before_wake();
            if (sched::idle_window.earlier(smp::current_cpu() != 0))
            {
                smp::send_ipi(0, smp::ipi_kick);
            }
        }
    }

    ServiceScope(const ServiceScope&) = delete;
    ServiceScope& operator=(const ServiceScope&) = delete;

private:
    Access access_;
    bool entered_{};
};

// Debug kernels count a network service access without the gate.
inline void check_service_gate([[maybe_unused]] const char* site) noexcept
{
    smp::check_held(service_gate, site);
}
} // namespace ok::net
