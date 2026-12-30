#pragma once

#include "ok/interrupt/platform.hpp"

namespace ok::interrupt
{
// CPU 0 samples before polling. A remote drain can consume the IRQ summary
// and finish the request after that poll, even across a new scheduler turn.
inline constinit EventSequence housekeeping_event{};
inline constinit usize housekeeping_sample{};

inline void begin_housekeeping()
{
    housekeeping_sample = housekeeping_event.observe();
}

// Shutdown closes admission before scanning active steps. An exit that
// misses the close must already be visible to that scan.
inline constinit EventSequence step_exit{};

inline void finish_step(std::atomic<bool>& active, const std::atomic<bool>& closed)
{
    active.store(false, std::memory_order_seq_cst);
    if (closed.load(std::memory_order_seq_cst))
    {
        signal_event(step_exit);
    }
}

#if defined(OK_IRQ_WAIT_TIME_MODEL)
enum class WaitStage
{
    published,
    armed,
    admitted
};
inline void (*model_wait)(WaitStage){};
inline void (*model_controller)(){};
inline void (*model_completed)(IrqLine){};
inline bool model_routed{};
#endif
} // namespace ok::interrupt
