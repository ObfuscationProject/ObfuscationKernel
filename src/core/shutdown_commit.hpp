#pragma once

#include "ok/core/shutdown.hpp"
#include "ok/smp/return_work.hpp"

namespace ok::detail
{
template <ShutdownServices Services>
Status commit_and_notify(
    ShutdownCoordinator<Services>& coordinator,
    const Result<ShutdownCaller>& caller,
    ShutdownTicket ticket,
    auto&& publish
)
{
    const bool queued = coordinator.must_hold();
    const auto status = caller ? coordinator.commit(caller.value(), ticket) : caller.status();
    if (status && !queued)
    {
        publish();
        smp::return_work[0].post_before_wake();
        if (smp::current_cpu())
        {
            smp::send_ipi(0, smp::ipi_device);
        }
    }
    return status;
}
} // namespace ok::detail
