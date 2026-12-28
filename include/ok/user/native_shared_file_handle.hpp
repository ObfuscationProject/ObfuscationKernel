#pragma once
#include "ok/core/types.hpp"

#include <span>
#include <string_view>

namespace ok::user::native
{
struct SharedFileHandle
{
    u64 owner{}, generation{};
    u16 slot{};

    [[nodiscard]] explicit operator bool() const
    {
        return owner && generation;
    }

    [[nodiscard]] bool operator==(const SharedFileHandle&) const = default;
};

// Optional provider of the RAM filesystems: contents of regular files, and
// zeroed pages for more nodes, which stay until the VFS goes away. Standalone
// VFS users need no frame allocator.
class SharedMemoryFiles;

struct ShmStorage
{
    struct Extent
    {
        usize size{}, pages{};
    };

    struct Usage
    {
        usize limit{}, used{};
    };

    SharedMemoryFiles* owner{};
    Result<SharedFileHandle> (*create)(SharedMemoryFiles&, std::string_view, u32, u32){};
    Status (*release)(SharedMemoryFiles&, SharedFileHandle){};
    Extent (*extent)(SharedMemoryFiles&, SharedFileHandle){};
    Usage (*usage)(SharedMemoryFiles&){};
    Result<usize> (*read)(SharedMemoryFiles&, SharedFileHandle, usize, std::span<std::byte>){};
    Status (*write)(SharedMemoryFiles&, SharedFileHandle, usize, std::span<const std::byte>){};
    Result<usize> (*append)(SharedMemoryFiles&, SharedFileHandle, std::span<const std::byte>){};
    Status (*resize)(SharedMemoryFiles&, SharedFileHandle, usize){};
    void* (*take_page)(SharedMemoryFiles&){};
    void (*return_page)(SharedMemoryFiles&, void*){};
};
} // namespace ok::user::native
