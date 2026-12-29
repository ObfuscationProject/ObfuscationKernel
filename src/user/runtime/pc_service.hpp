#pragma once

#include "ok/arch/clock.hpp"
#include "ok/audio/node.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
bool display_service_due();

// These sources have no deadline queue and may have no device interrupt.
inline bool device_poll_due()
{
#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
    if (smp::started_mask() != 1)
    {
        return true;
    }
#endif
    using interrupt::EventSource;
    return display_service_due() || !interrupt::event_driven(EventSource::console)
           || !interrupt::event_driven(EventSource::input)
           || (audio::lifecycle && !interrupt::event_driven(EventSource::audio));
}

inline u64 device_poll_deadline(u64 target)
{
    if (device_poll_due())
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return 0;
        }
        if (now.value() < target && target - now.value() > 10'000'000)
        {
            return now.value() + 10'000'000;
        }
    }
    return target;
}
} // namespace runtime_detail
} // namespace ok::user::native
