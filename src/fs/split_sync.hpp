#pragma once

#include "ok/smp/cpu.hpp"

#include <array>
#include <utility>

namespace ok::fs
{
class Node;

// The mount owns the checkpoint. A waiter only names its generation.
// Draining is for exit, shutdown and callers which cannot park.
struct SyncTicket
{
    void* mount{};
    u64 serial{};
    Status (*advance)(void*, u64, SyncTicket*){};
    bool (*yield)(u64){};
    u64 started{};
    bool waiting{};
    bool draining{};
    bool barrier{};  // An explicit sync may share the quiescing checkpoint.
    bool mutation{}; // Owns the write or truncate in this generation.
    bool retry{};    // Joined before admission. The original operation still has to run.
    // Checkpoints of others met since the call last moved data. Callers that
    // commit without a pause could pass it by for ever: at the limit it drains
    // the one it meets and is admitted in the same gate turn.
    static constexpr u32 join_limit = 8;
    u32 joins{};
    u64 request{};
    bool (*ready)(void*, u64, u64){};
    // A pending write already copied the input and resolved append.
    usize offset{}, accepted{}, length{}, committed{};

    Status poll(bool drain = false)
    {
        waiting = false;
        draining = drain;
        auto status = advance(mount, serial, this);
        if (status.code() != StatusCode::would_block)
        {
            mount = nullptr;
            if (!status && mutation && length && committed)
            {
                // A failed final batch cannot revoke an earlier checkpoint.
                accepted = committed;
                return {};
            }
        }
        return status;
    }
};

// Opt in only for this exact node, or the periodic hook (null node).
// The binding ends on return from the provider, before any scheduler wait.
class SyncScope final : private NonCopyable
{
public:
    SyncScope(const Node* node, SyncTicket& ticket)
        : node_(node)
        , ticket_(ticket)
        , previous_(std::exchange(current_[smp::current_cpu()], this))
    {
        ticket_.barrier = ticket_.mutation = false;
        ticket_.length = ticket_.committed = 0;
    }

    ~SyncScope()
    {
        current_[smp::current_cpu()] = previous_;
    }

    // Admission and each chunk of a captured transfer share the binding.
    static SyncTicket* current(const Node* node)
    {
        auto* scope = current_[smp::current_cpu()];
        return scope && scope->node_ == node && !scope->used_ ? &scope->ticket_ : nullptr;
    }

    static SyncTicket* take(const Node* node)
    {
        auto* scope = current_[smp::current_cpu()];
        if (!scope || scope->node_ != node || std::exchange(scope->used_, true))
        {
            return nullptr;
        }
        return &scope->ticket_;
    }

private:
    const Node* node_;
    SyncTicket& ticket_;
    SyncScope* previous_;
    bool used_{};
    inline static constinit std::array<SyncScope*, smp::max_cpus> current_{};
};
} // namespace ok::fs
