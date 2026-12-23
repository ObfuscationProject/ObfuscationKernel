// Hosted reference for the debug-kernel durable ext4 test point: runs the
// same workload and power-cut matrix (tests/fixtures/ext4_durable_workload.hpp)
// on the host, with page-cache write-back and written through, requires both
// to reach the same final image, prints the hashes the guests must reproduce
// and saves the final image for e2fsck.
//
//   ext4-durable-reference FINAL_IMAGE

#include "../fixtures/ext4_durable_workload.hpp"
#include "ext4_realtime_model.hpp"
#include "ok/memory/physical_map.hpp"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ok;
namespace durable = ok::testing::ext4_durable;

namespace
{
memory::MemoryManager& host_memory()
{
    alignas(4096) static std::array<std::byte, 1024 * 4096> ram{};
    static memory::MemoryManager manager;
    static bool ready = false;
    if (!ready)
    {
        memory::PhysicalMemoryMap map;
        if (!map.add(
                {reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable},
                memory::MapSource::fdt
            )
            || !map.normalize(4096) || !manager.initialize(map, 4096) || !manager.initialize_objects())
        {
            std::abort();
        }
        ready = true;
    }
    return manager;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 2;
    }
    testing::ext4_clock::reset();
    std::vector<std::byte> base(durable::fixture_bytes), working(durable::fixture_bytes),
        persistent(durable::fixture_bytes), arena(4u << 20), overlay(4096 * durable::sector);
    std::vector<durable::LogDevice::Entry> entries(32768);
    std::vector<u32> sectors(4096);
    alignas(fs::Ext4FileSystem) static std::byte storage[sizeof(fs::Ext4FileSystem)];
    durable::Report results[2]{};
    for (int cached = 1; cached >= 0; --cached)
    {
        const durable::Buffers buffers{
            base,
            working,
            persistent,
            entries,
            arena,
            sectors,
            overlay,
            storage,
            cached ? &host_memory() : nullptr
        };
        auto& r = results[cached];
        if (auto status = durable::run_matrix(buffers, r); !status)
        {
            auto message = status.message();
            std::fprintf(
                stderr,
                "FAIL durable reference (%s): %.*s (cut %zu of %zu, policy %zu, steps %zu..%zu, equals step %zu)\n",
                cached ? "write-back" : "write-through",
                int(message.size()),
                message.data(),
                r.cut,
                r.operations,
                r.policy,
                r.lo,
                r.hi,
                r.matched
            );
            return 1;
        }
        if (cached && (!r.write_back || !r.written_back))
        {
            std::fprintf(stderr, "FAIL durable reference: write-back was not exercised\n");
            return 1;
        }
        if (cached)
        {
            std::FILE* file = std::fopen(argv[1], "wb");
            if (!file || std::fwrite(working.data(), 1, working.size(), file) != working.size())
            {
                return 1;
            }
            std::fclose(file);
        }
    }
    if (results[0].final_image != results[1].final_image || results[0].final_tree != results[1].final_tree)
    {
        std::fprintf(stderr, "FAIL durable reference: write-back and write-through final images differ\n");
        return 1;
    }
    const auto& r = results[1];
    std::printf(
        "operations=%zu steps=%zu recoveries=%zu replayed=%zu commits=%llu written_back=%llu "
        "uncached_recoveries=%zu final_image=0x%016llx final_tree=0x%016llx\n",
        r.operations,
        r.steps,
        r.recoveries,
        r.replayed,
        static_cast<unsigned long long>(r.commits),
        static_cast<unsigned long long>(r.written_back),
        results[0].recoveries,
        static_cast<unsigned long long>(r.final_image),
        static_cast<unsigned long long>(r.final_tree)
    );
    return 0;
}
