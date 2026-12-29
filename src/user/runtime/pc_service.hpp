#pragma once

#include "ok/audio/node.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
bool display_service_due();

// These sources have no deadline queue and may have no device interrupt.
inline bool pc_poll_due()
{
#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
    if (smp::started_mask() != 1)
    {
        return true;
    }
#endif
    using interrupt::EventSource;
    return display_service_due() || !interrupt::event_driven(EventSource::input)
           || (audio::lifecycle && !interrupt::event_driven(EventSource::audio));
}
} // namespace runtime_detail
} // namespace ok::user::native
