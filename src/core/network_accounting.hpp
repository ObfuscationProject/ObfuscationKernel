#pragma once

#include "ok/smp/lock.hpp"

#include <span>

namespace ok
{
// The extension has no statistics hook. Count frames accepted at its edge.
struct alignas(64) LinkTraffic
{
    std::atomic<uptr> rx{}, tx{}, rx_bytes{}, tx_bytes{}, multicast{}, tx_errors{};
};

inline constinit std::array<LinkTraffic, smp::max_cpus> link_traffic{};

inline Status sent_frame(Status result, usize bytes)
{
    auto& cpu = link_traffic[smp::current_cpu()];
    if (result)
    {
        smp::detail::owner_add(cpu.tx);
        smp::detail::owner_add(cpu.tx_bytes, bytes);
    }
    else if (result.code() != StatusCode::would_block)
    {
        smp::detail::owner_add(cpu.tx_errors);
    }
    return result;
}

inline void received_frame(std::span<const std::byte> bytes)
{
    auto& cpu = link_traffic[smp::current_cpu()];
    smp::detail::owner_add(cpu.rx);
    smp::detail::owner_add(cpu.rx_bytes, bytes.size());
    if (!bytes.empty() && (static_cast<u8>(bytes[0]) & 1) && bytes[0] != std::byte{255})
    {
        smp::detail::owner_add(cpu.multicast);
    }
}
} // namespace ok
