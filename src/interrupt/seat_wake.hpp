#pragma once

#include "ok/display/device.hpp"
#include "ok/uapi/input.h"

#include <array>
#include <atomic>

namespace ok::interrupt
{
// Device handlers cannot inspect the BKL-owned seat.
inline constinit std::array<std::atomic<const display::InputDevice*>, OK_INPUT_MAX_DEVICES> seat_inputs{};
inline constinit std::atomic<bool> seat_work_pending{};
} // namespace ok::interrupt
