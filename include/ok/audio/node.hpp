#pragma once

#include "ok/core/kernel_state.hpp"
#include "ok/core/types.hpp"
#include "ok/sched/module_file_handle.hpp"
#include "ok/smp/gate.hpp"

#include <atomic>

namespace ok::audio
{
OK_KERNEL_STATE smp::ServingGate<smp::LockRank::audio> service_gate OK_KERNEL_STATE_INIT({});

// Advisory for one local pick. Tids are never reused.
OK_KERNEL_STATE std::atomic<u32> refill_tid OK_KERNEL_STATE_INIT({});

class PlaybackDevice;
// Arm teardown before the next boot hook can fail.
Status attach_playback(PlaybackDevice& device, std::string_view name);

// Start after optional driver attachment, before the first user program.
Status start_service();
// CPU 0 checks drains even without a device post. False retains a busy post.
[[nodiscard]] bool drain_pending();
bool poll_device(bool notified = true);
void retire_process(u32 pid);
void revoke();
Status shutdown();

// Boot installs these only for an attached output, before concurrent dispatch.
struct Lifecycle
{
    void (*exit)(u32){};
    void (*revoke)(){};
    Status (*shutdown)(){};
    void (*last_close)(const void*, sched::ModuleFileHandle){};

    explicit operator bool() const
    {
        return shutdown != nullptr;
    }
};

OK_KERNEL_STATE Lifecycle lifecycle OK_KERNEL_STATE_INIT({});

inline void revoke_session()
{
    if (lifecycle.revoke)
    {
        lifecycle.revoke();
    }
}
} // namespace ok::audio
