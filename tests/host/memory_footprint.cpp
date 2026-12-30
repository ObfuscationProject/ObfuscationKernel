#include "ok/core/kernel.hpp"
#include "ok/memory/physical_map.hpp"

#include <cassert>
#include <cstdio>

using namespace ok;

namespace
{
constexpr usize mib = 1024 * 1024;
constexpr usize page = 4096;
constexpr usize surface_pages = (gui::max_gui_surface_pixels * sizeof(u32) + page - 1) / page;
constexpr gui::Rect bounds{0, 0, gui::max_gui_surface_width, gui::max_gui_surface_height};

static_assert(sizeof(Kernel) < 6 * mib);
alignas(page) std::array<std::byte, 128 * mib> ram;
driver::FramebufferDisplayDriver display;

void failure_paths(memory::FrameAllocator& frames)
{
    const auto free = frames.free_frames();
    memory::SlabAllocator small;
    assert(small.initialize(frames, 1, 0));
    driver::RamBlockDriver disk;
    assert(disk.bind_storage(small));
    assert(!disk.bind_storage(small));
    assert(disk.start());

    fs::SimpleDiskFileSystem files;
    assert(files.format(disk, "test"));
    assert(files.create("a", fs::NodeType::regular));
    std::array<std::byte, 512> original{};
    original.fill(std::byte{42});
    assert(files.write_file("a", original));
    assert(frames.free_frames() == free);
    std::array<std::byte, 2 * page> larger{};
    assert(files.write_file("a", larger).code() == StatusCode::no_memory);
    std::array<std::byte, 512> read{};
    auto count = files.read_file_into("a", read);
    assert(count && count.value() == read.size() && read == original);
    assert(frames.free_frames() == free);

    assert(disk.write_blocks(7, original));
    const auto before = disk.io_stats();
    assert(disk.write_blocks(7, larger).code() == StatusCode::no_memory);
    const auto after = disk.io_stats();
    assert(
        after.errors == before.errors + 1 && after.write_operations == before.write_operations
        && after.bytes_written == before.bytes_written
    );
    assert(frames.free_frames() == free);
    assert(disk.read_blocks(7, read) && read == original);
    assert(disk.write_blocks(8, original));
    assert(disk.read_blocks(9, read));
    for (auto byte : read)
    {
        assert(byte == std::byte{});
    }
    assert(disk.write_blocks(17, {}));
    assert(disk.write_blocks(16, original).code() == StatusCode::no_memory);
    assert(disk.read_blocks(8, read) && read == original);
    assert(disk.clear());
    assert(frames.free_frames() == free);

    gui::GuiCompositor gui;
    assert(gui.bind_storage(small));
    assert(gui.start(display));
    assert(gui.play_startup_animation().code() == StatusCode::no_memory);
    assert(!gui.surface_count() && !gui.active_surface() && !gui.startup_animation_frames());

    memory::SlabAllocator one;
    assert(one.initialize(frames, surface_pages, 0));
    gui::GuiCompositor windows;
    assert(windows.bind_storage(one));
    assert(windows.start(display));
    auto first = windows.create_surface(bounds, "first");
    assert(first && frames.free_frames() == free - surface_pages);
    assert(windows.create_surface(bounds, "second").status().code() == StatusCode::no_memory);
    assert(windows.surface_count() == 1 && windows.active_surface() == first.value());
    assert(windows.put_pixel(first.value(), 0, 0, 1));
    assert(windows.destroy_surface(first.value()));
    auto next = windows.create_surface(bounds, "retry");
    assert(next && next.value() == first.value() + 1);
    assert(windows.simulate_crash("test"));
    assert(windows.start(display));
    assert(frames.free_frames() == free);
}

void capacity(memory::SlabAllocator& slab)
{
    driver::VirtioBlockDriver disk;
    assert(disk.bind_storage(slab));
    assert(disk.start());
    const driver::PciDevice device{.id = {.vendor_id = 0x1af4, .class_code = 1}};
    assert(disk.bind(device));
    assert(disk.geometry().block_count == 8192);
    std::array<std::byte, 1024> data{}, read{};
    data.fill(std::byte{1});
    read.fill(std::byte{2});
    assert(disk.read_blocks(7, read));
    for (auto byte : read)
    {
        assert(byte == std::byte{});
    }
    gui::GuiCompositor windows;
    assert(windows.bind_storage(slab));
    assert(windows.start(display));
    assert(!slab.accounting().pages);
    assert(windows.play_startup_animation());
    assert(windows.startup_animation_frames() == 12 && !slab.accounting().pages);
    assert(!windows.create_surface(bounds, "this title cannot fit in the fixed title field"));
    assert(!slab.accounting().pages);
    assert(disk.write_blocks(7, data));
    assert(disk.stop() && disk.start() && disk.bind(device));
    assert(disk.read_blocks(7, read) && read == data);
    assert(!disk.prepare_write(8192, 512));
    assert(!disk.prepare_write(0, 1));
    assert(disk.prepare_write(0, driver::virtio_block_storage_size));
    assert(slab.accounting().pages == 1023);
    assert(disk.write_blocks(8190, data));
    assert(!disk.write_blocks(8191, data));
    assert(disk.read_blocks(8190, read) && read == data);

    std::array<gui::SurfaceId, 12> ids{};
    for (auto& id : ids)
    {
        auto surface = windows.create_surface(bounds, "full");
        assert(surface);
        id = surface.value();
    }
    assert(slab.accounting().pages == 1023 + ids.size() * surface_pages);
    assert(windows.create_surface(bounds, "extra").status().code() == StatusCode::overflow);
    assert(windows.set_surface_chrome(ids.back(), gui::SurfaceChrome::plain));
    assert(windows.fill(ids.back(), 0xff112233));
    assert(windows.destroy_surface(ids[1]));
    assert(windows.present());
    auto color = display.pixel_at(100, 100);
    assert(color && color.value() == 0xff112233);
    assert(windows.stop());
    assert(slab.accounting().pages == 1023);
    assert(disk.clear());
    assert(!slab.accounting().pages);
    assert(disk.write_blocks(8190, data));
    assert(windows.start(display) && windows.create_surface(bounds, "destructor"));
}

void model(usize size)
{
    memory::PhysicalMemoryMap map;
    auto base = reinterpret_cast<uptr>(ram.data());
    assert(map.add({base, size, memory::RegionType::usable}, memory::MapSource::synthetic));
    assert(map.reserve(base, 20 * mib));
    assert(map.normalize(page));
    memory::MemoryManager manager;
    assert(manager.initialize(map, page));
    assert(manager.initialize_objects());
    auto& frames = manager.frames();
    const auto free = frames.free_frames();
    failure_paths(frames);
    assert(frames.free_frames() == free);
    capacity(manager.objects());
    assert(frames.free_frames() == free);
    std::printf(
        "PASS scope=model ram_mib=%zu reserved_mib=20 metadata_pages=%zu peak_slab_pages=%zu\n",
        size / mib,
        manager.metadata_region().size / page,
        manager.objects().accounting().peak_pages
    );
}
} // namespace

int main()
{
    assert(display.start());
    // Hosted kernels with only synthetic frame addresses also support diagnostics.
    driver::RamBlockDriver disk;
    assert(disk.start() && disk.prepare_write(8, 512) && disk.clear());
    gui::GuiCompositor windows;
    assert(windows.start(display) && windows.create_surface(bounds, "model") && windows.stop());
    model(64 * mib);
    model(128 * mib);
}
