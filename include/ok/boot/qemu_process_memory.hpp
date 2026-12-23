#pragma once
#include "ok/boot/qemu_runtime_frames.hpp"

namespace ok::boot
{
// Every preserved profile now has an admitted QEMU firmware/board contract.
template <arch::Architecture A>
inline constexpr bool qemu_firmware_process_pool = true;

// Supervisor address of a physical byte while entry translations are live:
// identity, except the MIPS KSEG0 window.
template <arch::Architecture A>
inline constexpr uptr qemu_entry_direct_offset = A == arch::Architecture::mips || A == arch::Architecture::mips64
                                                     ? static_cast<uptr>(static_cast<__INTPTR_TYPE__>(-2147483648LL))
                                                     : 0;

// Physical bytes the entry state reaches: [first, last).
struct EntryWindow
{
    u64 first{0};
    u64 last{0};
};

template <arch::Architecture A>
[[nodiscard]] constexpr EntryWindow qemu_entry_window(u64 epapr_end)
{
    using enum arch::Architecture;
    if constexpr (A == i386)
    {
        return {0, 0x100000000ULL};
    }
    else if constexpr (A == x86_64)
    {
        return {0, 0x40000000};
    }
    else if constexpr (A == aarch64 || A == arm32)
    {
        return {0x40000000, 0x60000000};
    }
    // M-mode is untranslated. QEMU puts the device tree at the end of RAM, or
    // of the first 3 GiB, so it moves up with the machine's memory size.
    else if constexpr (A == rv32)
    {
        return {0x80000000, 0x100000000ULL};
    }
    else if constexpr (A == rv64)
    {
        return {0x80000000, u64{1} << 56};
    }
    else if constexpr (A == ppc)
    {
        return {0, epapr_end};
    }
    // LoongArch boot tables live in low RAM; direct-address mode reaches it.
    else if constexpr (A == loongarch64)
    {
        return {0, 0x10000000};
    }
    else
    {
        return {0, malta_kseg_size};
    }
}

// This is the existing QEMU boot recipe's entry mapping authority. It must be
// used before debug tests or native initialization replace entry translations.
template <arch::Architecture A>
struct QemuProcessMemoryReader
{
    u64 epapr_end{};

    Result<std::span<const std::byte>> read_physical(u64 address, usize bytes)
    {
        if constexpr (A == arch::Architecture::arm32)
        {
            if (!valid_arm32_entry(arm32_entry_state()))
            {
                return Status::fault("ARM loader state is not qualified for physical access");
            }
        }
        const auto [first, last] = qemu_entry_window<A>(epapr_end);
        constexpr uptr offset = qemu_entry_direct_offset<A>;
        if (!bytes || address < first || address >= last || u64(bytes) > last - address || address > ~uptr{0} - offset
            || u64(bytes - 1) > ~uptr{0} - offset - address)
        {
            return Status::fault("firmware source outside QEMU entry mapping");
        }
        return std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(static_cast<uptr>(address) + offset),
            bytes
        };
    }
};

template <arch::Architecture A>
constexpr BootProtocol qemu_process_boot_protocol()
{
    if constexpr (A == arch::Architecture::i386 || A == arch::Architecture::x86_64)
    {
        return BootProtocol::bios_e820;
    }
    if constexpr (A == arch::Architecture::arm32)
    {
        return BootProtocol::arm32_linux_image;
    }
    if constexpr (A == arch::Architecture::aarch64)
    {
        return BootProtocol::aarch64_linux_image;
    }
    if constexpr (A == arch::Architecture::rv32 || A == arch::Architecture::rv64)
    {
        return BootProtocol::riscv_fdt;
    }
    if constexpr (A == arch::Architecture::ppc)
    {
        return BootProtocol::epapr;
    }
    if constexpr (A == arch::Architecture::loongarch64)
    {
        return BootProtocol::loongarch64_efi_fdt;
    }
    if constexpr (A == arch::Architecture::mips || A == arch::Architecture::mips64)
    {
        return BootProtocol::malta_prom;
    }
    return BootProtocol::unknown;
}
} // namespace ok::boot
