// seat0: the kernel's display and input mechanism instance
// (docs/modules/display-input.md). Module devices attach through
// src/core/display_attach.cpp.

#include "ok/display/seat.hpp"

#include <atomic>

// A platform whose rescue console scans out from kernel memory (ramfb) points
// the display back at it; platforms without one leave this undefined.
extern "C" void ok_platform_display_reclaim() __attribute__((weak));

extern "C" ok::usize ok_platform_input_handoff(bool lent) __attribute__((weak));

namespace ok::display
{
namespace
{
constinit Seat seat_instance{};
constinit std::atomic<bool> rescue_input_lent_{};
} // namespace

usize lend_rescue_input(bool lent)
{
    // The BKL excludes rescue polls. Keep IRQ posts suppressed through return.
    if (lent)
    {
        rescue_input_lent_.store(true, std::memory_order_release);
    }
    const auto packet_size = ok_platform_input_handoff ? ok_platform_input_handoff(lent) : 0;
    if (!lent)
    {
        rescue_input_lent_.store(false, std::memory_order_release);
    }
    return packet_size;
}

bool rescue_input_lent()
{
    return rescue_input_lent_;
}

Seat& seat()
{
    return seat_instance;
}

void reclaim_rescue_console()
{
    if (seat_instance.take_reclaim() && ok_platform_display_reclaim != nullptr)
    {
        ok_platform_display_reclaim();
    }
}

} // namespace ok::display
