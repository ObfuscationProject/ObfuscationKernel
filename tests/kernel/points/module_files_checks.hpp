#pragma once

#include "../modules/files_fixture.hpp"
#include "module_loader_checks.hpp"
#include "ok/arch/arch.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/fs/sysfs.hpp"

// The files fixture module for this profile (tests/kernel/modules/files.cpp).
extern "C" const std::byte ok_module_fixture_files_begin[], ok_module_fixture_files_end[];

namespace ok::test
{

// The module file exports of GPU plan K2 (rows 12, 13, 14 and 16) called from
// a real module image in this guest (docs/modules/module-files.md). The
// module registers the DRM major with dri/card0 and dri/renderD128; the
// kernel finds the nodes in a device filesystem, opens files through the
// table into a test process's descriptions, calls ioctl, read and poll,
// closes them through the scheduler (the module's release runs once per
// file), installs anonymous files into the POSIX descriptor table and gets
// them back, duplicates and closes them, reads the sysfs device nodes, and
// checks the refusals, the unload holds and that every frame returns.
// scope=hardware: no user process runs; user copies with a real address
// space are the ObfuscationOS userland gate's.
inline Status check_native_module_files(Kernel& kernel)
{
    using namespace files_fixture;
    using module_loader_check::emit;
    using module_loader_check::emit_number;
    auto& loader = native_module_loader();
    auto& table = fs::kernel_module_files;
    auto& scheduler = kernel.scheduler();
    auto& posix = kernel.posix();
    auto& frames = kernel.memory().frames();
    if (!loader.bound())
    {
        return Status::not_initialized("module loader is not bound");
    }
    const auto image = module_loader_check::image(ok_module_fixture_files_begin, ok_module_fixture_files_end);
    if (image.size() < 64)
    {
        return Status::not_found("files fixture module image is not embedded");
    }
    auto& objects = kernel.memory().objects();
    const usize free_before = frames.free_frames() + objects.page_account().used();
    const auto before = table.statistics();
    const usize descriptions_before = scheduler.open_description_count();
    const auto violations = []
    {
        u64 total = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            total += smp::lock_violation_count(cpu);
        }
        return total;
    };
    const u64 violations_before = violations();

    auto loaded = loader.load(image);
    if (!loaded)
    {
        return loaded.status();
    }
    const auto slot = static_cast<u16>(loaded.value().slot);
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return reference.status();
    }
    auto* device = static_cast<FilesFixtureDevice*>(reference.value().object);
    FilesReport report{};
    if (auto status = device->exercise(report); !status)
    {
        return status;
    }
    if (report.refusals != 14 || report.dynamic_major != 254)
    {
        return Status::fault("module file refusals or the dynamic major are wrong");
    }

    // Row 12: the nodes in a device filesystem, 226:0 and 226:128.
    static fs::DeviceFileSystem devfs;
    auto* dri = devfs.root().lookup("dri");
    auto* render = dri ? dri->lookup("renderD128") : nullptr;
    auto* card = dri ? dri->lookup("card0") : nullptr;
    if (!render || !card || render->metadata().attributes.special != fs::FilesystemDevice{226, render_minor}
        || card->metadata().attributes.special != fs::FilesystemDevice{226, 0} || !render->module_device()
        || render->metadata().type != fs::NodeType::device)
    {
        return Status::fault("module device nodes are wrong");
    }
    auto made = scheduler.create_process("module-files-check", {});
    if (!made)
    {
        return made.status();
    }
    const auto pid = made.value();
    const ModuleCall call{nullptr, static_cast<u32>(pid), 0, 0, 0, 0, 0, 0, 0};
    auto opened = table.open_node(render->module_device().node, 2, call);
    if (!opened)
    {
        return opened.status();
    }
    // The description owns the open's reference from here on.
    auto id = scheduler.allocate_description(
        sched::OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = true,
            .flags = 2,
            .module_file = opened.value()
        }
    );
    if (!id)
    {
        return id.status();
    }
    auto* process = scheduler.find(pid);
    i32 fd = 3;
    while (process->resources().files.contains(fd))
    {
        ++fd;
    }
    if (auto status = scheduler.install_descriptor(process->resources(), fd, id.value()); !status)
    {
        return status;
    }
    auto file = table.acquire(opened.value());
    if (!file || file.value()->major != 226 || file.value()->minor != render_minor
        || file.value()->driver_data != device)
    {
        return Status::fault("module file fields are wrong");
    }
    auto& operations = *file.value()->operations;
    u64 position = 0;
    const bool ioctl_ok = operations.ioctl(*file.value(), call, double_value, 21) == 42
                          && operations.ioctl(*file.value(), call, echo, 0x1000) == -14
                          && operations.ioctl(*file.value(), call, 0x1234, 0) == -25;
    const bool read_ok = operations.read(*file.value(), call, 0x1000, 1, position) == -11;
    const bool idle_poll = (operations.poll(*file.value(), nullptr) & module_poll_in) == 0;
    device->fill(file.value()); // The wake goes to the file's (empty) channel.
    const bool ready_poll = (operations.poll(*file.value(), nullptr) & module_poll_in) != 0;
    if (auto status = table.put(file.value()); !status)
    {
        return status;
    }
    if (!ioctl_ok || !read_ok || !idle_poll || !ready_poll)
    {
        return Status::fault("module file ioctl, read or poll results are wrong");
    }
    // An unload is refused while the file lives.
    if (table.begin_unload(slot).code() != StatusCode::busy)
    {
        return Status::fault("module unload was not held by an open file");
    }
    if (auto status = scheduler.close_descriptor(process->resources(), fd); !status)
    {
        return status;
    }
    if (device->counts().opens != 1 || device->counts().releases != 1)
    {
        return Status::fault("module file was not released once at its last close");
    }

    // Row 14: anonymous files through the POSIX descriptor table.
    auto second = table.open_node(card->module_device().node, 2, call);
    if (!second)
    {
        return second.status();
    }
    auto card_file = table.acquire(second.value());
    if (!card_file)
    {
        return card_file.status();
    }
    const ModuleCall own{nullptr, static_cast<u32>(posix.getpid()), 0, 0, 0, 0, 0, 0, 0};
    const auto anon_fd = card_file.value()->operations->ioctl(*card_file.value(), own, make_anon, 1);
    bool anon_ok = anon_fd >= 0;
    i64 got = 0, other_kind = 0, closed_get = 0;
    if (anon_ok)
    {
        got = card_file.value()->operations->ioctl(*card_file.value(), own, get_anon, static_cast<uptr>(anon_fd));
        auto duplicate = posix.duplicate(static_cast<i32>(anon_fd));
        anon_ok = duplicate.ok() && posix.close(static_cast<i32>(anon_fd)).ok() && device->counts().anon_releases == 0;
        if (duplicate)
        {
            closed_get =
                card_file.value()->operations->ioctl(*card_file.value(), own, get_anon, static_cast<uptr>(anon_fd));
            anon_ok = anon_ok && posix.close(duplicate.value()).ok() && device->counts().anon_releases == 1;
        }
    }
    // A module-held anonymous file: kernel references outlive the module's.
    auto kept = device->make_anon();
    bool kept_ok = kept.ok();
    if (kept)
    {
        kept_ok = table.reference(kept.value()).ok() && device->drop_anon(kept.value()).ok()
                  && device->counts().anon_releases == 1 && table.put(kept.value()).ok()
                  && device->counts().anon_releases == 2;
    }
    other_kind = card_file.value()->operations->ioctl(*card_file.value(), own, get_anon, 0);
    static_cast<void>(table.put(card_file.value()));
    static_cast<void>(table.put(second.value()));
    if (!anon_ok || got != 1 || closed_get != -9 || !kept_ok || other_kind == 1 || device->counts().releases != 2)
    {
        return Status::fault("anonymous module files are wrong");
    }

    // Row 16: the sysfs device part.
    static fs::CpuSysFileSystem sysfs;
    bool sysfs_ok = false;
    {
        auto* dev = sysfs.root().lookup("dev");
        auto* chr = dev ? dev->lookup("char") : nullptr;
        auto* link = chr ? chr->lookup("226:128") : nullptr;
        sysfs_ok = link && link->metadata().type == fs::NodeType::symlink;
    }

    if (auto status = device->teardown(); !status)
    {
        return status;
    }
    if (devfs.root().lookup("dri") || table.regions_of(slot) || table.files_of(slot))
    {
        return Status::fault("the module left a node, region or file");
    }
    if (auto killed = scheduler.kill_process(pid); !killed)
    {
        return killed;
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return status;
    }
    const auto after = table.statistics();
    if (frames.free_frames() + objects.page_account().used() != free_before || loader.info(module_name)
        || after.files != before.files || after.regions != before.regions || after.nodes != before.nodes
        || scheduler.open_description_count() != descriptions_before)
    {
        return Status::fault("module files did not return every frame, file or description");
    }

    emit("OK_MODULE_FILES scope=hardware arch=");
    emit(arch::to_string(kernel.arch().architecture()));
    emit(
        " chrdev=pass nodes=pass open=pass ioctl=pass read=pass poll=pass release=pass unload_hold=pass anon=pass"
        " fget=pass dup=pass sysfs="
    );
    emit(sysfs_ok ? "pass" : "fail");
    emit(" dynamic_major=");
    emit_number(report.dynamic_major);
    emit(" refusals=");
    emit_number(report.refusals);
    emit(" lock_violations=");
    emit_number(violations() - violations_before);
    emit(" frames=balanced\n");
    return Status::success();
}

} // namespace ok::test
