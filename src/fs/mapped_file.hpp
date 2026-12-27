#pragma once

#include "ok/fs/vfs.hpp"
#include "ok/smp/gate.hpp"

namespace ok::fs::mapped
{
// Serialize admission, descriptor I/O and write-back. The VM calls ordinary
// node operations inside this gate, always outside shm_gate and mm.
inline constinit smp::ServingGate<smp::LockRank::mapped_file> gate{};

class Hold final : private NonCopyable
{
public:
    explicit Hold(bool enabled = true)
        : acquired_(enabled && !gate.owned_by_current_cpu())
    {
        if (acquired_)
        {
            static_cast<void>(gate.enter());
        }
    }

    ~Hold()
    {
        if (acquired_)
        {
            gate.leave();
        }
    }

private:
    bool acquired_;
};

enum class Flush
{
    background,
    sync,
    seal
};

// Bound by the runtime on first use. A provider opts in by exposing its
// page cache and observing these hooks under the gate.
struct Operations
{
    void (*read)(const Node&, usize, std::span<std::byte>);
    void (*written)(Node&, usize, std::span<const std::byte>);
    Status (*shrink)(Node&, usize);
    void (*resized)(Node&, usize);
    Status (*flush)(const void* filesystem, Flush mode, const Node* target);
};

inline constinit const Operations* operations{};

inline Status flush(const void* filesystem, Flush mode, const Node* target = nullptr)
{
    return operations ? operations->flush(filesystem, mode, target) : Status{};
}
} // namespace ok::fs::mapped
