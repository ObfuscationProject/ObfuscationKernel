#pragma once

#include "ok/core/types.hpp"

namespace ok::interrupt
{
// CPU 0 only, after secondary park and local interrupt closure.
Status retire_platform_irqs();
} // namespace ok::interrupt
