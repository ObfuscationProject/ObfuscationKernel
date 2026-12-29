// Use the native frame registry and mapping directory over aligned host RAM.
#include "../../src/arch/user_clock_elf.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/sched/resources.hpp"
#include "ok/user/native_mapping_pages.hpp"

#include <cassert>
#include <cstdio>
#include <new>

namespace ok::arch
{
u64 clock_frequency()
{
    return 1000000000;
}

Result<u64> monotonic_nanoseconds()
{
    return u64{7};
}

Result<time::RealtimeSample> realtime_sample()
{
    return Status::io_error("RTC absent");
}

bool available{};

namespace vclock
{
bool enable_counter()
{
    return available;
}
} // namespace vclock

Status execution::release_idle_tables() noexcept
{
    return {};
}
} // namespace ok::arch

namespace ok::user::native
{
namespace hw = arch::execution;
using Pages = MappingPages;
NativePagePool page_pool;

struct LinuxExec
{
    static constexpr auto architecture = arch::Architecture::x86_64;
};

#include "../../src/user/runtime/clock_pages.inc"

void exercise()
{
    static memory::FrameAllocator allocator;
    static memory::FrameMetadataStorage<32> metadata;
    alignas(4096) static u8 ram[32 * 4096];
    memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
    assert(allocator.initialize({&region, 1}, 4096, metadata.bytes));
    assert(page_pool.activate(allocator, NativePagePool::Source::qualified_firmware, 8));
    assert(start_clock_pages() && !clock_pages_ready() && !page_pool.used_count());
    arch::available = true;
    assert(start_clock_pages() && start_clock_pages() && clock_pages_ready() && page_pool.used_count() == 2);
    {
        Pages images[2];
        sched::MemoryMap maps[2];
        for (usize i = 0; i < 2; ++i)
        {
            auto& pages = images[i];
            auto& map = maps[i];
            assert(map_clock_pages(pages, map));
            assert(pages.size() == 2 && map.area_count() == 2);
            assert(pages[0].flags == (hw::page_read | hw::page_execute) && pages[1].flags == hw::page_read);
            assert(map.allows_user_access(vc::code_address, 1, memory::page_execute));
            assert(!map.allows_user_access(vc::data_address, 1, memory::page_execute));
            for (usize j = 0; j < 2; ++j)
            {
                const auto address = pages[j].virtual_address;
                assert(address == (j ? vc::data_address : vc::code_address));
                assert(!map.allows_user_access(address, 1, memory::page_write));
                assert(page_pool.reference_count(pages.frame(j)->address) == 2 + i);
                assert(pages.frame(j)->address == images[0].frame(j)->address);
            }
        }
        assert(release_idle_pages() && !clock_pages_ready());
        for (auto& pages : images)
        {
            assert(page_pool.release_reference(*pages.frame(0)));
            assert(page_pool.release_reference(*pages.frame(1)));
        }
    }
    assert(!page_pool.used_count());
}
} // namespace ok::user::native

int main()
{
    ok::user::native::exercise();
    std::puts("PASS clock mapping protection, counter eligibility, shared frame retention and retirement");
}
