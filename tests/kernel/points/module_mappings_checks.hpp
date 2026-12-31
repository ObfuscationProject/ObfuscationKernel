#pragma once

#include "../modules/mappings_fixture.hpp"
#include "module_loader_checks.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/kernel_mappings.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/module_loader.hpp"

// The mappings fixture module for this profile (tests/kernel/modules/mappings.cpp).
extern "C" const std::byte ok_module_fixture_mappings_begin[], ok_module_fixture_mappings_end[];

namespace ok::test
{
// Frees retired window pages, waiting for other CPUs (src/core/module_services.cpp).
Status module_mappings_purge();

#if defined(OK_KERNEL_FREESTANDING)
namespace module_mappings_check
{
using namespace mappings_fixture;
using Attribute = memory::MappingAttribute;
using Traits = arch::KernelMappingTraits<arch::configured_architecture()>;

// A device register of this profile's QEMU board, and the kernel's own
// (identity or fixed-window) address for it.
struct BoardRegister
{
    MmioProbe probe{};
    uptr direct{0};
};

[[nodiscard]] inline BoardRegister board_register()
{
    using arch::Architecture;
    constexpr auto a = arch::configured_architecture();
    if constexpr (a == Architecture::x86_64 || a == Architecture::i386)
    {
        return {{0xfee00030, 4, false, 0}, arch::pc_device_offset + 0xfee00030}; // Local APIC version.
    }
    else if constexpr (a == Architecture::aarch64 || a == Architecture::arm32)
    {
        return {{0x0a000000, 4, false, 0x74726976}, 0x0a000000}; // virtio-mmio magic "virt".
    }
    else if constexpr (a == Architecture::rv64 || a == Architecture::rv32)
    {
        return {{0x10001000, 4, false, 0x74726976}, 0x10001000};
    }
    else if constexpr (a == Architecture::loongarch64)
    {
        return {{0x1fe001e7, 1, true, 0}, 0x1fe001e7}; // 16550 scratch register.
    }
    else if constexpr (a == Architecture::mips)
    {
        return {{0x180003ff, 1, true, 0}, 0xb80003ff}; // COM1 SCR through KSEG1.
    }
    else if constexpr (a == Architecture::mips64)
    {
        return {{0x180003ff, 1, true, 0}, static_cast<uptr>(0xffffffffb80003ffULL)};
    }
    else
    {
        return {{0xfe0004507ULL, 1, true, 0}, 0xe0004507}; // e500 DUART 0 SCR (CCSR TLB1 entry).
    }
}

[[nodiscard]] inline std::string_view attribute_name(Attribute attribute)
{
    return attribute == Attribute::cached ? "cached" : attribute == Attribute::write_combining ? "wc" : "uncached";
}

// Window profiles: every page of `mapping` holds `physical + i` pages with
// `attribute`, and (with `present` false) none does.
[[nodiscard]] inline bool window_holds(
    [[maybe_unused]] const KernelMapping& mapping,
    [[maybe_unused]] u64 physical,
    [[maybe_unused]] usize pages,
    [[maybe_unused]] Attribute attribute
)
{
    if constexpr (!Traits::window)
    {
        return true;
    }
    else
    {
        const uptr base = mapping.address & ~uptr{memory::kernel_mapping_page - 1};
        if (base < Traits::window_base || base >= Traits::window_base + Traits::window_pages * 4096)
        {
            return false;
        }
        for (usize i = 0; i < pages; ++i)
        {
            auto entry = arch::KernelMappingOps::lookup(base + i * memory::kernel_mapping_page);
            if (!entry || entry.value().physical != physical + i * memory::kernel_mapping_page
                || entry.value().attribute != attribute)
            {
                return false;
            }
        }
        return true;
    }
}

[[nodiscard]] inline bool window_cleared([[maybe_unused]] const KernelMapping& mapping, [[maybe_unused]] usize pages)
{
    if constexpr (!Traits::window)
    {
        return true;
    }
    else
    {
        const uptr base = mapping.address & ~uptr{memory::kernel_mapping_page - 1};
        for (usize i = 0; i < pages + 1; ++i)
        {
            auto entry = arch::KernelMappingOps::lookup(base + i * memory::kernel_mapping_page);
            if (entry || entry.status().code() != StatusCode::not_found)
            {
                return false;
            }
        }
        return true;
    }
}
} // namespace module_mappings_check
#endif

// The kernel mapping exports of GPU plan K1 row 3 called from a real module
// image in this guest: vmap of a scattered page array (window profiles), of
// a contiguous run in all three attributes, and ioremap/ioremap_wc of a
// board register. The kernel checks the window entries (physical page,
// attribute, global) behind every kept mapping, that unmap cleared them and
// the window is empty after the purge, the direct aliases on the other
// profiles, and that every frame returns. scope=hardware: QEMU executes the
// module code and translates through the entries.
inline Status check_native_module_mappings([[maybe_unused]] Kernel& kernel)
{
#if !defined(OK_KERNEL_FREESTANDING)
    // Hosted kernel models (the native_pty harness compiles the test points)
    // have no mapping backend and load no module.
    return Status::unsupported("hosted kernel models map nothing");
#else
    using namespace module_mappings_check;
    using module_loader_check::emit;
    using module_loader_check::emit_number;
    auto& loader = native_module_loader();
    auto& mappings = loader.kernel_mappings();
    auto& frames = kernel.memory().frames();
    if (!loader.bound() || !mappings.bound())
    {
        return Status::not_initialized("module mappings are not bound");
    }
    const auto image = module_loader_check::image(ok_module_fixture_mappings_begin, ok_module_fixture_mappings_end);
    if (image.size() < 64)
    {
        return Status::not_found("mappings fixture module image is not embedded");
    }
    auto& objects = kernel.memory().objects();
    const usize free_before = frames.free_frames() + objects.page_account().used();
    const auto window_before = mappings.state();

    auto loaded = loader.load(image);
    if (!loaded)
    {
        return loaded.status();
    }
    auto reference = loader.acquire_device(ModuleDeviceClass::generic, device_name, interface_name);
    if (!reference)
    {
        return reference.status();
    }
    auto* device = static_cast<MappingsFixtureDevice*>(reference.value().object);

    VmapReport vmap{};
    if (auto status = device->exercise_vmap(vmap); !status)
    {
        return status;
    }
    const usize vmap_refusals = Traits::window ? 9 : 10;
    if (vmap.maps != (Traits::window ? 5u : 4u) || vmap.refusals != vmap_refusals
        || vmap.discontiguous_mapped != Traits::window)
    {
        return Status::fault("module vmap results or refusals are wrong");
    }
    using Kind = memory::MappingKind;
    const Attribute run_attributes[3] = {
        Traits::grant(Attribute::cached, Kind::pages),
        Traits::grant(Attribute::write_combining, Kind::pages),
        Traits::grant(Attribute::uncached, Kind::pages)
    };
    const KernelMapping* run_mappings[3] = {&vmap.contiguous, &vmap.write_combining, &vmap.uncached};
    for (usize i = 0; i < 3; ++i)
    {
        if (run_mappings[i]->granted != run_attributes[i])
        {
            return Status::fault("module vmap granted an attribute the profile table does not give");
        }
        if constexpr (Traits::window)
        {
            if (!window_holds(*run_mappings[i], vmap.run_physical, 2, run_attributes[i]))
            {
                return Status::fault("window entries of a contiguous vmap are wrong");
            }
        }
        else
        {
            // The profile's direct alias of the run.
            auto expected = arch::KernelMappingOps::direct(vmap.run_physical, 2, run_attributes[i], Kind::pages);
            if (!expected || run_mappings[i]->address != expected.value())
            {
                return Status::fault("a direct vmap is not the profile's alias of the run");
            }
        }
    }
    if constexpr (Traits::window)
    {
        KernelMapping first = vmap.scattered, second = vmap.scattered;
        second.address += memory::kernel_mapping_page;
        if (!window_holds(first, vmap.scattered_physical[0], 1, Attribute::cached)
            || !window_holds(second, vmap.scattered_physical[1], 1, Attribute::cached))
        {
            return Status::fault("window entries of the scattered vmap are wrong");
        }
    }

    const auto board = board_register();
    auto probe = board.probe;
    if (!probe.scratch && probe.expected == 0)
    {
        probe.expected = *reinterpret_cast<const volatile u32*>(board.direct);
    }
    else if (!probe.scratch && *reinterpret_cast<const volatile u32*>(board.direct) != probe.expected)
    {
        return Status::fault("the board register does not hold its known value");
    }
    const u8 scratch_before = probe.scratch ? *reinterpret_cast<const volatile u8*>(board.direct) : 0;
    IoremapReport io{};
    if (auto status = device->exercise_ioremap(probe, io); !status)
    {
        return status;
    }
    if (io.maps != 3 || io.refusals != 5)
    {
        return Status::fault("module ioremap results or refusals are wrong");
    }
    if (probe.scratch)
    {
        if (*reinterpret_cast<const volatile u8*>(board.direct) != io.scratch_written)
        {
            return Status::fault("the kernel does not read what the module wrote through ioremap");
        }
        *reinterpret_cast<volatile u8*>(board.direct) = scratch_before;
    }
    const auto device_uncached = Traits::grant(Attribute::uncached, Kind::device);
    const auto device_wc = Traits::grant(Attribute::write_combining, Kind::device);
    if (io.uncached.granted != device_uncached || io.write_combining.granted != device_wc)
    {
        return Status::fault("module ioremap granted an attribute the profile table does not give");
    }
    const u64 register_page = probe.physical & ~u64{memory::kernel_mapping_page - 1};
    if constexpr (Traits::window)
    {
        if (!window_holds(io.uncached, register_page, 1, device_uncached)
            || !window_holds(io.write_combining, register_page, 1, device_wc))
        {
            return Status::fault("window entries of an ioremap are wrong");
        }
    }
    else
    {
        auto expected = arch::KernelMappingOps::direct(register_page, 1, device_uncached, Kind::device);
        if (!expected || io.uncached.address != expected.value() + (probe.physical - register_page))
        {
            return Status::fault("a direct ioremap is not the profile's alias of the register");
        }
    }
    auto info = loader.info(module_name);
    if (!info || info.value().mappings.mappings != (Traits::window ? 6u : 5u))
    {
        return Status::fault("the loader does not report the module's live mappings");
    }

#if defined(__x86_64__)
    if (arch::read_kernel_mapping_pat() != arch::kernel_mapping_pat)
    {
        return Status::fault("IA32_PAT does not hold the write-combining entry");
    }
#endif

    if (auto status = device->release(); !status)
    {
        return status;
    }
    if (auto status = module_mappings_purge(); !status)
    {
        return status;
    }
    const KernelMapping kept[5] =
        {vmap.contiguous, vmap.write_combining, vmap.uncached, io.uncached, io.write_combining};
    for (const auto& mapping : kept)
    {
        if (!window_cleared(mapping, mapping.kind == Kind::pages ? 2 : 1))
        {
            return Status::fault("an unmapped window page still translates");
        }
    }
    if (Traits::window && !window_cleared(vmap.scattered, 2))
    {
        return Status::fault("the unmapped scattered vmap still translates");
    }
    const auto window_after = mappings.state();
    if (window_after.live != window_before.live || window_after.retiring != 0
        || window_after.used_pages != window_before.used_pages || window_after.prepared != Traits::window
        || (Traits::window && window_after.shootdowns == window_before.shootdowns))
    {
        return Status::fault("the kernel mapping window did not return to empty");
    }
    if (auto status = loader.release_device(reference.value()); !status)
    {
        return status;
    }
    if (auto status = loader.unload(module_name); !status)
    {
        return status;
    }
    if (frames.free_frames() + objects.page_account().used() != free_before || loader.info(module_name))
    {
        return Status::fault("module mappings did not return every frame");
    }

    emit("OK_MODULE_MAPPINGS scope=hardware arch=");
    emit(arch::to_string(kernel.arch().architecture()));
    emit(" translation=");
    emit(Traits::window ? "window" : "direct");
    emit(" vmap=pass vmaps=");
    emit_number(vmap.maps);
    emit(" discontiguous=");
    emit(Traits::window ? "mapped" : "refused");
    emit(" ioremap=pass ioremaps=");
    emit_number(io.maps);
    emit(" wc=");
    emit(attribute_name(device_wc));
    emit(" uc=");
    emit(attribute_name(device_uncached));
    emit(" vmap_wc=");
    emit(attribute_name(run_attributes[1]));
    emit(" shootdown=");
    emit(Traits::ipi_shootdown ? "ipi" : Traits::aarch64 ? "broadcast" : Traits::window ? "local" : "none");
#if defined(__x86_64__)
    emit(" pat=wc");
#endif
    emit(" window_pages=");
    emit_number(window_after.window.pages);
    emit(" refusals=");
    emit_number(vmap.refusals + io.refusals);
    emit(" unmapped=cleared frames=balanced\n");
    return Status::success();
#endif
}

} // namespace ok::test
