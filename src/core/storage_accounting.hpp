#pragma once

#include "ok/smp/lock.hpp"

namespace ok::fs
{
// Signed deltas modulo the native word: reclaim can run on a different CPU.
struct alignas(64) CacheDelta
{
    std::atomic<uptr> pages{}, dirty{};
};

inline constinit std::array<CacheDelta, smp::max_cpus> cache_delta{};
} // namespace ok::fs

namespace ok::sched
{
// Synchronous device completions stay on the issuing CPU. The scheduler
// folds the occupied interval at switch-out, independently of syscall bytes.
struct alignas(64) BlockTraffic
{
    u64 reads{}, writes{}, start_reads{}, start_writes{}, cancelled{}, start_cancelled{};
};

inline constinit std::array<BlockTraffic, smp::max_cpus> block_traffic{};
} // namespace ok::sched
