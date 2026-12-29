#pragma once

// Compiled into every unit of the loop-cost model, including the UDP service.
namespace net_cost
{
struct Counts
{
    unsigned long validations{}, comparisons{}, scans{}, cleared{}, arms{}, pairs{};
    unsigned long rights_scans{}, page_scans{}, owner_checks{}, local_udp{}, local_tcp{}, signal_frames{};
};

inline Counts counts;
} // namespace net_cost

#define OK_NET_POINT(name, amount) (::net_cost::counts.name += (amount))
