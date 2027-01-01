#include "../boot/pci.hpp"
#include "../driver/pci_internal.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/dma.hpp"
#include "pci_config_port.hpp"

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
#elif defined(OK_KERNEL_FREESTANDING) && (defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
struct MmioPair
{
#if defined(__mips__)
    static constexpr bool swap_data = false;
    static constexpr i32 pair = static_cast<i32>(0xbbe00cf8u);
#else
    // e500: a big-endian address word and little-endian data.
    static constexpr bool swap_data = true;
    static constexpr u32 pair = 0xe0008000u;
#endif

    static volatile u32& at(uptr offset)
    {
        return *reinterpret_cast<volatile u32*>(static_cast<uptr>(pair) + offset);
    }

    static void select(u32 address)
    {
        at(0) = address;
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
#if defined(__mips__)
using Ports = detail::MaltaPciPorts<MmioPair>;
#else
using Ports = MmioPair;
#endif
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

#if defined(OK_KERNEL_FREESTANDING) && defined(__arm__)
// Cortex-A15 can have the virt ECAM above 4 GiB. Borrow an LPAE root
// for one cycle under the IRQ-masking configuration lock. Keep the RAM
// identity mapping and its shareability across the translation change.
u32 high_cycle(u64 pa, u32* write)
{
    alignas(4096) static u64 root[4]{};
#if defined(OK_ARCH_SMP_START)
    root[1] = 0x40000705;
#else
    root[1] = 0x40000405;
#endif
    root[2] = (pa & ~u64{0x3fffffff}) | 0x401;
    const uptr address = 0x80000000u | (static_cast<uptr>(pa) & 0x3fffffff);
    u32 control, ttbcr, low, high, mair;
    asm volatile("mrc p15,0,%0,c1,c0,0\n mrc p15,0,%1,c2,c0,2\n mrrc p15,0,%2,%3,c2\n mrc p15,0,%4,c10,c2,0"
                 : "=r"(control), "=r"(ttbcr), "=r"(low), "=r"(high), "=r"(mair)::"memory");
#if defined(OK_ARCH_SMP_START)
    // Change the descriptor format only with translation disabled.
    const u32 disabled = control & ~1u;
    asm volatile("dsb sy; mcr p15,0,%0,c1,c0,0; isb" : : "r"(disabled) : "memory");
#else
    if (control & 1)
    {
        return ~u32{0};
    }
    const u32 disabled = control;
#endif
    const u32 zero = 0;
    asm volatile("dsb sy\n mcr p15,0,%0,c2,c0,2\n isb\n mcrr p15,0,%1,%2,c2\n mcr p15,0,%3,c10,c2,0\n"
                 "mcr p15,0,%2,c8,c7,0\n dsb sy\n isb\n mcr p15,0,%4,c1,c0,0\n isb" ::"r"(1u << 31),
                 "r"(root),
                 "r"(zero),
                 "r"(0x4400u),
                 "r"(control | 1u)
                 : "memory");
    auto& reg = *reinterpret_cast<volatile u32*>(address);
    u32 result = 0;
    if (write)
    {
        reg = *write;
    }
    else
    {
        result = reg;
    }
    asm volatile("dsb sy\n mcr p15,0,%0,c1,c0,0\n isb\n mcrr p15,0,%1,%2,c2\n mcr p15,0,%3,c10,c2,0\n"
                 "mcr p15,0,%4,c2,c0,2\n isb\n mcr p15,0,%5,c8,c7,0\n dsb sy\n isb" ::"r"(disabled),
                 "r"(low),
                 "r"(high),
                 "r"(mair),
                 "r"(ttbcr),
                 "r"(zero)
                 : "memory");
#if defined(OK_ARCH_SMP_START)
    asm volatile("mcr p15,0,%0,c1,c0,0; isb" : : "r"(control) : "memory");
#endif
    return result;
}
#endif

struct Config
{
    static const boot::PciHost* host(PciFunction f)
    {
        return boot::pci_hosts.find(f.segment, f.bus);
    }

    static bool valid(PciFunction f, u16 offset)
    {
        if (const auto* h = host(f); h && h->ecam)
        {
            return offset < 4096;
        }
#if defined(OK_KERNEL_FREESTANDING)                                                                                    \
    && (defined(__arm__) || defined(__aarch64__) || defined(__riscv) || defined(__loongarch__))
        return false;
#else
        return !f.segment && offset < 256;
#endif
    }

    static u32 cycle(PciFunction f, u16 offset, u32* write)
    {
#if defined(OK_KERNEL_FREESTANDING)
        if (const auto* h = host(f); h && h->ecam)
        {
            const u64 pa = h->register_address(f.bus, f.slot, f.function, offset);
            uptr va = static_cast<uptr>(pa);
#if defined(__i386__) || defined(__x86_64__)
            // A shared supervisor PDE. Every CPU invalidates its own alias
            // on every selection, under the configuration lock.
            uptr cr0, cr3;
            asm volatile("mov %%cr0,%0; mov %%cr3,%1" : "=r"(cr0), "=r"(cr3));
            if (cr0 & (1u << 31))
            {
#if defined(__x86_64__)
                cr3 = direct_pointer<const u64>(cr3 & ~uptr{4095})[x86::kernel_slot] & 0x000ffffffffff000ULL;
#endif
                auto* pdpt = direct_pointer<const u64>(cr3 & ~uptr{31});
                auto* directory = direct_pointer<volatile u64>(static_cast<uptr>(pdpt[x86::device_slot]) & ~uptr{4095});
                directory[0] = (pa & ~u64{0x1fffff}) | 0x9b;
                va = pc_device_offset | 0xc0000000 | (va & 0x1fffff);
                asm volatile("invlpg (%0)" ::"r"(va) : "memory");
            }
            else if (pa > ~uptr{0})
            {
                return ~u32{0};
            }
#elif defined(__aarch64__)
            u64 control;
            asm volatile("mrs %0,sctlr_el1" : "=r"(control));
            if (control & 1)
            {
                va = 0xc0000000 + (pa - (h->ecam & ~u64{0x1fffff}));
            }
#elif defined(__arm__)
            if (pa > ~uptr{0})
            {
                return high_cycle(pa, write);
            }
#else
            if (pa > ~uptr{0})
            {
                return ~u32{0};
            }
#endif
            auto& reg = *reinterpret_cast<volatile u32*>(va);
            dma_barrier();
            u32 value = 0;
            if (write)
            {
                reg = *write;
            }
            else
            {
                value = reg;
            }
            dma_barrier();
            return value;
        }
#endif
        const u32 selector = 0x80000000u | (u32{f.bus} << 16) | (u32{f.slot} << 11) | (u32{f.function} << 8) | offset;
        if (!write)
        {
            return Ports::read(selector);
        }
        Ports::write(selector, *write);
        return 0;
    }

    static u32 read(PciFunction f, u16 offset)
    {
        return cycle(f, offset, nullptr);
    }

    static void write(PciFunction f, u16 offset, u32 value)
    {
        cycle(f, offset, &value);
    }
};

constinit detail::PciConfigPort<Config> port{};

} // namespace

Status reserve_pci_config(PciFunction f)
{
    return port.reserve(f);
}

void release_pci_config(PciFunction f)
{
    port.release(f);
}

void managed_pci_write(PciFunction f, u16 offset, u32 value)
{
    port.write(f, offset, value, true);
}

u32 pci_config_read(PciFunction function, u16 offset)
{
    return port.read(function, offset);
}

void pci_config_write(PciFunction function, u16 offset, u32 value)
{
    port.write(function, offset, value);
}

void managed_pci_update(PciFunction f, u16 offset, u32 clear, u32 set)
{
    port.update(f, offset, clear, set, true);
}

void pci_config_update(PciFunction function, u16 offset, u32 clear, u32 set)
{
    port.update(function, offset, clear, set);
}
} // namespace ok::arch
