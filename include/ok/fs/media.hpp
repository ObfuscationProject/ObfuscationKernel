#pragma once
#include "ok/fs/page_cache.hpp"
#include "ok/fs/vfs.hpp"

namespace ok::fs
{
struct MediaOptions
{
    u32 uid{}, gid{}, mask{0022};
    EpochClock clock{};
    i8 utc_quarters{};
    memory::MemoryManager* memory{};

    u32 permissions(bool directory, bool readonly) const
    {
        return (directory ? 0777u : 0666u) & ~mask & ~(readonly ? 0222u : 0u);
    }
};
} // namespace ok::fs
