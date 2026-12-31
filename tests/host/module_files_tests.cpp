// The module file table alone (ok/fs/module_file_table.hpp, GPU plan K2
// rows 12, 14 and 16; docs/modules/module-files.md): regions, majors and
// ranges, node paths and directories, file references and the one release,
// stale and forged handles, unload holds and the sysfs view. A second build
// defines OK_HOSTED_LOCK_MODEL and OK_LOCK_DEBUG and races host threads
// standing in for CPUs over opens, references and puts. scope=model.

#include "ok/fs/module_file_table.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"
#endif

using namespace ok;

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
struct Counting final : ModuleFileOperations
{
    std::atomic<usize> opens{0}, releases{0};

    Status open(ModuleFile& file, const ModuleCall& call) override
    {
        file.private_data = this;
        if (call.pid == 99)
        {
            return Status::denied("refused caller");
        }
        opens.fetch_add(1);
        return Status::success();
    }

    void release(ModuleFile& file) override
    {
        CHECK(file.private_data == this || file.major == 0);
        releases.fetch_add(1);
    }
};

const ModuleCall caller{nullptr, 7, 7, 0, 0, 0, 0, 0, 0};

void regions()
{
    static fs::ModuleFileTable table;
    static Counting ops;
    for (const u32 major : {1U, 4U, 5U, 10U, 13U, 136U, 240U})
    {
        CHECK(table.register_region(0, major, 0, 1, "x", ops, nullptr).status().code() == StatusCode::denied);
    }
    CHECK(table.register_region(0, 512, 0, 1, "x", ops, nullptr).status().code() == StatusCode::denied);
    CHECK(
        table.register_region(fs::domain_file_slot + 1, 226, 0, 1, "x", ops, nullptr).status().code()
        == StatusCode::denied
    );
    CHECK(table.register_region(0, 226, 0, 257, "x", ops, nullptr).status().code() == StatusCode::invalid_argument);
    CHECK(table.register_region(0, 226, 0, 1, "", ops, nullptr).status().code() == StatusCode::invalid_argument);
    auto drm = table.register_region(0, 226, 0, 64, "drm", ops, nullptr);
    CHECK(drm);
    auto render = table.register_region(0, 226, 128, 64, "drm-render", ops, nullptr);
    CHECK(render);
    CHECK(table.register_region(1, 226, 63, 2, "x", ops, nullptr).status().code() == StatusCode::already_exists);
    // Dynamic majors: 254 downward, skipping 240.
    std::array<ModuleCharRegion*, 6> dynamic{};
    for (usize i = 0; i < dynamic.size(); ++i)
    {
        auto region = table.register_region(2, 0, 0, 1, "dyn", ops, nullptr);
        CHECK(region);
        dynamic[i] = region.value();
        CHECK(table.region_major(region.value()).value() == 254 - i);
    }
    CHECK(table.register_region(2, 0, 0, 1, "dyn", ops, nullptr).status().code() == StatusCode::overflow);
    CHECK(table.regions_of(2) == 6 && table.regions_of(0) == 2);
    CHECK(table.unregister_region(1, dynamic[0]).code() == StatusCode::invalid_argument); // Foreign.
    for (auto* region : dynamic)
    {
        CHECK(table.unregister_region(2, region));
    }
    CHECK(table.unregister_region(2, dynamic[0]).code() == StatusCode::invalid_argument); // Second time.

    // Nodes and directories.
    CHECK(table.add_node(0, drm.value(), 0, "dri/card0", 0660));
    CHECK(table.add_node(0, render.value(), 128, "dri/renderD128", 0666));
    CHECK(table.add_node(0, drm.value(), 1, "fixture", 0600));
    CHECK(table.add_node(0, drm.value(), 2, "dri", 0600).code() == StatusCode::already_exists);
    CHECK(table.add_node(0, drm.value(), 2, "fixture/x", 0600).code() == StatusCode::already_exists);
    CHECK(table.add_node(0, drm.value(), 2, "", 0600).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(0, drm.value(), 2, "dri/", 0600).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(0, drm.value(), 2, "dri/a b", 0600).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(0, drm.value(), 64, "dri/card64", 0600).code() == StatusCode::invalid_argument);
    const auto card = table.find_node(*table.find_directory("dri"), "card0");
    CHECK(card && table.node(*card).major == 226 && table.node(*card).minor == 0 && table.node(*card).mode == 0660);
    CHECK(table.find_node(-1, "fixture") && !table.find_node(-1, "card0"));
    CHECK(table.node_name(*card) == "card0" && table.directory_name(*table.find_directory("dri")) == "dri");
    // Directories go with their last node.
    CHECK(table.remove_node(0, drm.value(), 0) && table.remove_node(0, render.value(), 128));
    CHECK(!table.find_directory("dri"));
    CHECK(table.remove_node(0, drm.value(), 0).code() == StatusCode::not_found);
    // At most four directories and eight top-level entries.
    for (u32 minor = 2; minor < 6; ++minor)
    {
        char path[16];
        std::snprintf(path, sizeof(path), "d%u/n", minor);
        CHECK(table.add_node(0, drm.value(), minor, path, 0600));
    }
    CHECK(table.add_node(0, drm.value(), 6, "d6/n", 0600).code() == StatusCode::overflow);
    CHECK(table.unregister_region(0, drm.value()));
    CHECK(table.unregister_region(0, render.value()));
    CHECK(table.statistics().nodes == 0 && table.statistics().regions == 0);
}

void files()
{
    static fs::ModuleFileTable table;
    static Counting ops;
    auto drm = table.register_region(3, 226, 0, 256, "drm", ops, &table);
    CHECK(drm && table.add_node(3, drm.value(), 128, "dri/renderD128", 0666));
    const auto node = *table.find_node(*table.find_directory("dri"), "renderD128");
    auto opened = table.open_node(node, 2 | 0x800 | 0x40, caller);
    CHECK(opened && ops.opens == 1);
    auto file = table.acquire(opened.value());
    CHECK(file && file.value()->major == 226 && file.value()->minor == 128 && file.value()->driver_data == &table);
    CHECK(file.value()->flags == (2U | 0x800U)); // Only the access mode and O_NONBLOCK are kept.
    CHECK(table.references(opened.value()).value() == 2);
    CHECK(table.put(file.value()) && table.references(opened.value()).value() == 1);
    // A refused open frees its file without a release.
    const ModuleCall refused{nullptr, 99, 99, 0, 0, 0, 0, 0, 0};
    CHECK(table.open_node(node, 2, refused).status().code() == StatusCode::denied);
    CHECK(table.statistics().files == 1 && ops.releases == 0);
    // Forged and stale handles.
    CHECK(!table.acquire({opened.value().slot, opened.value().generation + 1}));
    ModuleFile forged{};
    CHECK(table.reference(&forged).code() == StatusCode::invalid_argument);
    CHECK(
        table.put(reinterpret_cast<ModuleFile*>(reinterpret_cast<std::byte*>(file.value()) + 8)).code()
        == StatusCode::invalid_argument
    );
    // Holds: the region and an unload stay refused while a file lives.
    CHECK(table.unregister_region(3, drm.value()).code() == StatusCode::busy);
    CHECK(table.begin_unload(3).code() == StatusCode::busy && table.files_of(3) == 1);
    CHECK(table.put(opened.value()) && ops.releases == 1 && table.files_of(3) == 0);
    CHECK(!table.acquire(opened.value()) && table.put(opened.value()).code() == StatusCode::bad_descriptor);
    // While unloading, no open or creation starts.
    CHECK(table.begin_unload(3));
    CHECK(table.open_node(node, 2, caller).status().code() == StatusCode::no_device);
    CHECK(table.create_anonymous(3, ops, nullptr, 2, "[x]").status().code() == StatusCode::busy);
    table.end_unload(3);
    // Only the kernel may name the window service's device.
    CHECK(
        table.register_region(3, fs::window_major, fs::window_minor, 1, "window", ops, nullptr).status().code()
        == StatusCode::denied
    );
    CHECK(
        table.register_region(fs::kernel_file_slot, fs::window_major, fs::seat_minor, 1, "x", ops, nullptr)
            .status()
            .code()
        == StatusCode::denied
    );
    auto window = table.register_region(fs::kernel_file_slot, fs::window_major, fs::window_minor, 1, "w", ops, nullptr);
    CHECK(window && table.unregister_region(fs::kernel_file_slot, window.value()));
    // Anonymous files: one reference for the module; the last put releases.
    auto anon = table.create_anonymous(3, ops, nullptr, 2, "[dma-buf]");
    CHECK(anon && anon.value()->major == 0 && !anon.value()->driver_data);
    CHECK(table.reference(anon.value()) && table.reference(anon.value()));
    const auto handle = table.handle_of(anon.value());
    CHECK(handle && table.name(handle.value()) == "[dma-buf]" && table.references(handle.value()).value() == 3);
    CHECK(table.put(anon.value()) && table.put(anon.value()) && ops.releases == 1);
    CHECK(table.put(anon.value()) && ops.releases == 2 && !table.handle_of(anon.value()));
    // Modules together may hold 128 files.
    std::array<ModuleFile*, fs::ModuleFileTable::module_file_capacity> all{};
    for (auto& slot : all)
    {
        auto made = table.create_anonymous(3, ops, nullptr, 2, "[fill]");
        CHECK(made);
        slot = made.value();
    }
    CHECK(table.create_anonymous(3, ops, nullptr, 2, "[x]").status().code() == StatusCode::system_file_limit);
    // The files of a driver domain do not take their places.
    auto domain = table.create_anonymous(fs::domain_file_slot, ops, nullptr, 2, "[drm]");
    CHECK(domain && table.put(domain.value()));
    // The kernel's own services have a share the modules cannot take.
    auto kernel = table.create_anonymous(fs::kernel_file_slot, ops, nullptr, 2, "[kernel]");
    CHECK(kernel && table.put(kernel.value()) && ops.releases == 4);
    for (auto* slot : all)
    {
        CHECK(table.put(slot));
    }
    CHECK(ops.releases == 4 + all.size() && table.statistics().files == 0);
    CHECK(table.unregister_region(3, drm.value()));
}

void sysfs()
{
    static fs::ModuleFileTable table;
    static Counting ops;
    auto drm = table.register_region(4, 226, 0, 256, "drm", ops, nullptr);
    CHECK(
        drm && table.add_node(4, drm.value(), 0, "dri/card0", 0666)
        && table.add_node(4, drm.value(), 128, "dri/renderD128", 0666)
    );
    ModuleSysfsDevice device{ModuleBus::pci, "0000:00:02.0", "virtio_gpu", 0x1af4, 0x1050, 0x1af4, 0x1100, 1, 0x030000};
    CHECK(!table.region_of_device(226, 128)); // No description yet.
    ModuleSysfsDevice bad = device;
    bad.name = "00:02.0";
    CHECK(table.set_sysfs(4, drm.value(), bad).code() == StatusCode::invalid_argument);
    bad.name = "0000:00:02.G";
    CHECK(table.set_sysfs(4, drm.value(), bad).code() == StatusCode::invalid_argument);
    bad = device;
    bad.driver = "a/b";
    CHECK(table.set_sysfs(4, drm.value(), bad).code() == StatusCode::invalid_argument);
    CHECK(table.set_sysfs(5, drm.value(), device).code() == StatusCode::invalid_argument);
    CHECK(table.set_sysfs(4, drm.value(), device));
    const auto region = table.region_of_device(226, 128);
    CHECK(region && !table.region_of_device(226, 1));
    const auto view = table.sysfs(*region);
    CHECK(view.used && view.major == 226 && view.nodes == 2 && view.device.vendor == 0x1af4);
    bool card = false, render = false;
    for (usize i = 0; i < view.nodes; ++i)
    {
        card |= view.minors[i] == 0 && view.names[i].view() == "card0" && view.paths[i].view() == "dri/card0";
        render |=
            view.minors[i] == 128 && view.names[i].view() == "renderD128" && view.paths[i].view() == "dri/renderD128";
    }
    CHECK(card && render);
    CHECK(table.unregister_region(4, drm.value()) && !table.region_of_device(226, 128));
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Four CPUs open and put files of one node, reference and put one shared
// anonymous file, and create and put their own: every file is released
// exactly once and the table ends empty.
void concurrent()
{
    static fs::ModuleFileTable table;
    static Counting ops;
    auto drm = table.register_region(6, 226, 0, 1, "drm", ops, nullptr);
    CHECK(drm && table.add_node(6, drm.value(), 0, "card0", 0666));
    const auto node = *table.find_node(-1, "card0");
    auto shared = table.create_anonymous(6, ops, nullptr, 2, "[shared]");
    CHECK(shared);
    std::atomic<u64> failures{0}, made{0};
    test::race(
        4,
        [&](unsigned cpu)
        {
            test::Sequence random{cpu * 131u + 7};
            for (int round = 0; round < 2000; ++round)
            {
                if (!table.reference(shared.value()))
                {
                    ++failures;
                }
                auto opened = table.open_node(node, 2, caller);
                ModuleFile* own{};
                if (random.next() % 2)
                {
                    auto created = table.create_anonymous(6, ops, nullptr, 2, "[own]");
                    if (created)
                    {
                        own = created.value();
                        made.fetch_add(1);
                    }
                }
                if (!table.put(shared.value()))
                {
                    ++failures;
                }
                if (opened)
                {
                    made.fetch_add(1);
                    if (!table.put(opened.value()))
                    {
                        ++failures;
                    }
                }
                if (own && !table.put(own))
                {
                    ++failures;
                }
            }
        }
    );
    CHECK(failures.load() == 0);
    CHECK(table.put(shared.value()));
    CHECK(ops.releases.load() == made.load() + 1);
    CHECK(table.statistics().files == 0 && table.files_of(6) == 0);
    CHECK(table.unregister_region(6, drm.value()));
    CHECK(test::lock_violations() == 0);
}
#endif
} // namespace

int main()
{
    regions();
    files();
    sysfs();
#if defined(OK_HOSTED_LOCK_MODEL)
    concurrent();
    std::puts("module file table race model: pass");
#endif
    std::puts("module file table model: pass");
    return 0;
}
