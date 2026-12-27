#pragma once

// Single-threaded hosted workload only.
#ifdef OK_HOST_PATH_METRICS
namespace ok::fs
{
struct PathMetrics
{
    unsigned walks{}, searches{}, crossings{}, sweeps{}, parents{}, operations{};
};

inline PathMetrics path_metrics;
} // namespace ok::fs

#define OK_PATH_COUNT(field) (++::ok::fs::path_metrics.field)
#else
#define OK_PATH_COUNT(field) ((void)0)
#endif
