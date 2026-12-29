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
        : acquired_(enabled && gate.enter_scope())
    {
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
    bool (*has_overlay)(const Node&){};
};

inline constinit const Operations* operations{};

// The copy is synchronous and cannot enter the fault resolver. A refusal
// leaves both buffers untouched so the caller can retry outside both gates.
struct Transfer
{
    usize size;
    bool writing;
    void* context;
    bool (*copy)(void*, std::span<std::byte>);
    bool retry{};

    Status decline()
    {
        retry = true;
        return Status::fault("file transfer needs staging");
    }
};

// Bound by the provider with its page cache, so before any file is mapped.
struct Provider
{
    // The caller's own reference is the node's last one.
    bool (*sole_reference)(const Node&);
    // Mapped bytes of this linked file are dropped: no clean seal any more.
    // Returns the inode number for the report.
    Result<u32> (*data_lost)(Node&);
    Status (*check_write)(Node&, usize offset, usize size);
    Result<usize> (*transfer)(Node&, usize, Transfer&){};
};

inline constinit const Provider* provider{};

inline bool can_drop(Status status)
{
    return status.code() == StatusCode::no_space || status.code() == StatusCode::unsupported;
}

inline Status flush(const void* filesystem, Flush mode, const Node* target = nullptr)
{
    return operations ? operations->flush(filesystem, mode, target) : Status{};
}
} // namespace ok::fs::mapped
