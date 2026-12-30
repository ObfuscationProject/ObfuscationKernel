#pragma once

#include "ok/core/types.hpp"

#include <array>

namespace ok::fs
{
inline constexpr u32 mount_snapshot_capacity = 9;
inline constexpr usize mount_snapshot_path_capacity = 256;

// Captured at attachment, independent of the directory's spelling.
enum class ProviderType : u8
{
    unknown,
    ramfs,
    proc,
    devfs,
    sysfs,
    ext4,
    vfat
};

struct MountTraits
{
    ProviderType type{};
    bool read_only{};
};

enum class MountSnapshotState : u32
{
    unused = 0,
    underlying_ram = 1,
    borrowed_provider = 2,
    owned_provider = 3,
    owned_ram = 4,
    detached = 5,
};

// An owned observation of one registered slot, without authority or node holds.
// Generation is local to one VFS lifetime and changes only with mount topology.
struct MountSnapshot
{
    u32 generation{}, slot{};
    MountSnapshotState state{MountSnapshotState::unused};
    u32 parent_id{}, path_length{};
    std::array<char, mount_snapshot_path_capacity> path{};
    MountTraits provider{};
    bool covered{};
};
} // namespace ok::fs
