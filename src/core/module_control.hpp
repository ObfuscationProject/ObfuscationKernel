#pragma once

#include "ok/core/types.hpp"
#include "ok/user/user.hpp"

namespace ok::core
{

// Module control from a system call is administrative. Linux requires
// CAP_SYS_MODULE in the caller's effective set; this kernel has no
// capability sets, so the effective identity decides, as for clock_settime
// (user::check_realtime_setting): effective UID 0 or the kernel itself. A
// real UID of 0 with another effective UID is refused, and a set-user-ID
// root program (effective 0) is admitted. Refusal is StatusCode::permission
// (EPERM), before the path is read or the loader runs.
[[nodiscard]] inline Status check_module_control(user::Credentials credentials)
{
    if (!user::is_privileged(credentials))
    {
        return Status::permission("module control requires administrative authority");
    }
    return Status::success();
}

} // namespace ok::core
