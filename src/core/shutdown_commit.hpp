#pragma once

#include "ok/core/shutdown.hpp"
#include "ok/smp/return_work.hpp"

namespace ok::detail
{
template <ShutdownServices Services>
Status commit_and_notify(
    ShutdownCoordinator<Services>& coordinator,
    const Result<ShutdownCaller>& caller,
    ShutdownTicket ticket
)
{
    auto status = caller ? coordinator.commit(caller.value(), ticket) : caller.status();
    if (coordinator.must_hold())
    {
        smp::return_work[0].post();
    }
    return status;
}
} // namespace ok::detail
