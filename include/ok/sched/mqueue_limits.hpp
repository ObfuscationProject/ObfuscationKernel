#pragma once
#include "ok/core/types.hpp"

namespace ok::sched::mqueue
{
inline constexpr usize queues_max = 256, msg_max = 10, msgsize_max = 8192;
inline constexpr usize msg_default = 10, msgsize_default = 8192;
inline constexpr usize priority_limit = 32768, waiters_max = 256;
inline constexpr usize user_bytes = 819200, total_bytes = 8 * 1024 * 1024;
inline constexpr usize resource = 12;
} // namespace ok::sched::mqueue
