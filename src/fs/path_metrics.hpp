#pragma once

// Per-thread counters for hosted workloads only.
#ifdef OK_HOST_PATH_METRICS
namespace ok::fs
{
struct PathMetrics
{
    unsigned walks{}, searches{}, crossings{}, sweeps{}, parents{}, operations{};
    unsigned clears{}, nodes{}, buffers{};
    unsigned duplicate_slots{}, description_slots{}, detached_slots{};
    unsigned metadata{}, hits{}, evictions{}, crc_bytes{};
    unsigned ram_metadata{}, credentials{}, admissions{}, wait_slots{}, mount_slots{};
    unsigned path_copies{}, separators{}, output_bytes{};
    unsigned description_retains{}, desktop_purges{}, retired_copies{};
    unsigned notify_checks{}, notify_locks{}, notify_pages{};
    unsigned node_locks{}, directory_searches{}, cache_bytes{}, time_decodes{};
    unsigned file_lookups{}, staged_copies{}, direct_copies{}, directory_blocks{};
    unsigned undo_images{}, log_copies{}, writeback_visits{}, writeback_maps{};
};

inline thread_local PathMetrics path_metrics;
} // namespace ok::fs

#define OK_PATH_COUNT(field) (++::ok::fs::path_metrics.field)
#else
#define OK_PATH_COUNT(field) ((void)0)
#endif
