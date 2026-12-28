#pragma once
#include "ok/core/types.hpp"

namespace ok::sched
{
inline constexpr usize descriptor_ceiling = 1024;
#if defined(OK_HOSTED_MAX_PROCESS_FDS) && __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
inline constexpr usize max_process_fds = OK_HOSTED_MAX_PROCESS_FDS;
#else
inline constexpr usize max_process_fds = 1024;
#endif
static_assert(max_process_fds >= 64 && max_process_fds <= descriptor_ceiling);
} // namespace ok::sched
