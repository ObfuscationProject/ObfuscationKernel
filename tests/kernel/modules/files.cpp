// Fixture module "ok-fixture-files": exercises the module file exports a
// Linux-API compatibility layer builds its DRM character devices, dma-buf and
// sync_file descriptors on (ok/core/module_files.hpp, GPU plan K2 rows 12, 13,
// 14, 15 and 16). It registers the DRM major with two nodes, serves ioctl, read
// and poll, creates anonymous files and gets them back from descriptors, and
// checks the refusals. The kernel check drives it through the file table,
// the scheduler's descriptions and the POSIX descriptor table.

#include "files_fixture.hpp"

namespace
{
using namespace ok;
using namespace ok::test::files_fixture;

NativeModuleContext module_context{};
ModuleCharRegion* region{};
u32 token = anon_token;

// Signals: the completion the wait requests wait for, and its completer.
Completion done{};
KernelTask* completer{};
u64 completer_delay_ms{};
u32 interrupted_waits{};

class Anonymous final : public ModuleFileOperations
{
public:
    void release(ModuleFile&) override
    {
        ++releases;
    }

    i64 ioctl(ModuleFile& file, const ModuleCall&, u32 command, uptr argument) override
    {
        if (command == wait_done || command == wait_done_uninterruptible)
        {
            const auto status = native_module_wait_for_completion(
                done,
                command == wait_done ? sched::WaitMode::interruptible : sched::WaitMode::uninterruptible,
                static_cast<u64>(argument) * 1'000'000ULL
            );
            if (status)
            {
                return 0;
            }
            if (status.code() == StatusCode::interrupted)
            {
                ++interrupted_waits;
                return module_restart_syscall;
            }
            return status.code() == StatusCode::would_block ? -110 : -22;
        }
        if (command != anon_value)
        {
            return -25;
        }
        return static_cast<i64>(*static_cast<const u32*>(file.private_data) & 0xffU);
    }

    u32 poll(ModuleFile&, const ModuleCall*) override
    {
        return module_poll_in;
    }

    u32 releases{0};
};

Anonymous anonymous;

class DeviceFile final : public ModuleFileOperations
{
public:
    Status open(ModuleFile& file, const ModuleCall&) override
    {
        file.private_data = this;
        ++opens;
        return Status::success();
    }

    void release(ModuleFile& file) override
    {
        if (file.private_data == this)
        {
            ++releases;
        }
    }

    i64 ioctl(ModuleFile&, const ModuleCall& call, u32 command, uptr argument) override
    {
        switch (command)
        {
            case echo:
            {
                u32 pair[2]{};
                if (!native_module_copy_from_user(call, pair, argument, sizeof(pair)))
                {
                    return -14;
                }
                pair[1] = pair[0] * 3 + 1;
                return native_module_copy_to_user(call, argument, pair, sizeof(pair)) ? 0 : -14;
            }
            case double_value:
                return static_cast<i64>(argument * 2);
            case make_anon:
            {
                auto file = native_module_anon_file_create(module_context, anonymous, &token, 2, "[fixture]");
                if (!file)
                {
                    return -24;
                }
                auto fd = native_module_file_install(call, file.value(), (argument & 1) ? 0x080000U : 0U);
                if (!native_module_file_put(file.value()))
                {
                    return -22;
                }
                return fd ? static_cast<i64>(fd.value()) : -24;
            }
            case get_anon:
            {
                auto file = native_module_file_get(call, static_cast<i32>(argument), &anonymous);
                if (!file)
                {
                    return file.status().code() == StatusCode::invalid_argument ? -22 : -9;
                }
                const bool ours = *static_cast<const u32*>(file.value()->private_data) == anon_token;
                if (!native_module_file_put(file.value()))
                {
                    return -22;
                }
                return ours ? 1 : 0;
            }
            default:
                return -25;
        }
    }

    i64 read(ModuleFile& file, const ModuleCall& call, uptr buffer, usize size, u64&) override
    {
        if (!readable)
        {
            return -11;
        }
        const u8 byte = 0x5a;
        if (!size || !native_module_copy_to_user(call, buffer, &byte, 1))
        {
            return -14;
        }
        readable = false;
        static_cast<void>(file);
        return 1;
    }

    u32 poll(ModuleFile&, const ModuleCall*) override
    {
        ++polls;
        return (readable ? module_poll_in : 0U) | module_poll_out;
    }

    u32 opens{0}, releases{0}, polls{0};
    bool readable{false};
};

DeviceFile device_file;

// Row 15: a two-page buffer object mapped through an anonymous file.
class Buffer final : public ModuleFileOperations
{
public:
    void release(ModuleFile&) override
    {
    }

    i64 mmap(ModuleFile&, const ModuleCall&, const ModuleMapRequest& request, ModuleMapping& mapping) override
    {
        ++counts.mmaps;
        if (!(request.flags & 0x01U) || request.offset < buffer_offset
            || request.offset - buffer_offset >= buffer_pages * 4096ULL
            || request.length > buffer_pages * 4096ULL - (request.offset - buffer_offset))
        {
            ++counts.refused;
            return -22;
        }
        mapping.object = this;
        mapping.first_page = (request.offset - buffer_offset) / 4096;
        return 0;
    }

    i64 fault(ModuleFile&, void* object, u64 page, ModuleFault& answer) override
    {
        ++counts.faults;
        if (object != this || page >= buffer_pages || !pages.address)
        {
            return -14;
        }
        auto frame = native_module_page_of(pages.address + page * 4096);
        if (!frame)
        {
            return -14;
        }
        answer.frame = frame.value();
        answer.attribute = MappingAttribute::cached;
        return 0;
    }

    void map_open(ModuleFile&, void*) override
    {
        ++counts.opens;
    }

    void map_close(ModuleFile&, void*) override
    {
        ++counts.closes;
    }

    void fill(u8 pattern)
    {
        auto* bytes = reinterpret_cast<u8*>(pages.address);
        for (u32 page = 0; page < buffer_pages; ++page)
        {
            for (u32 offset = 0; offset < 4096; ++offset)
            {
                bytes[page * 4096 + offset] = static_cast<u8>(pattern + page);
            }
        }
    }

    memory::PhysicalFrame pages{};
    MapCounts counts{};
};

Buffer buffer;

class Device final : public FilesFixtureDevice
{
public:
    Status exercise(FilesReport& report) override
    {
        u32 refusals = 0;
        const auto refused = [&](Status status, StatusCode code)
        {
            if (!status && status.code() == code)
            {
                ++refusals;
            }
        };
        // Kernel-owned majors, an empty range.
        refused(
            native_module_register_chrdev(module_context, 240, 0, 1, "x", device_file, nullptr).status(),
            StatusCode::denied
        );
        refused(
            native_module_register_chrdev(module_context, 4, 0, 1, "x", device_file, nullptr).status(),
            StatusCode::denied
        );
        refused(
            native_module_register_chrdev(module_context, 226, 0, 0, "x", device_file, nullptr).status(),
            StatusCode::invalid_argument
        );
        // A dynamic major, given back.
        auto dynamic = native_module_register_chrdev(module_context, 0, 0, 1, "dynamic", device_file, nullptr);
        if (!dynamic)
        {
            return dynamic.status();
        }
        report.dynamic_major = native_module_chrdev_major(dynamic.value());
        if (auto status = native_module_unregister_chrdev(module_context, dynamic.value()); !status)
        {
            return status;
        }
        auto registered = native_module_register_chrdev(module_context, 226, 0, 256, "drm", device_file, this);
        if (!registered)
        {
            return registered.status();
        }
        region = registered.value();
        refused(
            native_module_register_chrdev(module_context, 226, 5, 1, "x", device_file, nullptr).status(),
            StatusCode::already_exists
        );
        if (auto status = native_module_chrdev_add_node(module_context, region, 0, "dri/card0", 0666); !status)
        {
            return status;
        }
        if (auto status = native_module_chrdev_add_node(module_context, region, render_minor, "dri/renderD128", 0666);
            !status)
        {
            return status;
        }
        refused(native_module_chrdev_add_node(module_context, region, 1, "dri//x", 0666), StatusCode::invalid_argument);
        refused(
            native_module_chrdev_add_node(module_context, region, 256, "dri/big", 0666),
            StatusCode::invalid_argument
        );
        refused(
            native_module_chrdev_add_node(module_context, region, 2, "dri/card0", 0666),
            StatusCode::already_exists
        );
        const ModuleSysfsDevice
            platform{ModuleBus::platform, "ok-fixture-gpu", "ok_fixture", 0x1af4, 0x1050, 0x1af4, 0x1100, 1, 0x030000};
        ModuleSysfsDevice bad = platform;
        bad.bus = ModuleBus::pci; // A platform name is no PCI slot name.
        refused(native_module_sysfs_device(module_context, region, bad), StatusCode::invalid_argument);
        if (auto status = native_module_sysfs_device(module_context, region, platform); !status)
        {
            return status;
        }
        refused(native_module_unregister_chrdev(module_context, nullptr), StatusCode::invalid_argument);
        // A kernel caller has no address space: every copy faults; get_user
        // checks size and alignment first.
        const ModuleCall kernel_call{nullptr, 0, 0, 0, 0, 0, 0, 0, 0};
        u32 value{};
        refused(native_module_get_user(kernel_call, 0x1001, &value, 4), StatusCode::invalid_argument);
        refused(native_module_copy_from_user(kernel_call, &value, 0x1000, 4), StatusCode::fault);
        refused(native_module_file_put(nullptr), StatusCode::invalid_argument);
        refused(
            native_module_anon_file_create(module_context, anonymous, nullptr, 2, "a-name-longer-than-thirty-one-bytes")
                .status(),
            StatusCode::invalid_argument
        );
        refused(native_module_file_install(kernel_call, nullptr, 0).status(), StatusCode::invalid_argument);
        report.refusals = refusals;
        return Status::success();
    }

    FilesCounts counts() const override
    {
        return {device_file.opens, device_file.releases, anonymous.releases, device_file.polls};
    }

    Result<ModuleFile*> make_anon() override
    {
        return native_module_anon_file_create(module_context, anonymous, &token, 2, "[fixture-kept]");
    }

    Status drop_anon(ModuleFile* file) override
    {
        return native_module_file_put(file);
    }

    void fill(ModuleFile* file) override
    {
        device_file.readable = true;
        native_module_file_wake(file);
    }

    Result<ModuleFile*> make_buffer(u8 pattern) override
    {
        if (!buffer.pages.address)
        {
            auto run = native_module_allocate_pages(module_context, 1);
            if (!run)
            {
                return run.status();
            }
            buffer.pages = run.value();
        }
        buffer.fill(pattern);
        return native_module_anon_file_create(module_context, buffer, &buffer, 2, "[fixture-buffer]");
    }

    u8 buffer_byte(u32 page, u32 offset) const override
    {
        return reinterpret_cast<const u8*>(buffer.pages.address)[page * 4096 + offset];
    }

    Status move_buffer(u8 pattern) override
    {
        if (auto status = native_module_unmap_mapping_range(module_context, &buffer, 0, 0); !status)
        {
            return status;
        }
        buffer.fill(pattern);
        return Status::success();
    }

    MapCounts map_counts() const override
    {
        return buffer.counts;
    }

    Status drop_buffer() override
    {
        if (!buffer.pages.address)
        {
            return Status::success();
        }
        if (buffer.counts.closes != buffer.counts.mmaps - buffer.counts.refused + buffer.counts.opens)
        {
            return Status::busy("the buffer is still mapped");
        }
        const auto status = native_module_put_pages(buffer.pages);
        buffer.pages = {};
        return status;
    }

    Status arm_done(u64 delay_ms) override
    {
        if (auto status = stop_done(); !status)
        {
            return status;
        }
        completer_delay_ms = delay_ms;
        auto task = native_module_task_create(
            module_context,
            [](void*)
            {
                static_cast<void>(native_module_msleep(completer_delay_ms));
                native_module_complete(done);
                return 0;
            },
            nullptr,
            "fixture-done"
        );
        if (!task)
        {
            return task.status();
        }
        completer = task.value();
        return native_module_task_wake(completer);
    }

    u32 interrupted_waits() const override
    {
        return ::interrupted_waits;
    }

    Status stop_done() override
    {
        if (!completer)
        {
            return Status::success();
        }
        auto stopped = native_module_task_stop(module_context, completer);
        completer = nullptr;
        return stopped ? Status::success() : stopped.status();
    }

    Status teardown() override
    {
        if (!region)
        {
            return Status::success();
        }
        if (auto status = native_module_unregister_chrdev(module_context, region); !status)
        {
            return status;
        }
        region = nullptr;
        return Status::success();
    }
};

Device device;

Status init(NativeModuleContext& context)
{
    module_context = context;
    return native_module_publish_device(
        context,
        ModuleDeviceClass::generic,
        device_name,
        interface_name,
        static_cast<FilesFixtureDevice*>(&device)
    );
}

Status exit(NativeModuleContext& context)
{
    if (auto status = native_module_withdraw_device(context, device_name); !status)
    {
        return status;
    }
    return device.teardown();
}
} // namespace

OK_NATIVE_MODULE("ok-fixture-files", "1", init, exit);
