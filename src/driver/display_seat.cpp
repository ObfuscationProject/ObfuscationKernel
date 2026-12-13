// seat0: the kernel's display and input mechanism instance
// (docs/modules/display-input.md). Module devices attach through
// src/core/display_attach.cpp.

#include "ok/display/seat.hpp"

// A platform whose rescue console scans out from kernel memory (ramfb) points
// the display back at it; platforms without one leave this undefined.
extern "C" void ok_platform_display_reclaim() __attribute__((weak));

namespace ok::display
{
namespace
{
constinit Seat seat_instance{};
} // namespace

Seat &seat()
{
    return seat_instance;
}

void reclaim_rescue_console()
{
    if (seat_instance.take_reclaim() && ok_platform_display_reclaim != nullptr)
        ok_platform_display_reclaim();
}

} // namespace ok::display
