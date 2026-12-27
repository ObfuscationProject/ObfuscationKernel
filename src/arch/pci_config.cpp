#include "pci_config_port.hpp"

#include <bit>

namespace ok::arch
{
namespace
{
#if defined(OK_KERNEL_FREESTANDING) && (defined(__x86_64__) || defined(__i386__))
struct Ports
{
    static u32 read(u32 address)
    {
        u32 value;
        asm volatile("outl %0, %1" : : "a"(address), "Nd"(u16{0xcf8}) : "memory");
        asm volatile("inl %1, %0" : "=a"(value) : "Nd"(u16{0xcfc}) : "memory");
        return value;
    }

    static void write(u32 address, u32 value)
    {
        asm volatile("outl %0, %1" : : "a"(address), "Nd"(u16{0xcf8}) : "memory");
        asm volatile("outl %0, %1" : : "a"(value), "Nd"(u16{0xcfc}) : "memory");
    }
};
#elif defined(OK_KERNEL_FREESTANDING) && defined(__loongarch__)
struct Ports
{
    static volatile u32& ecam(u32 address)
    {
        return *reinterpret_cast<volatile u32*>(uptr{0x20000000} + ((address & 0xff00) << 4) + (address & 0xfc));
    }

    static u32 read(u32 address)
    {
        const u32 value = ecam(address);
        asm volatile("dbar 0" : : : "memory");
        return value;
    }

    static void write(u32 address, u32 value)
    {
        asm volatile("dbar 0" : : : "memory");
        ecam(address) = value;
        asm volatile("dbar 0" : : : "memory");
    }
};
#elif defined(OK_KERNEL_FREESTANDING) && (defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
struct Ports
{
#if defined(__mips__)
    // Malta: a little-endian address word; the bridge swaps the data.
    static constexpr bool swap_address = std::endian::native == std::endian::big;
    static constexpr bool swap_data = false;
    static constexpr i32 pair = static_cast<i32>(0xbbe00cf8u);
#else
    // e500: a big-endian address word and little-endian data.
    static constexpr bool swap_address = false;
    static constexpr bool swap_data = true;
    static constexpr u32 pair = 0xe0008000u;
#endif

    static volatile u32& at(uptr offset)
    {
        return *reinterpret_cast<volatile u32*>(static_cast<uptr>(pair) + offset);
    }

    static void select(u32 address)
    {
        at(0) = swap_address ? __builtin_bswap32(address) : address;
        asm volatile("sync" : : : "memory");
    }

    static u32 read(u32 address)
    {
        select(address);
        const u32 value = at(4);
        asm volatile("sync" : : : "memory");
        return swap_data ? __builtin_bswap32(value) : value;
    }

    static void write(u32 address, u32 value)
    {
        select(address);
        at(4) = swap_data ? __builtin_bswap32(value) : value;
        asm volatile("sync" : : : "memory");
    }
};
#else
struct Ports
{
    static u32 read(u32)
    {
        return ~u32{0};
    }

    static void write(u32, u32)
    {
    }
};
#endif

constinit detail::PciConfigPort<Ports> port{};
} // namespace

u32 pci_config_read(PciFunction function, u16 offset)
{
    return port.read(function, offset);
}

void pci_config_write(PciFunction function, u16 offset, u32 value)
{
    port.write(function, offset, value);
}

void pci_config_update(PciFunction function, u16 offset, u32 clear, u32 set)
{
    port.update(function, offset, clear, set);
}
} // namespace ok::arch
