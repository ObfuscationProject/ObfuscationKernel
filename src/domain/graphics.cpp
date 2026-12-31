#if defined(OK_LIBLINUX_NET)
#include "boot.hpp"
#include "graphics_host.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/module_services.hpp"
#include "ok/display/seat.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/driver_call.hpp"
#include "ok/user/module_mappings.hpp"
#include "runtime.hpp"

namespace ok::domain
{
namespace
{
constinit GraphicsHost host{};
constinit GraphicsService* service{};
// One queue for each place and one for calls that wait for a place.
constinit std::array<TaskWaitQueue, LL_REQUESTS + 1> callers{};
constinit TaskWaitQueue jobs{};
constinit memory::ChargeAccount charges{};

memory::ModuleMemory& kernel_memory()
{
    return native_module_loader().module_memory();
}

class Files final : public ModuleFileOperations
{
public:
    Status open(ModuleFile& file, const ModuleCall& call) override
    {
        // An open that is dispatched again comes with the kernel lock, which the driver may need.
        const smp::DriverCallWindow unlocked;
        switch (service->open(file, call, file.major << 20 | file.minor))
        {
            case 0:
                return {};
            case -12:
                return Status::no_memory("graphics driver");
            case -13:
                return Status::permission("graphics driver");
            case -16:
                return Status::busy("graphics driver");
            case -23:
                return Status::system_file_limit("graphics files");
            default:
                return Status::no_device("graphics driver");
        }
    }

    void release(ModuleFile& file) override
    {
        service->release(file);
    }

    i64 ioctl(ModuleFile& file, const ModuleCall& call, u32 command, uptr argument) override
    {
        return service->ioctl(file, call, command, argument);
    }

    i64 read(ModuleFile& file, const ModuleCall& call, uptr buffer, usize size, u64&) override
    {
        return service->read(file, call, buffer, size);
    }

    u32 poll(ModuleFile& file, const ModuleCall*) override
    {
        return service->poll(file);
    }

    i64 mmap(ModuleFile& file, const ModuleCall& call, const ModuleMapRequest& request, ModuleMapping& mapping) override
    {
        return service->map(file, call, request, mapping);
    }

    i64 fault(ModuleFile&, void* object, u64 page, ModuleFault& answer) override
    {
        uptr address{};
        u32 memory{};
        if (const auto error = service->fault(object, page, address, memory))
        {
            return error;
        }
        const auto frame = kernel_memory().page_of(address);
        if (!frame)
        {
            return -14; // EFAULT
        }
        // Devices here share the caches, so the pages need no other attribute than the kernel's own view.
        answer = {frame.value(), memory::MappingAttribute::cached};
        return 0;
    }

    void map_open(ModuleFile&, void* object) override
    {
        service->map_open(object);
    }

    void map_close(ModuleFile&, void* object) override
    {
        service->map_close(object);
    }
};

constinit Files files{};

// The native desktop draws into memory that stays the same over a restart of the driver. Each part
// that is new is copied into the buffer that the card shows.
class Screen final : public display::ScanoutDevice
{
public:
    // Memory for the first picture. A later one of another size shows what fits. A larger screen
    // shows a desktop of the largest size that a buffer of the seat can have, in its upper left corner.
    bool prepare()
    {
        const auto picture = service->hold_picture();
        if (!picture.set)
        {
            return false;
        }
        const auto& screen = picture.screen;
        const u32 width = screen.width < 1920 ? screen.width : 1920;
        const u32 height = screen.height < 1080 ? screen.height : 1080;
        static_assert(display::max_buffer_bytes == usize{1920} * 1080 * 4);
        const usize pitch = usize{width} * 4, pages = page_count(pitch * height);
        const auto memory = frames().allocate_contiguous(pages, charges);
        service->show(picture, 0, 0, 0, 0);
        if (!memory)
        {
            return false;
        }
        auto* pixels = reinterpret_cast<u32*>(memory.value().address);
        __builtin_memset(pixels, 0, pages * LL_PAGE);
        mode_ = {
            .width = width,
            .height = height,
            .pitch = static_cast<u32>(pitch),
            .refresh_mhz = screen.refresh < 1000 ? screen.refresh * 1000 : 0
        };
        pixels_ = pixels;
        return true;
    }

    display::ScanoutMode mode() const override
    {
        return mode_;
    }

    u32* framebuffer() override
    {
        return pixels_;
    }

    Status activate() override
    {
        return flush(0, 0, mode_.width, mode_.height);
    }

    // While the driver restarts there is nothing to show. Its new buffer gets the whole picture.
    Status flush(u32 x, u32 y, u32 width, u32 height) override
    {
        const auto picture = pixels_ ? service->hold_picture() : GraphicsService::Picture{};
        if (!picture.set)
        {
            return {};
        }
        const auto& screen = picture.screen;
        const auto clip = [](u32 from, u32& size, u32 limit)
        {
            size = from >= limit ? 0 : size < limit - from ? size : limit - from;
        };
        clip(x, width, mode_.width < screen.width ? mode_.width : screen.width);
        clip(y, height, mode_.height < screen.height ? mode_.height : screen.height);
        for (u32 row = y; row < y + height && width; ++row)
        {
            const auto* from = reinterpret_cast<const u8*>(pixels_) + usize{row} * mode_.pitch + usize{x} * 4;
            usize to = usize{row} * screen.pitch + usize{x} * 4;
            for (usize left = usize{width} * 4; left;)
            {
                const usize inside = to % LL_PAGE, part = left < LL_PAGE - inside ? left : LL_PAGE - inside;
                __builtin_memcpy(reinterpret_cast<u8*>(PageSets::at(*picture.set, to / LL_PAGE)) + inside, from, part);
                from += part;
                to += part;
                left -= part;
            }
        }
        service->show(picture, x, y, width, height);
        return {};
    }

    Status deactivate() override
    {
        return {};
    }

private:
    u32* pixels_{};
    display::ScanoutMode mode_{};
};

constinit Screen screen{};
constinit bool offered{};

struct Node
{
    u32 minor{};
    bool used{};
};

constinit ModuleCharRegion* region{};
constinit std::array<Node, LL_NODES> nodes{};
constinit std::array<char, 13> slot_name{};
} // namespace

void GraphicsHost::wake_worker()
{
    native_module_wake_up(jobs);
    domain::wake(Place::graphics);
}

void GraphicsHost::wake_place(usize place)
{
    native_module_wake_up(callers[place]);
    if (auto* scheduler = module_file_binding.scheduler)
    {
        scheduler->wake_waiters(sched::ThreadWaitReason::device_read, ModuleCallParking::key | place);
    }
}

void GraphicsHost::wake_file(ModuleFile* file)
{
    native_module_file_wake(file);
}

GraphicsHost::Wait GraphicsHost::wait(usize place, bool (*ready)(void*), void* data, bool signals)
{
    // Longer than a request to the card takes, and short enough for others on this CPU.
    constexpr u64 patience = 2'000'000;
    const auto status = native_module_wait_event(
        callers[place],
        ready,
        data,
        signals ? WaitMode::interruptible : WaitMode::uninterruptible,
        patience
    );
    return status ? Wait::done : status.code() == StatusCode::interrupted ? Wait::signal : Wait::timeout;
}

void GraphicsHost::look(bool (*ready)(void*), void* data)
{
    static_cast<void>(native_module_wait_event(jobs, ready, data, WaitMode::uninterruptible, 20'000'000));
}

// The boot check calls from the kernel itself.
constexpr bool from_kernel(const ModuleCall& call)
{
#if defined(OK_ENABLE_TEST_POINTS)
    return !call.space;
#else
    static_cast<void>(call);
    return false;
#endif
}

bool GraphicsHost::alive(const ModuleCall& call)
{
    if (from_kernel(call))
    {
        return true;
    }
    return module_file_binding.scheduler->thread_runs(static_cast<sched::ThreadId>(call.tid));
}

bool GraphicsHost::stopped(const ModuleCall& call)
{
    return !from_kernel(call) && module_file_binding.scheduler->frozen(static_cast<sched::ProcessId>(call.pid));
}

void GraphicsHost::redraw()
{
    static_cast<void>(screen.activate());
}

void GraphicsHost::name(const ModuleCall& call, char (&out)[16])
{
    const auto pid = static_cast<sched::ProcessId>(call.pid);
    const auto* process =
        module_file_binding.scheduler->own_slot(pid) ? module_file_binding.scheduler->find(pid) : nullptr;
    const auto text = process ? process->shown_name() : std::string_view{"program"};
    const usize size = text.size() < sizeof(out) - 1 ? text.size() : sizeof(out) - 1;
    __builtin_memcpy(out, text.data(), size);
    out[size] = 0;
}

bool GraphicsHost::copy_in(const ModuleCall& call, void* to, uptr from, usize size)
{
    if (from_kernel(call))
    {
        __builtin_memcpy(to, reinterpret_cast<const void*>(from), size);
        return true;
    }
    return native_module_copy_from_user(call, to, from, size).ok();
}

bool GraphicsHost::copy_out(const ModuleCall& call, uptr to, const void* from, usize size)
{
    if (from_kernel(call))
    {
        __builtin_memcpy(reinterpret_cast<void*>(to), from, size);
        return true;
    }
    return native_module_copy_to_user(call, to, from, size).ok();
}

i64 GraphicsHost::reserve(const ModuleCall& call, void* record, u32 flags, ModuleFile*& file)
{
    constexpr u32 close_on_exec = 0x080000;
    auto created =
        fs::kernel_module_files
            .create_anonymous(fs::domain_file_slot, files, record, flags & GraphicsService::open_flags, "[drm]");
    if (!created)
    {
        return -23; // ENFILE
    }
    file = created.value();
    const auto fd = native_module_file_install(call, file, flags & close_on_exec);
    if (fd)
    {
        // The descriptor has a reference of its own.
        static_cast<void>(fs::kernel_module_files.put(file));
        return fd.value();
    }
    // The caller frees the record, so this file must not.
    file->private_data = nullptr;
    static_cast<void>(fs::kernel_module_files.put(file));
    return -24; // EMFILE
}

ModuleFile* GraphicsHost::hold(const ModuleCall& call, i32 fd)
{
    const auto file = native_module_file_get(call, fd, &files);
    return file ? file.value() : nullptr;
}

void GraphicsHost::put(ModuleFile* file)
{
    if (file)
    {
        static_cast<void>(fs::kernel_module_files.put(file));
    }
}

void GraphicsHost::cancel(const ModuleCall& call, i32 fd)
{
    if (auto* file = hold(call, fd))
    {
        static_cast<void>(module_file_binding.posix->close(fd));
        put(file);
    }
}

void GraphicsHost::zap(const void* mapping)
{
    if (&user::native::zap_module_mappings != nullptr)
    {
        static_cast<void>(user::native::zap_module_mappings(mapping, 0, 0));
    }
}

void* GraphicsHost::allocate(usize size)
{
    const auto object = kernel_memory().allocate(memory::kernel_memory_slot, size, memory::AllocationContext::kernel);
    return object ? object.value() : nullptr;
}

void GraphicsHost::release(void* object, usize size)
{
    static_cast<void>(kernel_memory().free(memory::kernel_memory_slot, object, size));
}

GraphicsService* graphics_service()
{
    if (!service)
    {
        const auto memory = frames().allocate_contiguous(page_count(sizeof(GraphicsService)), charges);
        if (memory)
        {
            service = ::new (reinterpret_cast<void*>(memory.value().address)) GraphicsService(host);
            service->sets().bind(kernel_memory());
            module_call_parking.due = [](u32 wait) { return service->due(wait); };
        }
    }
    return service;
}

void publish_nodes(const ll_graphics& shared, const PciDevice& device)
{
    constexpr u32 drm = 226;
    auto& table = fs::kernel_module_files;
    if (!region)
    {
        auto added = table.register_region(fs::domain_file_slot, drm, 0, 256, "drm", files, nullptr);
        if (!added)
        {
            log("OK_LIBLINUX graphics_nodes=refused\n");
            return;
        }
        region = added.value();
        constexpr char digits[] = "0123456789abcdef";
        const auto& at = device.address;
        slot_name = {
            '0',
            '0',
            '0',
            '0',
            ':',
            digits[at.bus >> 4],
            digits[at.bus & 15],
            ':',
            digits[at.slot >> 4],
            digits[at.slot & 15],
            '.',
            digits[at.function & 7]
        };
        const u32 subsystem = arch::pci_config_read(at, 0x2c);
        static_cast<void>(table.set_sysfs(
            fs::domain_file_slot,
            region,
            {.bus = ModuleBus::pci,
             .name = {slot_name.data(), 12},
             .driver = "liblinux",
             .vendor = device.vendor,
             .device = device.device,
             .subsystem_vendor = static_cast<u16>(subsystem),
             .subsystem_device = static_cast<u16>(subsystem >> 16),
             .revision = static_cast<u8>(arch::pci_config_read(at, 8)),
             .class_code = device.class_code}
        ));
    }
    std::array<ll_node, LL_NODES> wanted;
    __builtin_memcpy(wanted.data(), shared.nodes, sizeof(wanted));
    const auto listed = [&](u32 minor)
    {
        for (const auto& node : wanted)
        {
            if (node.name[0] && node.device == (drm << 20 | minor))
            {
                return true;
            }
        }
        return false;
    };
    for (auto& node : nodes)
    {
        if (node.used && !listed(node.minor))
        {
            static_cast<void>(table.remove_node(fs::domain_file_slot, region, node.minor));
            node = {};
        }
    }
    for (auto& node : wanted)
    {
        const u32 minor = node.device & 0xfffff;
        bool there = !node.name[0] || node.device >> 20 != drm || minor > 255;
        Node* free{};
        for (auto& known : nodes)
        {
            there |= known.used && known.minor == minor;
            free = known.used ? free : &known;
        }
        if (there || !free)
        {
            continue;
        }
        node.name[sizeof(node.name) - 1] = 0;
        // Render nodes give no right over the screen, so every program may draw.
        const u32 mode = minor >= 128 ? 0666 : 0600;
        if (table.add_node(fs::domain_file_slot, region, minor, node.name, mode))
        {
            *free = {minor, true};
            log("OK_LIBLINUX node=");
            log(node.name);
            log("\n");
        }
    }
}

void offer_screen()
{
    if (offered || !service || !screen.prepare())
    {
        return;
    }
    offered = true;
    const auto added = display::seat().add_scanout(screen, "liblinux");
    log(added ? "OK_LIBLINUX screen=offered\n" : "OK_LIBLINUX screen=refused\n");
}

#if defined(OK_ENABLE_TEST_POINTS)
bool check_graphics()
{
    ModuleCall call{};
    ModuleFile card{};
    const auto ask = [&](u32 command, auto& record)
    {
        for (u32 turns = 0; turns < 1000; ++turns)
        {
            const auto result = service->ioctl(card, call, command, reinterpret_cast<uptr>(&record));
            if (result > ModuleCallParking::parks)
            {
                return result;
            }
        }
        return i64{-5};
    };
    if (service->open(card, call, 226 << 20))
    {
        return false;
    }

    struct Version
    {
        i32 major, minor, patch;
        u64 name_size;
        char* name;
        u64 date_size;
        char* date;
        u64 text_size;
        char* text;
    } version{};

    std::array<char, 32> name{};
    version.name = name.data();
    version.name_size = name.size() - 1;
    bool good = !ask(0xc0406400, version) && name[0];

    // A buffer that programs without the 3D interface use, and its memory.
    struct Create
    {
        u32 height{64}, width{64}, bits{32}, flags{}, handle{}, pitch{};
        u64 size{};
    } create{};

    struct Map
    {
        u32 handle{}, reserved{};
        u64 offset{};
    } map{};

    good = good && !ask(0xc02064b2, create) && create.size >= 64 * 64 * 4;
    map.handle = create.handle;
    good = good && !ask(0xc01064b3, map);
    ModuleMapping mapping{};
    const ModuleMapRequest request{.offset = map.offset, .length = create.size, .protection = 3, .flags = 1};
    i64 mapped = ModuleCallParking::parks;
    for (u32 turns = 0; good && mapped <= ModuleCallParking::parks && turns < 1000; ++turns)
    {
        mapped = service->map(card, call, request, mapping);
    }
    if (good && !mapped)
    {
        uptr first{}, last{};
        u32 kind{};
        good = !service->fault(mapping.object, 0, first, kind)
               && !service->fault(mapping.object, create.size / LL_PAGE - 1, last, kind) && first != last
               && !*reinterpret_cast<const u32*>(last)
               && service->fault(mapping.object, create.size / LL_PAGE, last, kind) < 0;
        service->map_close(mapping.object);
    }
    else
    {
        good = false;
    }
    good = good && !ask(0xc00464b4, create.handle) && ask(0xc00464b4, create.handle) < 0;
    service->release(card);

    // The driver shows its first buffer by itself. A part that changed is the second picture.
    const auto shown = [](u32 count)
    {
        return native_module_wait_event(
                   callers[LL_REQUESTS],
                   [](void* data) { return service->shown() >= *static_cast<u32*>(data); },
                   &count,
                   WaitMode::uninterruptible,
                   5'000'000'000
        )
            .ok();
    };
    good = good && offered && shown(1);
    for (u32 i = 0; good && i < 64; ++i)
    {
        screen.framebuffer()[i] = 0x00c8402a;
    }
    good = good && screen.flush(0, 0, 64, 1).ok() && shown(service->shown() + 1);
    log("OK_LIBLINUX graphics=");
    log(good ? "live driver=" : "failed driver=");
    log(name.data());
    log("\n");
    return good;
}
#endif
} // namespace ok::domain
#endif
