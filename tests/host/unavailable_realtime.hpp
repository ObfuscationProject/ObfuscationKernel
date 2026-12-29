#pragma once
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"

// Existing hosted runtime tests do not acquire a platform RTC. Their fake
// monotonic provider must never become an implicit UTC provider.
namespace ok::arch
{
Status initialize_realtime()
{
    return Status::not_initialized("hosted RTC unavailable");
}

Result<time::EpochTime> realtime()
{
    return Status::not_initialized("hosted RTC unavailable");
}

#ifndef OK_MODEL_REALTIME_SAMPLE
Result<time::RealtimeSample> realtime_sample()
{
    return Status::not_initialized("hosted RTC unavailable");
}

#endif
time::AnchorInfo realtime_info()
{
    return {};
}

Result<time::MonotonicPoint> monotonic_sample()
{
    auto value = monotonic_nanoseconds();
    return value ? Result<time::MonotonicPoint>(time::MonotonicPoint{value.value(), 1})
                 : Result<time::MonotonicPoint>(value.status());
}

Status set_realtime(time::EpochTime, time::MonotonicPoint)
{
    return Status::unsupported("this hosted regression does not exercise clock setting");
}

// The kernel samples inside the realtime lock; a hosted model is serialized.
Status set_realtime_now(time::EpochTime epoch)
{
    return time::commit_realtime_setting(epoch, [] { return monotonic_sample(); }, set_realtime);
}

} // namespace ok::arch
