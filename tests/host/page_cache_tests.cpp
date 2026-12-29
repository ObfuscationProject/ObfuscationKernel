#include "../../src/core/storage_accounting.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/memory/physical_map.hpp"
#include "ok/user/native_page_pool.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>

using namespace ok;
using namespace ok::memory;
using ok::fs::FilePageCache;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{

// Host-backed RAM through the boot form, so cached pages are writable bytes.
MemoryManager& memory()
{
    alignas(4096) static std::array<std::byte, 256 * 4096> ram{};
    static MemoryManager manager;
    static bool ready = false;
    if (!ready)
    {
        PhysicalMemoryMap map;
        CHECK(map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable}, MapSource::fdt).ok());
        CHECK(map.normalize(4096).ok());
        CHECK(manager.initialize(map, 4096) && manager.initialize_objects());
        ready = true;
    }
    return manager;
}

void binding()
{
    FilePageCache cache;
    ChargeAccount pages;
    CHECK(!cache.bound() && cache.lookup(0).status().code() == StatusCode::not_initialized);
    CHECK(cache.obtain(0).status().code() == StatusCode::not_initialized && cache.clear());
    MemoryManager model;
    FrameMetadataStorage<4> metadata;
    const MemoryRegion region{0x100000, 4 * 4096, RegionType::usable};
    CHECK(model.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(cache.bind(model, pages).code() == StatusCode::not_initialized);
    CHECK(cache.bind(memory(), pages) && cache.bind(memory(), pages).code() == StatusCode::already_exists);
}

void lifecycle()
{
    FilePageCache cache;
    ChargeAccount pages;
    CHECK(cache.bind(memory(), pages));
    const usize free_before = memory().frames().free_frames();
    const usize slab_before = memory().objects().accounting().pages;
    // Out-of-order creation keeps the index sorted; pages start zeroed and stale.
    for (u64 index : {7u, 2u, 40u, 0u, 9u, 3u, 100u, 5u, 6u, 8u})
    {
        auto page = cache.obtain(index);
        CHECK(page);
        const auto* bytes = reinterpret_cast<const std::byte*>(page.value().address);
        for (usize i = 0; i < 4096; ++i)
        {
            CHECK(bytes[i] == std::byte{});
        }
    }
    CHECK(pages.used() == 10 && memory().frames().free_frames() < free_before - 10 + 1);
    CHECK(cache.accounting().pages == 10 && cache.accounting().index_capacity == 16);
    CHECK(cache.pin(40) && !cache.discard_fill(40));
    CHECK(cache.unpin(40) && cache.discard_fill(40) && !cache.lookup(40));
    CHECK(cache.obtain(40) && cache.mark_uptodate(40) && !cache.discard_fill(40));
    auto again = cache.obtain(40);
    CHECK(again && again.value().address == cache.lookup(40).value().address && pages.used() == 10);
    CHECK(cache.lookup(41).status().code() == StatusCode::not_found);

    // Fill, mark dirty, walk write-back in index order, clean.
    auto* data = reinterpret_cast<std::byte*>(cache.lookup(9).value().address);
    data[0] = std::byte{0x42};
    CHECK(cache.mark_dirty(9).code() == StatusCode::invalid_argument);
    for (u64 index : {9u, 2u, 100u})
    {
        CHECK(cache.mark_uptodate(index) && cache.mark_dirty(index));
    }
    CHECK(cache.next_dirty(0).value() == 2 && cache.next_dirty(3).value() == 9 && cache.next_dirty(10).value() == 100);
    CHECK(cache.mark_submitted(2, 1) && cache.submitted(2) && cache.accounting().dirty == 3);
    CHECK(cache.lookup(2) && cache.submitted_blocks(2) == 1);
    CHECK(cache.mark_submitted(2, 4) && cache.submitted_blocks(2) == 5);
    CHECK(cache.mark_dirty(2) && !cache.submitted(2));
    CHECK(fs::cache_delta[0].pages == 10 && fs::cache_delta[0].dirty == 3);
    CHECK(cache.mark_submitted(2) && cache.mark_clean(2) && !cache.submitted(2));
    CHECK(!cache.mark_submitted(2) && cache.next_dirty(0).value() == 9);
    CHECK(cache.mark_submitted(9));
    CHECK(cache.accounting().dirty == 2 && cache.accounting().uptodate == 4);

    // Eviction keeps pinned and dirty pages; truncate respects pins.
    CHECK(cache.pin(3) && cache.pin(3) && cache.accounting().pinned == 1);
    auto evicted = cache.evict_clean();
    CHECK(evicted && evicted.value() == 7 && cache.accounting().pages == 3);
    CHECK(
        cache.lookup(9) && cache.lookup(100) && cache.lookup(3)
        && cache.lookup(40).status().code() == StatusCode::not_found
    );
    CHECK(cache.lookup(9) && reinterpret_cast<std::byte*>(cache.lookup(9).value().address)[0] == std::byte{0x42});
    CHECK(cache.truncate(3).code() == StatusCode::busy && cache.accounting().pages == 3);
    CHECK(
        cache.truncate(10) && cache.accounting().pages == 2
        && cache.next_dirty(10).status().code() == StatusCode::not_found
    );
    CHECK(sched::block_traffic[0].cancelled == 4096);
    CHECK(fs::cache_delta[0].pages == 2 && fs::cache_delta[0].dirty == 1);
    CHECK(cache.clear().code() == StatusCode::busy); // Pinned and dirty pages remain.
    CHECK(cache.unpin(3) && cache.unpin(3) && cache.unpin(3).code() == StatusCode::invalid_argument);
    CHECK(cache.clear().code() == StatusCode::busy); // Page 9 is still dirty.
    {
        const smp::ScopedHostedCpu remote{1};
        CHECK(cache.mark_clean(9) && cache.clear());
    }
    CHECK(fs::cache_delta[0].pages + fs::cache_delta[1].pages == 0);
    CHECK(fs::cache_delta[0].dirty + fs::cache_delta[1].dirty == 0);
    CHECK(pages.used() == 0 && cache.accounting().pages == 0 && cache.accounting().index_capacity == 0);
    // Only the slab's cached class pages (its documented reclamation policy) remain.
    const usize slab_after = memory().objects().accounting().pages;
    CHECK(memory().frames().free_frames() + (slab_after - slab_before) == free_before);
}

void pressure()
{
    using user::native::NativePagePool;
    auto& manager = memory();
    auto& frames = manager.frames();
    NativePagePool pool;
    ChargeAccount pages;
    bool busy = true;
    FilePageCache cache;
    CHECK(cache.bind(manager, pages, &busy));
    CHECK(cache.obtain(0) && cache.mark_uptodate(0) && cache.mark_dirty(0));
    CHECK(cache.obtain(1) && cache.pin(1) && cache.obtain(2) && cache.mark_uptodate(2));
    CHECK(pool.activate(frames, NativePagePool::Source::qualified_firmware, 0, frames.total_frames(), true));
    const auto free = frames.free_frames();
    CHECK(!pool.reserve_user(free + 1) && !pool.charged());
    CHECK(cache.lookup(2) && pages.used() == 3);
    frames.set_cache_busy(busy, false);
    CHECK(!cache.lookup(2) && pages.used() == 2 && frames.free_frames() == free + 1);
    CHECK(pool.reserve_user(free + 1));
    CHECK(!cache.lookup(2) && cache.lookup(0) && cache.lookup(1) && pages.used() == 2);
    CHECK(!cache.obtain(3, AllocationContext::atomic) && !frames.allocate());
    CHECK(cache.unpin(1));
    auto object = pool.allocate_kernel_page();
    CHECK(object && !cache.lookup(1) && pages.used() == 1 && !frames.allocate());
    CHECK(pool.release_kernel_page(object.value()) && pool.cancel_user(free + 1));
    CHECK(cache.mark_clean(0) && cache.clear() && !pages.used());
}

void ages()
{
    auto& manager = memory();
    auto& frames = manager.frames();
    ChargeAccount pages;
    FilePageCache cache;
    CHECK(cache.bind(manager, pages));
    CHECK(cache.obtain(0) && cache.obtain(1) && cache.obtain(2) && cache.pin(2));
    CHECK(cache.lookup(0));
    CHECK(frames.trim_clean(1));
    CHECK(!cache.lookup(1) && cache.lookup(2));
    if constexpr (pressure_enabled)
    {
        CHECK(cache.lookup(0) && frames.counters.cached == 2);
    }
    CHECK(cache.unpin(2) && cache.clear() && frames.counters.cached == 0);
}

void pressure_goals()
{
    if constexpr (!pressure_enabled)
    {
        return;
    }
    auto& manager = memory();
    auto& frames = manager.frames();
    ChargeAccount pages, request;
    FilePageCache cache;
    CHECK(cache.bind(manager, pages));
    for (usize i = 0; i < 5; ++i)
    {
        CHECK(cache.obtain(i));
    }
    user::native::NativePagePool pool;
    CHECK(
        pool.activate(frames, user::native::NativePagePool::Source::qualified_firmware, 0, frames.total_frames(), true)
    );
    const auto promise = frames.available() + 1;
    CHECK(pool.reserve_user(promise) && pages.used() == 4 && !frames.available());
    auto frame = frames.allocate(request, 2);
    CHECK(frame && frames.available() == 2 && pages.used() == 1);
    CHECK(frames.release(frame.value(), request) && pool.cancel_user(promise) && cache.clear());

    unsigned calls{};
    fs::set_storage_page_memory(&manager);
    fs::set_storage_housekeeping(
        [](void* context, u64) -> Status
        {
            ++*static_cast<unsigned*>(context);
            return {};
        },
        &calls
    );
    CHECK(fs::run_storage_housekeeping(1) && fs::run_storage_housekeeping(2) && calls == 1);
    frames.counters.writeback = true;
    CHECK(fs::run_storage_housekeeping(3) && calls == 2 && !frames.counters.writeback);
    CHECK(fs::stop_storage_housekeeping());
    fs::set_storage_page_memory(nullptr);
}

void mapped_accounting()
{
    auto& manager = memory();
    const auto& counters = manager.frames().counters;
    const auto& local = fs::cache_delta[smp::current_cpu()];
    ChargeAccount pages;
    FilePageCache cache;
    CHECK(cache.bind(manager, pages));
    const auto frame = cache.obtain(7);
    CHECK(frame && cache.mark_uptodate(7) && cache.mark_dirty(7));
    CHECK(cache.mark_dirty(7));
    CHECK(local.pages == 1 && local.dirty == 1);
    CHECK(counters.cached == pressure_enabled && counters.dirty == pressure_enabled);
    CHECK(cache.mark_clean(7) && cache.clear());
    CHECK(!local.pages && !local.dirty && !counters.cached && !counters.dirty);
}

void limits()
{
    FilePageCache cache;
    ChargeAccount pages{2};
    CHECK(cache.bind(memory(), pages));
    CHECK(cache.obtain(0) && cache.obtain(1));
    CHECK(cache.obtain(2).status().code() == StatusCode::no_memory && cache.accounting().pages == 2);
    CHECK(cache.pin(9).code() == StatusCode::not_found && cache.mark_uptodate(9).code() == StatusCode::not_found);
}

} // namespace

int main()
{
    mapped_accounting();
    binding();
    lifecycle();
    limits();
    pressure();
    ages();
    pressure_goals();
    std::puts("OK_HOST page_cache index=pass dirty=pass pins=pass evict=pass truncate=pass clear=pass limits=pass");
    return 0;
}
