#pragma once

#include "ok/core/types.hpp"

namespace ok::fs
{
// CPU 0 owns the deferred checkpoint and samples it before direct return and idle.
inline constinit u64 storage_deadline{~u64{0}};
} // namespace ok::fs
