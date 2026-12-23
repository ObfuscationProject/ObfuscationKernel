#pragma once

#include "../../fixtures/ext4_durable_workload.hpp"
#include "ok/core/kernel.hpp"

namespace ok::tests
{
// The durable ext4 writer on this profile's CPU: a journalled workload on a
// RAM disk (batches of eight operations, file pages written back through the
// kernel allocator), then every flushed cut and every fourth all-issued cut is
// recovered (journal replay, orphan reclaim) and must match a step boundary no
// older than the last committed batch.
// The final image must equal the hosted reference that e2fsck checked. This
// is guest execution of the filesystem code on a modelled disk, not a device
// or power-loss qualification.
inline Status check_ext4_durable_power_cut(Kernel& kernel)
{
    namespace durable = testing::ext4_durable;
    auto& frames = kernel.memory().frames();
    const usize page = frames.page_size();
    const auto pages = [&](usize bytes) { return (bytes + page - 1) / page; };

    struct Run
    {
        memory::PhysicalFrame frame{};
        usize count{};
    };

    std::array<Run, 8> runs{};
    memory::ChargeAccount account;
    const auto release = [&]()
    {
        for (auto& run : runs)
        {
            if (run.count)
            {
                static_cast<void>(frames.release_contiguous(run.frame, run.count, account));
            }
        }
    };
    constexpr usize entry_capacity = 4096, overlay_sectors = 1024;
    const std::array<usize, 8> sizes{
        durable::fixture_bytes,
        durable::fixture_bytes,
        durable::fixture_bytes,
        entry_capacity * sizeof(durable::LogDevice::Entry),
        2u << 20,
        overlay_sectors * sizeof(u32),
        overlay_sectors * durable::sector,
        sizeof(fs::Ext4FileSystem)
    };
    std::array<std::byte*, 8> bytes{};
    for (usize i = 0; i < sizes.size(); ++i)
    {
        auto run = frames.allocate_contiguous(pages(sizes[i]), account);
        if (!run)
        {
            release();
            return run.status();
        }
        runs[i] = {run.value(), pages(sizes[i])};
        bytes[i] = reinterpret_cast<std::byte*>(run.value().address);
    }
    const durable::Buffers buffers{
        {bytes[0], sizes[0]},
        {bytes[1], sizes[1]},
        {bytes[2], sizes[2]},
        {reinterpret_cast<durable::LogDevice::Entry*>(bytes[3]), entry_capacity},
        {bytes[4], sizes[4]},
        {reinterpret_cast<u32*>(bytes[5]), overlay_sectors},
        {bytes[6], sizes[6]},
        {bytes[7], pages(sizes[7]) * page},
        &kernel.memory()
    };
    durable::Report report{};
    auto status = durable::run_matrix(buffers, report, 4);
    release();
    if (!status)
    {
        return status;
    }
    if (report.final_image != durable::expected_final_image || report.final_tree != durable::expected_final_tree)
    {
        return Status::fault("durable ext4 final image differs from the hosted e2fsck-checked reference");
    }
    if (report.recoveries < report.steps || !report.replayed)
    {
        return Status::fault("durable ext4 matrix recovered too few cuts");
    }
    // 4 KiB frames bind the page cache: then write-back must have run.
    if (page == 4096 && (!report.write_back || !report.written_back))
    {
        return Status::fault("durable ext4 write-back was not exercised");
    }
    return Status::success();
}
} // namespace ok::tests
