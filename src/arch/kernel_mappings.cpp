// Kernel virtual mappings per profile (ok/arch/kernel_mappings.hpp): the
// window page tables and TLB work on x86_64, aarch64 and ppc, the direct
// aliases elsewhere. Exactly one profile's half is compiled.

#include "ok/arch/kernel_mappings.hpp"

#include "ok/arch/arch.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/pci_window.hpp"
#include "ok/smp/bringup.hpp"

#if defined(__aarch64__)
#include "aarch64/secondary.hpp"
#endif

namespace ok::arch
{
namespace
{
using memory::KernelWindow;
using memory::MappingAttribute;
using memory::MappingKind;
using Ops = KernelMappingOps;
using Traits = KernelMappingTraits<configured_architecture()>;
constexpr uptr page = memory::kernel_mapping_page;

[[maybe_unused]] void store_entry(u64& entry, u64 value)
{
    __atomic_store_n(&entry, value, __ATOMIC_RELEASE);
}

// A fake clock for the purge timeout before the clock runs: 1 us per call.
constinit u64 fallback_ns = 0;

#if defined(__x86_64__)
// 64 MiB of 4 KiB entries: 32 page tables under boot_pd_high entries
// 128..159 in the high device directory.
constexpr usize window_tables = Traits::window_pages / 512;
constexpr usize directory_first = (Traits::window_base >> 21) & 511;
alignas(4096) constinit u64 window_storage[window_tables][512]{};
constexpr u64 present = 1, writable = 2, write_through = 8, cache_disable = 0x10, large = 0x80, pat_bit = 0x80,
              global = 0x100;
constexpr u64 address_mask = 0x000ffffffffff000ULL;
constexpr uptr cr4_pge = uptr{1} << 7;

u64& entry_of(uptr va)
{
    const usize index = (va - Traits::window_base) / page;
    return window_storage[index / 512][index % 512];
}

void flush_all_local()
{
    flush_kernel_mappings_local();
}

// Paced IPIs to the CPUs that have not flushed `generation`.
constinit u64 last_kick_ns = 0;
#elif defined(__aarch64__)
// The window's tables live in execution.cpp (every root links them).
constexpr u64 table_or_page = 3, accessed = u64{1} << 10, inner_shareable = u64{3} << 8, privileged_xn = u64{1} << 53,
              user_xn = u64{1} << 54;
constexpr u64 address_mask = 0x0000fffffffff000ULL;

constexpr u64 attribute_index(MappingAttribute attribute)
{
    return attribute == MappingAttribute::cached ? 1 : attribute == MappingAttribute::write_combining ? 2 : 3;
}

u64& entry_of(uptr va)
{
    return *aarch64::kernel_window_entry((va - Traits::window_base) / page);
}
#elif defined(__powerpc__) || defined(__PPC__)
// TLB0 geometry from TLB0CFG: page i of the window lives in set i % sets,
// way i / sets, so the whole window stays resident (TLB0 is otherwise
// unused: user pages take TLB1 slots 3..15).
constinit u32 tlb0_sets = 0;
constinit usize tlb0_pages = 0;
constexpr u32 mas1_valid_4k = 0x80000100;
constexpr u32 supervisor_rw = 0x05; // SR | SW.

u32 wimge(MappingAttribute attribute)
{
    return attribute == MappingAttribute::cached ? 0 : attribute == MappingAttribute::write_combining ? 0x08 : 0x0a;
}

void write_tlb0(uptr va, u32 mas1, u32 mas2, u32 mas3, u32 mas7)
{
    const u32 index = static_cast<u32>((va - Traits::window_base) / page);
    const u32 way = index / tlb0_sets;
    const u32 mas0 = way << 16; // TLBSEL 0.
    asm volatile("mtspr 624,%0; mtspr 625,%1; mtspr 626,%2; mtspr 627,%3; mtspr 944,%4; isync; tlbwe; isync"
                 :
                 : "r"(mas0), "r"(mas1), "r"(mas2), "r"(mas3), "r"(mas7)
                 : "memory");
}
#endif
} // namespace

// ---- The backend -------------------------------------------------------------

Result<KernelWindow> Ops::prepare()
{
#if defined(__x86_64__)
    prepare_cpu_kernel_mappings();
    uptr cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    auto* pml4 = direct_pointer<u64>(cr3 & address_mask);
    if ((pml4[x86::kernel_slot] & present) == 0)
    {
        return Status::unsupported("the kernel translation has no supervisor PML4 entry");
    }
    auto* pdpt = direct_pointer<u64>(pml4[x86::kernel_slot] & address_mask);
    if ((pdpt[x86::device_slot] & present) == 0 || (pdpt[x86::device_slot] & large) != 0)
    {
        return Status::unsupported("the kernel translation has no device directory");
    }
    auto* directory = direct_pointer<u64>(pdpt[x86::device_slot] & address_mask);
    for (usize i = 0; i < window_tables; ++i)
    {
        const u64 table = physical_address(&window_storage[i][0]) | present | writable;
        // The walker sets the accessed bit in an entry it used: compare the table.
        const u64 current = directory[directory_first + i];
        if (current == 0)
        {
            store_entry(directory[directory_first + i], table);
        }
        else if ((current & (address_mask | present | large)) != (table & (address_mask | present)))
        {
            return Status::busy("the kernel mapping window's directory entries are in use");
        }
    }
    flush_all_local();
    return KernelWindow{Traits::window_base, Traits::window_pages};
#elif defined(__aarch64__)
    if (auto status = aarch64::enable_kernel_translation(); !status)
    {
        return status;
    }
    asm volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
    return KernelWindow{Traits::window_base, Traits::window_pages};
#elif defined(__powerpc__) || defined(__PPC__)
    u32 config;
    asm volatile("mfspr %0, 688" : "=r"(config)); // TLB0CFG
    const u32 entries = config & 0xfff, ways = config >> 24;
    if (entries == 0 || ways == 0 || entries % ways != 0)
    {
        return Status::unsupported("TLB0 geometry is not usable for the kernel window");
    }
    tlb0_sets = entries / ways;
    tlb0_pages = entries < Traits::window_pages ? entries : Traits::window_pages;
    // The window base must be aligned to a full set sweep.
    if ((Traits::window_base / page) % tlb0_sets != 0)
    {
        return Status::unsupported("kernel window base is not aligned to TLB0's sets");
    }
    return KernelWindow{Traits::window_base, tlb0_pages};
#else
    return Status::unsupported("this profile has no kernel mapping window");
#endif
}

void Ops::install([[maybe_unused]] uptr va, [[maybe_unused]] u64 pa, [[maybe_unused]] MappingAttribute attribute)
{
#if defined(__x86_64__)
    u64 value = (pa & address_mask) | present | writable | global;
    if (attribute == MappingAttribute::write_combining)
    {
        value |= pat_bit;
    }
    else if (attribute == MappingAttribute::uncached)
    {
        value |= cache_disable | write_through;
    }
    store_entry(entry_of(va), value);
#elif defined(__aarch64__)
    u64 value =
        (pa & address_mask) | table_or_page | accessed | privileged_xn | user_xn | (attribute_index(attribute) << 2);
    if (attribute != MappingAttribute::uncached)
    {
        value |= inner_shareable;
    }
    store_entry(entry_of(va), value);
    asm volatile("dsb ishst; isb" ::: "memory");
#elif defined(__powerpc__) || defined(__PPC__)
    write_tlb0(
        va,
        mas1_valid_4k,
        static_cast<u32>(va) | wimge(attribute),
        (static_cast<u32>(pa) & 0xfffff000u) | supervisor_rw,
        static_cast<u32>(pa >> 32)
    );
#endif
}

void Ops::clear([[maybe_unused]] uptr va)
{
#if defined(__x86_64__) || defined(__aarch64__)
    store_entry(entry_of(va), 0);
#elif defined(__powerpc__) || defined(__PPC__)
    write_tlb0(va, 0, static_cast<u32>(va), 0, 0);
#endif
}

void Ops::flush_local([[maybe_unused]] uptr va, [[maybe_unused]] usize pages)
{
#if defined(__x86_64__)
    // INVLPG also drops global entries, under every PCID.
    for (usize i = 0; i < pages; ++i)
    {
        asm volatile("invlpg (%0)" : : "r"(va + i * page) : "memory");
    }
#elif defined(__aarch64__)
    // Broadcast to the inner-shareable domain: every CPU's entries go.
    asm volatile("dsb ishst" ::: "memory");
    for (usize i = 0; i < pages; ++i)
    {
        asm volatile("tlbi vaae1is, %0" : : "r"((va + i * page) >> 12) : "memory");
    }
    asm volatile("dsb ish; isb" ::: "memory");
#elif defined(__powerpc__) || defined(__PPC__)
    // The tlbwe above rewrote the TLB0 entry; tlbivax also drops any L1
    // shadow of it.
    for (usize i = 0; i < pages; ++i)
    {
        asm volatile("tlbivax 0, %0" : : "r"(va + i * page) : "memory");
    }
    asm volatile("msync; tlbsync; msync; isync" ::: "memory");
#endif
}

u64 Ops::shootdown()
{
#if defined(__x86_64__)
    const auto generation = detail::kernel_mapping_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    const auto self = smp::current_cpu();
    if (self < smp::max_cpus)
    {
        // This CPU invalidated the pages itself (flush_local).
        auto& flushed = detail::kernel_mapping_flushed[self];
        if (flushed.load(std::memory_order_relaxed) + 1 == generation)
        {
            flushed.store(generation, std::memory_order_release);
        }
    }
    const auto online = smp::online_mask();
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (cpu != self && (online & (u32{1} << cpu)) != 0)
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
    return generation;
#else
    return 1;
#endif
}

bool Ops::flushed([[maybe_unused]] u64 generation)
{
#if defined(__x86_64__)
    // A CPU that is not online holds no translation it will use: it flushes
    // when it comes back (load_cpu).
    synchronize_kernel_mappings();
    const auto online = smp::online_mask();
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((online & (u32{1} << cpu)) != 0
            && detail::kernel_mapping_flushed[cpu].load(std::memory_order_acquire) < generation)
        {
            return false;
        }
    }
    return true;
#else
    return true;
#endif
}

void Ops::kick([[maybe_unused]] u64 generation)
{
#if defined(__x86_64__)
    const u64 now = now_ns();
    if (now - last_kick_ns < 1'000'000)
    {
        return;
    }
    last_kick_ns = now;
    const auto self = smp::current_cpu();
    const auto online = smp::online_mask();
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (cpu != self && (online & (u32{1} << cpu)) != 0
            && detail::kernel_mapping_flushed[cpu].load(std::memory_order_acquire) < generation)
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
#endif
}

u64 Ops::now_ns()
{
    if (auto now = monotonic_nanoseconds(); now)
    {
        return now.value();
    }
    fallback_ns += 1000;
    return fallback_ns;
}

Result<uptr> Ops::direct(
    [[maybe_unused]] u64 pa,
    [[maybe_unused]] usize pages,
    [[maybe_unused]] MappingAttribute attribute,
    [[maybe_unused]] MappingKind kind
)
{
    const u64 size = static_cast<u64>(pages) * page;
#if defined(__i386__)
    uptr cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    // With paging on (the native backend), only the first GiB and the PCI
    // driver windows are mapped.
    const u64 reach = (cr0 & (uptr{1} << 31)) != 0 ? 0x40000000ULL : 0x100000000ULL;
    const auto inside = [pa, size](PciDriverWindow pci) { return pa >= pci.base && pa + size <= pci.base + pci.size; };
    const bool driver =
        kind == MappingKind::device
        && (inside(pci_driver_window<Architecture::i386>()) || inside(pci_driver_spare_window<Architecture::i386>()));
    if (pa + size > reach && !driver)
    {
        return Status::unsupported("range lies outside the kernel's identity mapping");
    }
    return static_cast<uptr>(pa);
#elif defined(__arm__) || (defined(__riscv) && __riscv_xlen == 32)
    if (pa + size > 0x100000000ULL)
    {
        return Status::unsupported("range lies above the 32-bit physical reach");
    }
    return static_cast<uptr>(pa);
#elif defined(__riscv) || defined(__loongarch__)
    return static_cast<uptr>(pa);
#elif defined(__mips__)
    const bool low = pa + size <= Traits::kseg_size;
    if (kind == MappingKind::pages && attribute == MappingAttribute::cached)
    {
        if (!low)
        {
            return Status::unsupported("RAM lies outside KSEG0");
        }
        return static_cast<uptr>(Traits::kseg0 + pa);
    }
    if (low)
    {
        return static_cast<uptr>(Traits::kseg1 + pa);
    }
#if defined(__mips64)
    return static_cast<uptr>(Traits::xkphys_uncached | pa);
#else
    return Status::unsupported("range lies outside KSEG1");
#endif
#else
    return Status::unsupported("this profile maps through its kernel window");
#endif
}

Result<KernelWindowEntry> Ops::lookup([[maybe_unused]] uptr va)
{
#if defined(__x86_64__)
    if (va < Traits::window_base || va >= Traits::window_base + Traits::window_pages * page)
    {
        return Status::invalid_argument("address is outside the kernel window");
    }
    const u64 value = __atomic_load_n(&entry_of(va), __ATOMIC_ACQUIRE);
    if ((value & present) == 0)
    {
        return Status::not_found("window page is not mapped");
    }
    const auto attribute = (value & pat_bit) != 0 ? MappingAttribute::write_combining
                           : (value & (cache_disable | write_through)) == (cache_disable | write_through)
                               ? MappingAttribute::uncached
                               : MappingAttribute::cached;
    if ((value & global) == 0)
    {
        return Status::fault("window entry is not global");
    }
    return KernelWindowEntry{value & address_mask, attribute};
#elif defined(__aarch64__)
    if (va < Traits::window_base || va >= Traits::window_base + Traits::window_pages * page)
    {
        return Status::invalid_argument("address is outside the kernel window");
    }
    const u64 value = __atomic_load_n(&entry_of(va), __ATOMIC_ACQUIRE);
    if ((value & table_or_page) != table_or_page)
    {
        return Status::not_found("window page is not mapped");
    }
    const u64 index = (value >> 2) & 7;
    const auto attribute = index == 1   ? MappingAttribute::cached
                           : index == 2 ? MappingAttribute::write_combining
                                        : MappingAttribute::uncached;
    return KernelWindowEntry{value & address_mask, attribute};
#elif defined(__powerpc__) || defined(__PPC__)
    if (va < Traits::window_base || va >= Traits::window_base + tlb0_pages * page)
    {
        return Status::invalid_argument("address is outside the kernel window");
    }
    u32 mas1, mas2, mas3, mas7;
    asm volatile("li %0, 0; mtspr 630, %0; isync; tlbsx 0, %4; isync; mfspr %0, 625; mfspr %1, 626; "
                 "mfspr %2, 627; mfspr %3, 944"
                 : "=&r"(mas1), "=&r"(mas2), "=&r"(mas3), "=&r"(mas7)
                 : "r"(va)
                 : "memory");
    if ((mas1 & 0x80000000u) == 0 || (mas2 & 0xfffff000u) != (va & 0xfffff000u))
    {
        return Status::not_found("window page is not mapped");
    }
    const u32 bits = mas2 & 0x1f;
    const auto attribute = bits == 0      ? MappingAttribute::cached
                           : bits == 0x08 ? MappingAttribute::write_combining
                                          : MappingAttribute::uncached;
    return KernelWindowEntry{(u64{mas7} << 32) | (mas3 & 0xfffff000u), attribute};
#else
    return Status::unsupported("this profile has no kernel mapping window");
#endif
}

} // namespace ok::arch
