#pragma once

#include "ok/core/types.hpp"

namespace ok::audio
{
// Start after optional driver attachment, before the first user program.
Status start_service();
void poll_device();
void retire_process(u32 pid);
void revoke();
Status shutdown();
} // namespace ok::audio
