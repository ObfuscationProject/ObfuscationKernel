#pragma once

#include "ok/core/types.hpp"

namespace ok::audio
{
// Start after optional driver attachment, before the first user program.
Status start_service();
// False retains the completion indication across a busy gate.
bool poll_device();
void retire_process(u32 pid);
void revoke();
Status shutdown();

// Boot installs these only for an attached output, before concurrent dispatch.
struct Lifecycle
{
    void (*exit)(u32){};
    void (*revoke)(){};
    Status (*shutdown)(){};

    explicit operator bool() const
    {
        return shutdown != nullptr;
    }
};

inline constinit Lifecycle lifecycle{};

inline void revoke_session()
{
    if (lifecycle.revoke)
    {
        lifecycle.revoke();
    }
}
} // namespace ok::audio
