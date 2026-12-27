#pragma once

#include "ok/core/types.hpp"

namespace ok::window
{
// Publishes /dev/windows (docs/modules/window-service.md). Once, before the
// first user program; the kernel's memory and module files are bound by then.
Status start_service();
void retire_process(u64 pid);
} // namespace ok::window
