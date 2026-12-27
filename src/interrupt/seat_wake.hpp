#pragma once

#include <atomic>

namespace ok::interrupt
{
// Device handlers cannot inspect the BKL-owned seat.
inline constinit std::atomic<bool> seat_input_active{};
inline constinit std::atomic<bool> seat_work_pending{};
} // namespace ok::interrupt
