#pragma once

#include "ok/core/types.hpp"
#include "ok/time/epoch.hpp"

namespace ok::arch
{

// The platform clock for the supported QEMU platform profile. The epoch is the
// first successful initialization, not civil time. Initialization is idempotent
// and runs on the boot CPU. On the profiles that start secondary CPUs (x86_64,
// aarch64, rv64) any CPU may read monotonic time without a lock, and no reading
// is below one returned earlier on any CPU; elsewhere reads stay serialized.
Status initialize_clock();
[[nodiscard]] Result<u64> monotonic_nanoseconds();
// The scheduler uses zero when the platform clock cannot be sampled.
[[nodiscard]] u64 accounting_nanoseconds() noexcept;
[[nodiscard]] Result<time::MonotonicPoint> monotonic_sample();
[[nodiscard]] Status clock_status();
// Terminal for this boot. Call before known reset/suspend/restore/frequency
// changes; this cannot detect missed whole hardware-counter wraps by itself.
void invalidate_clock();
// Returns zero before successful initialization, otherwise the counter's
// conversion granularity rounded upward to whole nanoseconds (not accuracy).
[[nodiscard]] u64 clock_resolution_ns();
// The counter's frequency in Hz, or zero before successful initialization. On
// every profile but the PC the platform timer counts the same counter.
[[nodiscard]] u64 clock_frequency();

} // namespace ok::arch
