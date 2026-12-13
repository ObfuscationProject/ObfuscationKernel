// Hosted reference for the debug-kernel durable ext4 test point: runs the
// same workload and power-cut matrix (tests/fixtures/ext4_durable_workload.hpp)
// on the host, prints the hashes the guests must reproduce and saves the final
// image for e2fsck.
//
//   ext4-durable-reference FINAL_IMAGE

#include "ext4_realtime_model.hpp"
#include "../fixtures/ext4_durable_workload.hpp"
#include <cstdio>
#include <vector>

using namespace ok;
namespace durable = ok::testing::ext4_durable;

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    testing::ext4_clock::reset();
    std::vector<std::byte> base(durable::fixture_bytes), working(durable::fixture_bytes),
        persistent(durable::fixture_bytes), arena(4u << 20), overlay(4096 * durable::sector);
    std::vector<durable::LogDevice::Entry> entries(32768);
    std::vector<u32> sectors(4096);
    alignas(fs::Ext4FileSystem) static std::byte storage[sizeof(fs::Ext4FileSystem)];
    const durable::Buffers buffers{base, working, persistent, entries, arena, sectors, overlay, storage};
    durable::Report r{};
    if (auto status = durable::run_matrix(buffers, r); !status)
    {
        auto message = status.message();
        std::fprintf(stderr, "FAIL durable reference: %.*s (cut %zu of %zu, policy %zu, steps %zu..%zu)\n",
                     int(message.size()), message.data(), r.cut, r.operations, r.policy, r.lo, r.hi);
        return 1;
    }
    std::FILE *file = std::fopen(argv[1], "wb");
    if (!file || std::fwrite(working.data(), 1, working.size(), file) != working.size())
        return 1;
    std::fclose(file);
    std::printf("operations=%zu steps=%zu recoveries=%zu replayed=%zu final_image=0x%016llx final_tree=0x%016llx\n",
                r.operations, r.steps, r.recoveries, r.replayed, static_cast<unsigned long long>(r.final_image),
                static_cast<unsigned long long>(r.final_tree));
    return 0;
}
