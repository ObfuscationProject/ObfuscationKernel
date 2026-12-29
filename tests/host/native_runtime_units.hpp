#pragma once
// Hosted tests compile the native runtime as one translation unit so they can
// reach its private state. Runners therefore exclude src/user/runtime.cpp and
// src/user/runtime/*.cpp from separate compilation.
#include "../../src/user/runtime.cpp"
#include "../../src/user/runtime/desktop.cpp"
#include "../../src/user/runtime/diagnostics.cpp"
#include "../../src/user/runtime/display.cpp"
#include "../../src/user/runtime/entry.cpp"
#include "../../src/user/runtime/futex.cpp"
#include "../../src/user/runtime/hotplug.cpp"
#include "../../src/user/runtime/interrupts.cpp"
#include "../../src/user/runtime/jobctl.cpp"
#include "../../src/user/runtime/loader.cpp"
#include "../../src/user/runtime/module_files.cpp"
#include "../../src/user/runtime/mqueue.cpp"
#include "../../src/user/runtime/net.cpp"
#include "../../src/user/runtime/pipe.cpp"
#include "../../src/user/runtime/pty.cpp"
#include "../../src/user/runtime/signals.cpp"
#include "../../src/user/runtime/smp.cpp"
#include "../../src/user/runtime/timers.cpp"
#include "../../src/user/runtime/tty.cpp"
#include "../../src/user/runtime/vm.cpp"
#include "../../src/user/runtime/wait.cpp"

#ifndef OK_HOSTED_REMAP
// These backends use the records themselves as translations.
ok::Status ok::arch::execution::remap(const AddressSpace&, const PageMapping&)
{
    return {};
}
#endif

#if defined(OK_NATIVE_SIGNAL_RUNTIME) || defined(OK_CLOCK_MODEL_SAMPLE)
namespace ok::arch
{
// The hosted clock is stationary between explicit advances.
Result<time::RealtimeSample> realtime_sample()
{
    const auto wall = realtime();
    if (!wall)
    {
        return wall.status();
    }
    const auto now = monotonic_nanoseconds();
    if (!now)
    {
        return now.status();
    }
    return time::RealtimeSample{wall.value(), {now.value(), 1}};
}
} // namespace ok::arch
#endif
