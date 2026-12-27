#pragma once

#include "ok/display/device.hpp"
#include "ok/smp/lock.hpp"
#include "ok/uapi/input.h"

#include <array>
#include <atomic>

namespace ok::interrupt
{
// Device handlers cannot inspect the BKL-owned seat.
static_assert(OK_INPUT_MAX_DEVICES <= 32);
using SeatPostLock = smp::RankedSpinLock<smp::LockRank::irq_router>;
inline constinit SeatPostLock seat_post_lock{};
inline constinit std::array<const display::InputDevice*, OK_INPUT_MAX_DEVICES> seat_inputs{};
// A single mask coalesces IPIs without losing which device posted.
inline constinit std::atomic<u32> seat_work_pending{};
} // namespace ok::interrupt
