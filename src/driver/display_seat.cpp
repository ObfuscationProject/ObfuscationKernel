// seat0: the kernel's display and input mechanism instance
// (docs/modules/display-input.md). Module devices attach through
// src/core/display_attach.cpp.

#include "ok/display/seat.hpp"
#include "ok/smp/kernel_work.hpp"

#include <atomic>

// A platform whose rescue console scans out from kernel memory (ramfb) points
// the display back at it; platforms without one leave this undefined.
// The platform keeps what a reclaim could not finish; settle reports it.
extern "C" ok::Status ok_platform_display_reclaim() __attribute__((weak));
extern "C" ok::Status ok_platform_display_settle(bool finish) __attribute__((weak));

extern "C" void ok_platform_ps2_handoff(bool lent, ok::display::Ps2Framing&) __attribute__((weak));

namespace ok::display
{
namespace
{
constinit Seat seat_instance{};
constinit std::atomic<bool> rescue_input_lent_{};
} // namespace

void lend_rescue_input(bool lent, Ps2Framing& framing)
{
    // The BKL excludes rescue polls. Keep IRQ posts suppressed through return.
    if (lent)
    {
        rescue_input_lent_.store(true, std::memory_order_release);
    }
    if (ok_platform_ps2_handoff)
    {
        ok_platform_ps2_handoff(lent, framing);
    }
    else
    {
        framing = {};
    }
    if (!lent)
    {
        rescue_input_lent_.store(false, std::memory_order_release);
    }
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
        static_cast<void>(ok_platform_display_reclaim());
    }
}

Status settle_rescue_console(bool finish)
{
    smp::check_bkl("display.settle_rescue_console");
    return ok_platform_display_settle ? ok_platform_display_settle(finish) : Status{};
}

} // namespace ok::display
