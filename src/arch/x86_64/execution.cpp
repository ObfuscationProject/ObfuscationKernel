#include "../entry_fp.hpp"
#include "../installed_leaves.hpp"
#include "../x86_common/entry_pic.hpp"
#include "../x86_common/timer.hpp"
#include "cpu_local.hpp"
#include "ioapic.hpp"
#include "lapic.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/arch/kernel_mappings.hpp"
#include "ok/arch/pci_window.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/kernel_work.hpp"
#include "root_tables.hpp"

#include <atomic>
#include <cstddef>

namespace ok::arch::execution
{
using x86::CpuLocal;
using x86::this_cpu;

namespace
{
namespace pc = arch::x86;
namespace lapic = arch::x86::lapic;
namespace ioapic = arch::x86::ioapic;
constexpr u64 present = 1;
constexpr u64 writable = 2;
constexpr u64 user = 4;
constexpr u64 no_execute = u64{1} << 63;
constexpr u64 address_mask = 0x000ffffffffff000ULL;
constexpr usize rax_slot = 14;
constexpr usize rdi_slot = 9;
constexpr usize rsi_slot = 10;
constexpr usize rdx_slot = 11;
constexpr usize r10_slot = 5;
constexpr usize r8_slot = 7;
constexpr usize r9_slot = 6;

struct alignas(page_size) Table
{
    u64 entries[512]{};
};

// Each space owns its fixed tables and one leaf table per 2 MiB of user
// window it maps, all from table storage.
struct Space
{
    x86_tables::RootTables<Table> roots{};
    InstalledLeaves<0, 1024> tables{};
    detail::TlbSpaceTag tlb{};
};

constinit SpaceTable<Space, fixed_space_slots> spaces;
// The slot storage is fixed, so entries and user copies validate their space
// lock-free inside their window (ok/smp/bringup.hpp); slot acquire, publish,
// retire and release, space ids and TLB generation bumps are serialized by
// spaces_lock.
constinit smp::RankedSpinLock<smp::LockRank::arch_spaces> spaces_lock{};
using SpacesGuard = smp::RankedSpinLock<smp::LockRank::arch_spaces>::Guard;
constinit detail::TlbSpaceIds space_ids{};
// CR4.PCIDE: CR3[11:0] names the PCID, and bit 63 of a CR3 load keeps the
// loaded PCID's cached translations. The kernel's translation is PCID 0.
constexpr uptr cr4_pcide = uptr{1} << 17;
constexpr uptr cr3_keep = uptr{1} << 63;
u64 kernel_branch{};
bool initialized = false;

struct [[gnu::packed]] DescriptorPointer
{
    u16 limit;
    uptr base;
};

struct [[gnu::packed]] InterruptGate
{
    u16 offset_low;
    u16 selector;
    u8 ist;
    u8 attributes;
    u16 offset_middle;
    u32 offset_high;
    u32 reserved;
};

struct SavedTrap
{
    uptr registers[15];
    uptr vector;
    uptr error;
    uptr pc;
    uptr cs;
    uptr flags;
    uptr sp;
    uptr ss;
};

static_assert(sizeof(InterruptGate) == 16);
static_assert(offsetof(SavedTrap, vector) == 120);
static_assert(offsetof(SavedTrap, cs) == 144);
static_assert(offsetof(UserFrame, pc) == 256);
static_assert(offsetof(UserFrame, sp) == 264);
static_assert(offsetof(UserFrame, flags) == 272);
static_assert(offsetof(UserFrame, fs_base) == 280);
static_assert(offsetof(UserFrame, gs_base) == 288);
static_assert(offsetof(UserFrame, fp_state) == 304);
static_assert(alignof(UserFrame) >= 16);
static_assert(offsetof(CpuLocal, self) == 0);
static_assert(offsetof(CpuLocal, logical) == x86::cpu_logical_offset);
static_assert(offsetof(CpuLocal, resume_rsp) == 16);
static_assert(offsetof(CpuLocal, user_rsp) == 24);
static_assert(offsetof(CpuLocal, stack_top) == 32);
static_assert(offsetof(CpuLocal, active_frame) == 40);
static_assert(offsetof(CpuLocal, kernel_fs) == 48);
static_assert(offsetof(CpuLocal, kernel_fp) == 64);

// One IDT for every CPU; each CPU has its own GDT, TSS and stacks.
alignas(16) InterruptGate idt[256]{};
alignas(16) u8 interrupt_stack[64 * 1024]{};
alignas(16) u8 secondary_interrupt_stacks[smp::max_cpus - 1][16 * 1024]{};
alignas(16) u8 emergency_stacks[smp::max_cpus][8 * 1024]{};
// NMIs and machine checks can arrive before SYSCALL switches stacks.
alignas(16) u8 nmi_stacks[smp::max_cpus][8 * 1024]{};
alignas(16) u8 machine_check_stacks[smp::max_cpus][8 * 1024]{};

extern "C" void ok_x86_execution_enter(UserFrame*, u32*);
extern "C" void ok_x86_syscall_entry();
extern "C" void ok_x86_trap_239();
extern "C" void ok_x86_trap_240();
extern "C" void ok_x86_trap_255();
extern "C" void ok_x86_trap_unexpected();
extern "C" const uptr ok_x86_execution_vectors[ioapic::vector_base + 64];
extern "C" void ok_platform_console_write_char(char);

void outb(u16 port, u8 value)
{
    asm volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

u8 inb(u16 port)
{
    u8 value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

void io_wait()
{
    outb(0x80, 0);
}

u64 read_msr(u32 index)
{
    u32 low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return (u64{high} << 32) | low;
}

void write_msr(u32 index, u64 value)
{
    asm volatile("wrmsr" : : "c"(index), "a"(static_cast<u32>(value)), "d"(static_cast<u32>(value >> 32)) : "memory");
}

uptr read_cr3()
{
    uptr value;
    asm volatile("mov %%cr3, %0" : "=r"(value));
    return value;
}

void write_cr3(uptr value)
{
    asm volatile("mov %0, %%cr3" : : "r"(value) : "memory");
}

bool pcid_supported()
{
    u32 a = 1, b, c, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return (c & (1u << 17)) != 0;
}

void console(std::string_view text)
{
    for (char value : text)
    {
        ok_platform_console_write_char(value);
    }
}

void console_hex(uptr value)
{
    constexpr char digits[] = "0123456789abcdef";
    for (usize i = 0; i < sizeof(value) * 2; ++i)
    {
        ok_platform_console_write_char(digits[(value >> ((sizeof(value) * 2 - i - 1) * 4)) & 15]);
    }
}

void acknowledge_irq(uptr vector)
{
    if (vector >= 40 && vector < 48)
    {
        outb(0xa0, 0x20);
    }
    if (vector >= 32 && vector < 48)
    {
        outb(0x20, 0x20);
    }
}

using arch::x86::pc_timer;

[[nodiscard]] bool platform_vector(uptr vector)
{
    return vector >= ioapic::vector_base && vector < ioapic::vector_base + 64;
}

// Vectors 32..95 are platform lines (ioapic.hpp): the PIT tick, which reaches
// the boot CPU only, and lines whose top half the interrupt service runs once
// it has started; before that they are only acknowledged. The 8259 pair
// completes at its own ports, the I/O APIC at this CPU's local APIC. The
// kernel takes interrupts only in its explicit waits (halt_until_interrupt,
// wait_local, serve_local_interrupts).
void complete_irq(uptr vector, interrupt::TimerWake wake = interrupt::TimerWake::idle)
{
    if (!platform_vector(vector))
    {
        return;
    }
    const bool apic = ioapic::active();
    if (vector == ioapic::tick_vector())
    {
        pc_timer().fired(wake);
    }
    else if (interrupt::platform_irqs_started())
    {
        ok_interrupt_top_half(static_cast<interrupt::IrqLine>(vector - ioapic::vector_base));
        return;
    }
    if (apic || vector >= 64)
    {
        lapic::end_of_interrupt();
    }
    else
    {
        acknowledge_irq(vector);
    }
}

// The local APIC timer and IPIs, on whatever translation trapped. False for
// any other vector.
bool complete_local(uptr vector)
{
    if (vector == lapic::timer_vector)
    {
        lapic::end_of_interrupt();
        pc_timer().fired(this_cpu().executing ? interrupt::TimerWake::user : interrupt::TimerWake::idle);
    }
    else if (vector == lapic::ipi_vector)
    {
        lapic::end_of_interrupt();
        static_cast<void>(smp::receive_ipi());
    }
    else if (vector != lapic::spurious_vector)
    {
        return false;
    }
    return true;
}

void fill_descriptors(CpuLocal& cpu, uptr rsp0, uptr ist)
{
    cpu.gdt[0] = 0;
    cpu.gdt[1] = 0x00af9a000000ffffULL;
    cpu.gdt[2] = 0x00cf92000000ffffULL;
    cpu.gdt[3] = 0x00cff2000000ffffULL;
    cpu.gdt[4] = 0x00affa000000ffffULL;
    const auto tss_address = reinterpret_cast<uptr>(&cpu.tss);
    cpu.gdt[5] = (sizeof(cpu.tss) - 1) | ((tss_address & 0xffffff) << 16) | (u64{0x89} << 40)
                 | (((tss_address >> 24) & 0xff) << 56);
    cpu.gdt[6] = tss_address >> 32;
    cpu.tss.rsp[0] = rsp0;
    cpu.tss.ist[0] = ist;
    cpu.tss.ist[1] = reinterpret_cast<uptr>(nmi_stacks[cpu.logical] + sizeof(nmi_stacks[0]));
    cpu.tss.ist[2] = reinterpret_cast<uptr>(machine_check_stacks[cpu.logical] + sizeof(machine_check_stacks[0]));
    cpu.stack_top = rsp0;
}

void install_gate(usize vector, uptr entry, u8 ist = 0)
{
    idt[vector] = {
        static_cast<u16>(entry),
        0x08,
        ist,
        static_cast<u8>(vector == 3 || vector == 4 ? 0xee : 0x8e),
        static_cast<u16>(entry >> 16),
        static_cast<u32>(entry >> 32),
        0
    };
}

Space* storage(const AddressSpace& space)
{
    return spaces.find(space);
}

// The leaf word of a user page whose directory entry exists, else nullptr.
u64* leaf_word(const Space& value, uptr address)
{
    const auto directory_entry = load_directory_entry(value.roots.entry(address >> 21));
    if ((directory_entry & (present | user)) != (present | user))
    {
        return nullptr;
    }
    return &direct_pointer<Table>(directory_entry & address_mask)->entries[(address >> 12) & 511];
}

[[gnu::always_inline]] inline u64 lookup(const Space& value, uptr address)
{
    if (address < user_begin || address >= user_end)
    {
        return 0;
    }
    auto* entry = leaf_word(value, address);
    return entry ? std::atomic_ref<u64>{*entry}.load(std::memory_order_acquire) : 0;
}

u64 lookup(const AddressSpace& space, uptr address)
{
    const auto* value = storage(space);
    return value ? lookup(*value, address) : 0;
}

bool permits(u64 entry, bool write)
{
    return (entry & (present | user)) == (present | user) && (!write || (entry & writable) != 0);
}

bool admissible(const PageMapping& mapping)
{
    if (mapping.deferred)
    {
        return mapping.reservation();
    }
    return mapping.virtual_address >= user_begin && mapping.virtual_address < user_end
           && (mapping.virtual_address & (page_size - 1)) == 0 && mapping.physical_address - ram_base >= page_size
           && mapping.physical_address - ram_base < pc::ram_size && (mapping.physical_address & (page_size - 1)) == 0
           && (mapping.flags == 0 || (mapping.flags & page_read) != 0)
           && (mapping.flags & ~(page_read | page_write | page_execute)) == 0
           && (mapping.flags & (page_write | page_execute)) != (page_write | page_execute);
}

u64 leaf_entry(const PageMapping& mapping)
{
    u64 entry = (mapping.physical_address - ram_base) | present | user;
    if ((mapping.flags & page_write) != 0)
    {
        entry |= writable;
    }
    if ((mapping.flags & page_execute) == 0)
    {
        entry |= no_execute;
    }
    return entry;
}

Result<Table*> allocate_table()
{
    auto page = allocate_table_pages(1);
    if (!page)
    {
        return page.status();
    }
    if (page.value() - ram_base >= pc::ram_size)
    {
        static_cast<void>(release_table_pages(page.value(), 1));
        return Status::unsupported("native table storage lies outside the direct map");
    }
    return reinterpret_cast<Table*>(page.value());
}

void release_table(Table*& table, Status& result)
{
    if (!table)
    {
        return;
    }
    if (auto status = release_table_pages(reinterpret_cast<uptr>(table), 1); !status && result)
    {
        result = status;
    }
    table = nullptr;
}

// Leaves first, then the fixed tables; the first refused release is reported.
Status release_tables(Space& value)
{
    Status result{};
    if (value.tables.size())
    {
        value.tables.visit(
            [&](usize index)
            {
                auto& entry = value.roots.entry(index);
                if (entry & present)
                {
                    auto* leaf = direct_pointer<Table>(entry & address_mask);
                    release_table(leaf, result);
                    entry = 0;
                }
            }
        );
    }
    value.roots.release(result, release_table);
    return result;
}

} // namespace

namespace x86
{
constinit CpuLocal ok_x86_cpu_locals[smp::max_cpus]{};

void prepare_cpu(smp::CpuId id, u32 apic_id)
{
    auto& cpu = ok_x86_cpu_locals[id];
    cpu = {};
    cpu.self = &cpu;
    cpu.logical = id;
    cpu.apic_id = apic_id;
    fill_descriptors(
        cpu,
        reinterpret_cast<uptr>(secondary_interrupt_stacks[id - 1] + sizeof(secondary_interrupt_stacks[0])),
        reinterpret_cast<uptr>(emergency_stacks[id] + sizeof(emergency_stacks[0]))
    );
}

void load_cpu(smp::CpuId id)
{
    auto& cpu = ok_x86_cpu_locals[id];
    write_msr(0xc0000101, reinterpret_cast<uptr>(&cpu)); // GS_BASE
    write_msr(0xc0000102, 0);                            // KERNEL_GS_BASE
    const DescriptorPointer gdtr{sizeof(cpu.gdt) - 1, reinterpret_cast<uptr>(cpu.gdt)};
    asm volatile("lgdt %0; mov $0x28, %%ax; ltr %%ax" : : "m"(gdtr) : "rax", "memory");
    const DescriptorPointer idtr{sizeof(idt) - 1, reinterpret_cast<uptr>(idt)};
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
    write_msr(0xc0000080, read_msr(0xc0000080) | 0x801); // EFER.SCE and NXE.
    write_msr(0xc0000081, (u64{0x10} << 48) | (u64{0x08} << 32));
    write_msr(0xc0000082, reinterpret_cast<uptr>(ok_x86_syscall_entry));
    write_msr(0xc0000084, 0x44700); // IF, TF, DF, NT and AC clear on SYSCALL.
    uptr cr0;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= uptr{1} << 16; // Supervisor writes also respect read-only PTEs.
    asm volatile("mov %0, %%cr0; clts" : : "r"(cr0) : "memory");
    // PCIDs where the CPU has them. Setting PCIDE needs long mode and CR3[11:0]
    // clear, which the boot PML4 load guarantees on every CPU.
    uptr cr4;
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    const bool pcid = pcid_supported();
    if (pcid && (cr4 & cr4_pcide) == 0)
    {
        asm volatile("mov %0, %%cr4" : : "r"(cr4 | cr4_pcide) : "memory");
    }
    cpu.tlb_tags.configure(pcid ? 12 : 0);
    // Global kernel window entries and the write-combining PAT entry
    // (ok/arch/kernel_mappings.hpp), on every CPU.
    prepare_cpu_kernel_mappings();
}
} // namespace x86

bool supported() noexcept
{
    return true;
}

TlbTagReport tlb_tag_report(u32 online_mask) noexcept
{
    return summarize_tlb_tags(
        online_mask,
        smp::max_cpus,
        true,
        [](u32 cpu) -> const auto& { return x86::ok_x86_cpu_locals[cpu].tlb_tags; }
    );
}

Status release_idle_tables() noexcept
{
    if (ownership_report().executing)
    {
        return Status::busy("native backend still executing");
    }
    const SpacesGuard guard(spaces_lock);
    return spaces.release_idle();
}

OwnershipReport ownership_report() noexcept
{
    OwnershipReport report{};
    for (const auto& cpu : x86::ok_x86_cpu_locals)
    {
        report.executing = report.executing || cpu.executing || cpu.active_frame != nullptr || cpu.resume_rsp != 0
                           || cpu.user_rsp != 0;
    }
    spaces.each(
        [&](const Space& value, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += 4 + value.tables.size();
            if (!value.roots.pml4 || !value.roots.pdpt || !value.roots.directories[0] || !value.roots.directories[1]
                || root != physical_address(value.roots.pml4))
            {
                report.failure = Status::io_error("native backend has an inconsistent table owner");
            }
        }
    );
    report.table_pages += spaces.pages();
    if (!initialized && (report.address_spaces || report.executing))
    {
        report.failure = Status::io_error("uninitialized native backend retains owners");
    }
    return report;
}

Status initialize()
{
    if (initialized)
    {
        return Status::success();
    }
    u32 a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0u));
    if ((d & (1u << 20)) == 0)
    {
        return Status::unsupported("x86 user execution requires NX pages");
    }

    uptr saved_flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(saved_flags) : : "memory");
    const auto* boot_pml4 = direct_pointer<const Table>(read_cr3() & address_mask);
    kernel_branch = boot_pml4->entries[pc::kernel_slot];
    if (boot_pml4->entries[0] || (kernel_branch & (present | user)) != present)
    {
        asm volatile("push %0; popfq" : : "r"(saved_flags) : "memory", "cc");
        return Status::fault("invalid kernel supervisor branch");
    }
    const auto* boot_pdpt = direct_pointer<const Table>(kernel_branch & address_mask);
    // boot.S writes the driver window with literal addresses: hold it to the
    // address the drivers are given.
    for (const auto pci : {pci_driver_window<Architecture::x86_64>(), pci_driver_spare_window<Architecture::x86_64>()})
    {
        const auto* devices = direct_pointer<const Table>(boot_pdpt->entries[pc::device_slot] & address_mask);
        for (u64 at = pci.base; at < pci.base + pci.size; at += u64{1} << 21)
        {
            if (!(boot_pdpt->entries[pc::device_slot] & present)
                || (devices->entries[(at >> 21) & 511] & (address_mask | 0x9b)) != (at | 0x9b))
            {
                asm volatile("push %0; popfq" : : "r"(saved_flags) : "memory", "cc");
                return Status::fault("the PCI driver window is not mapped by the boot tables");
            }
        }
    }

    for (usize i = 0; i < 256; ++i)
    {
        install_gate(i, reinterpret_cast<uptr>(ok_x86_trap_unexpected));
    }
    for (usize i = 0; i < ioapic::vector_base + 64; ++i)
    {
        install_gate(i, ok_x86_execution_vectors[i], i == 8 ? 1 : i == 2 ? 2 : i == 18 ? 3 : 0);
    }
    install_gate(lapic::timer_vector, reinterpret_cast<uptr>(ok_x86_trap_239));
    install_gate(lapic::ipi_vector, reinterpret_cast<uptr>(ok_x86_trap_240));
    install_gate(lapic::spurious_vector, reinterpret_cast<uptr>(ok_x86_trap_255));

    auto& boot = x86::ok_x86_cpu_locals[0];
    boot.self = &boot;
    fill_descriptors(
        boot,
        reinterpret_cast<uptr>(interrupt_stack + sizeof(interrupt_stack)),
        reinterpret_cast<uptr>(emergency_stacks[0] + sizeof(emergency_stacks[0]))
    );
    x86::load_cpu(0);

    const auto master_mask = inb(0x21);
    const auto slave_mask = inb(0xa1);
    outb(0x20, 0x11);
    io_wait();
    outb(0xa0, 0x11);
    io_wait();
    outb(0x21, 0x20);
    io_wait();
    outb(0xa1, 0x28);
    io_wait();
    outb(0x21, 0x04);
    io_wait();
    outb(0xa1, 0x02);
    io_wait();
    outb(0x21, 0x01);
    io_wait();
    outb(0xa1, 0x01);
    io_wait();
    outb(0x21, master_mask);
    outb(0xa1, slave_mask);
    arch::x86::PcTimer::initialize();
    initialized = true;
    asm volatile("push %0; popfq" : : "r"(saved_flags) : "memory", "cc");
    return Status::success();
}

Result<AddressSpace> create_space(MappingView mappings)
{
    if (!initialized)
    {
        return Status::not_initialized("native execution backend is not initialized");
    }
    if (!admit_mappings(mappings, admissible))
    {
        return Status::invalid_argument("invalid native user mapping directory or permissions");
    }
    auto entry = [&]() -> Result<decltype(spaces)::Entry*>
    {
        const SpacesGuard guard(spaces_lock);
        auto acquired = spaces.acquire();
        if (acquired)
        {
            acquired.value()->space.tlb = space_ids.issue();
        }
        return acquired;
    }();
    if (!entry)
    {
        return entry.status();
    }
    auto& value = entry.value()->space;
    auto fail = [&](Status status)
    {
        static_cast<void>(release_tables(value));
        const SpacesGuard guard(spaces_lock);
        static_cast<void>(spaces.release(value));
        return status;
    };
    if (auto status = value.roots.acquire(allocate_table); !status)
    {
        return fail(status);
    }
    value.roots.pml4->entries[pc::kernel_slot] = kernel_branch;
    value.roots.pml4->entries[0] = physical_address(value.roots.pdpt) | present | writable | user;
    for (usize i = 0; i < 2; ++i)
    {
        value.roots.pdpt->entries[i] = physical_address(value.roots.directories[i]) | present | writable | user;
    }
    auto open = [&](usize index) -> Result<u64*>
    {
        auto& directory_entry = value.roots.entry(index);
        if ((directory_entry & present) == 0)
        {
            auto table = allocate_table();
            if (!table)
            {
                return table.status();
            }
            directory_entry = physical_address(table.value()) | present | writable | user;
            value.tables.add(index);
        }
        return &direct_pointer<Table>(directory_entry & address_mask)->entries[0];
    };
    if (auto status = build_leaves<true, 1024>(mappings, open, leaf_entry); !status)
    {
        return fail(status);
    }
    {
        const SpacesGuard guard(spaces_lock);
        spaces.publish(*entry.value(), physical_address(value.roots.pml4));
    }
    return spaces.handle(*entry.value());
}

static void bump_generation(Space& value)
{
    const SpacesGuard guard(spaces_lock);
    value.tlb.changed();
}

// Writer order (the owning process's mm held) for the present leaves of
// `mappings`. Ordinary permission changes are published in place, then the TLB
// generation moves and quiesce_root returns. A frame or W^X switch is
// cleared first and installed only after quiesce_root: no CPU reaches the old and the new frame at the same time. A
// user access in the gap faults (the runtime resumes it once the page is
// mapped) and a kernel copy fails (uaccess retries). A CPU that cached an old
// translation drops it at its next entry: an untagged CR3 load flushes it,
// and a PCID whose generation moved is loaded without the keep bit. The
// caller frees what an old entry reached only after this returns.
static Status rewrite(const AddressSpace& space, Space& value, MappingView mappings)
{
    LeafCursor<u64, 512> cursor;
    auto leaf_at = [&](uptr address) { return cursor.get(address, [&](uptr base) { return leaf_word(value, base); }); };
    Status result{};
    usize changed = 0, moved = 0, done = 0;
    for (; done < mappings.size(); ++done)
    {
        ok::smp::rcu_checkpoint();
        const auto& mapping = mappings[done];
        if (mapping.flags == 0)
        {
            continue;
        }
        if (!admissible(mapping))
        {
            result = Status::invalid_argument("invalid native user-page remap");
            break;
        }
        auto* entry = leaf_at(mapping.virtual_address);
        const auto old = entry ? std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) : 0;
        if ((old & present) == 0)
        {
            result = Status::not_found("native user page has no translation");
            break;
        }
        const auto replacement = leaf_entry(mapping);
        const bool move = (old & address_mask) != (replacement & address_mask)
                          || ((old & writable) && (mapping.flags & page_execute))
                          || (!(old & no_execute) && (mapping.flags & page_write));
        std::atomic_ref<u64>{*entry}.store(move ? 0 : replacement, std::memory_order_release);
        moved += move ? 1 : 0;
        ++changed;
    }
    if (changed == 0)
    {
        return result;
    }
    bump_generation(value);
    smp::quiesce_root(space.root);
    if (moved == 0)
    {
        return result;
    }
    for (usize index = 0; index < done; ++index)
    {
        const auto& mapping = mappings[index];
        if (mapping.flags == 0)
        {
            continue;
        }
        auto* entry = leaf_at(mapping.virtual_address);
        if (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) == 0)
        {
            publish_leaf(std::atomic_ref<u64>{*entry}, leaf_entry(mapping));
        }
    }
    // Non-present entries cannot leave a cached x86 translation.
    return result;
}

#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)
Reference sample_reference(const AddressSpace& space, uptr address)
{
    auto* value = storage(space);
    if (!value || address < user_begin || address >= user_end)
    {
        return Reference::recent;
    }
    auto* leaf = leaf_word(*value, address);
    if (!leaf)
    {
        return Reference::recent;
    }
    const auto old = std::atomic_ref<u64>{*leaf}.fetch_and(~u64{32}, std::memory_order_acq_rel);
    if (!(old & 1))
    {
        return Reference::recent;
    }
    if (!(old & u64{32}))
    {
        return Reference::cold;
    }
    bump_generation(*value);
    static_cast<void>(smp::quiesce_root(space.root));
    return Reference::recent;
}
#endif

Status remap(const AddressSpace& space, const PageMapping& mapping)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (this_cpu().executing)
    {
        return Status::busy("cannot remap an address space during native execution");
    }
    if (mapping.flags == 0)
    {
        return Status::invalid_argument("invalid native user-page remap");
    }
    return rewrite(space, *value, MappingView{&mapping, 1});
}

// remap() for a run of records, with one quiesce.
Status protect(const AddressSpace& space, MappingView mappings)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (this_cpu().executing)
    {
        return Status::busy("cannot protect an address space during native execution");
    }
    return rewrite(space, *value, mappings);
}

// Publish only fully zeroed tables to concurrent walkers.
static void install_table(Space& value, usize index, Table* table)
{
    const SpacesGuard guard(spaces_lock);
    std::atomic_ref<u64>{value.roots.entry(index)}.store(
        physical_address(table) | present | writable | user,
        std::memory_order_release
    );
    value.tables.add(index);
}

// Pages that appear, go or change (execution.hpp), in update_tables' order.
Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (this_cpu().executing)
    {
        return Status::busy("cannot update an address space during native execution");
    }

    struct Tables
    {
        const AddressSpace& space;
        Space& value;
        StagedTables<Table> staged{};
        LeafCursor<u64, 512> cursor{};

        u64* word(uptr address)
        {
            return cursor.get(address, [&](uptr base) { return leaf_word(value, base); });
        }

        void install(usize index, Table* table)
        {
            install_table(value, index, table);
            cursor.installed();
        }

        Status prepare(const PageMapping& page, bool described)
        {
            if (!admissible(page))
            {
                return Status::invalid_argument("invalid native user-page mapping or writable executable page");
            }
            if (!page.flags && !page.deferred)
            {
                return {}; // PROT_NONE owns backing without a PTE.
            }
            auto* entry = word(page.virtual_address);
            if (!entry)
            {
                return staged.stage(page.virtual_address >> 21, allocate_table);
            }
            return !described && (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & present)
                       ? Status::already_exists("user page has a translation no record describes")
                       : Status{};
        }

        void write(const PageMapping& page)
        {
            publish_leaf(std::atomic_ref<u64>{*word(page.virtual_address)}, leaf_entry(page));
        }

        void clear(uptr address)
        {
            std::atomic_ref<u64>{*word(address)}.store(0, std::memory_order_release);
        }

        void settle()
        {
            bump_generation(value);
            smp::quiesce_root(space.root);
        }
    };

    // The old leaf was already invalidated on removal. x86 does not
    // cache a non-present translation, even under a retained PCID.
    return update_tables<false, false>(previous, next, Tables{space, *value});
}

// Driver-backed pages (execution.hpp). The attribute selects a PAT entry:
// write-combining is entry 4 (the PAT bit of a 4 KiB leaf, set up on every
// CPU by prepare_cpu_kernel_mappings), uncached entry 3 (PCD|PWT).
static u64 device_leaf(const PageMapping& page)
{
    u64 entry = leaf_entry(page);
    if (page.attribute == 1)
    {
        entry |= u64{1} << 7;
    }
    else if (page.attribute == 2)
    {
        entry |= (u64{1} << 4) | (u64{1} << 3);
    }
    return entry;
}

Status insert_device_page(const AddressSpace& space, const PageMapping& page)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (!admissible(page) || page.flags == 0 || page.attribute > 2)
    {
        return Status::invalid_argument("invalid driver-backed user page");
    }
    if (!leaf_word(*value, page.virtual_address))
    {
        auto table = allocate_table();
        if (!table)
        {
            return table.status();
        }
        install_table(*value, page.virtual_address >> 21, table.value());
    }
    auto* entry = leaf_word(*value, page.virtual_address);
    if (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & present)
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
    publish_leaf(std::atomic_ref<u64>{*entry}, device_leaf(page));
    // A not-present entry is never cached; the generation still moves so a
    // CPU that faulted on the old entry reloads before it retries.
    bump_generation(*value);
    return Status::success();
}

Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages)
{
    const SpacesGuard guard(spaces_lock);
    auto* value = storage(space);
    if (value == nullptr || address < user_begin || address >= user_end || pages > (user_end - address) / page_size)
    {
        return usize{0};
    }
    usize cleared = 0;
    for (usize index = 0; index < pages; ++index)
    {
        ok::smp::rcu_checkpoint();
        auto* entry = leaf_word(*value, address + index * page_size);
        if (entry == nullptr || (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & present) == 0)
        {
            continue;
        }
        std::atomic_ref<u64>{*entry}.store(0, std::memory_order_release);
        ++cleared;
    }
    // The caller's quiesce_root then waits for every window and CPU that may
    // still use a cleared translation.
    if (cleared)
    {
        value->tlb.changed();
    }
    return cleared;
}

Status destroy_space(AddressSpace& space)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (this_cpu().executing)
    {
        return Status::busy("cannot destroy an address space during native execution");
    }
    // Retiring: no new window finds the space; quiesce_root waits for the
    // windows that found it before the tables go back.
    {
        const SpacesGuard guard(spaces_lock);
        static_cast<void>(spaces.retire(*value));
    }
    smp::quiesce_root(space.root);
    const auto released = release_tables(*value);
    Status retired;
    {
        const SpacesGuard guard(spaces_lock);
        retired = spaces.release(*value);
    }
    space = {};
    return !released ? released : retired;
}

UserFrame initial_frame(uptr entry, uptr stack)
{
    UserFrame frame{};
    frame.pc = entry;
    frame.sp = stack;
    frame.flags = 0x202;
    frame.fp_state[0] = 0x7f; // x87 reset control word 0x037f.
    frame.fp_state[1] = 0x03;
    frame.fp_state[24] = 0x80; // MXCSR reset state 0x1f80.
    frame.fp_state[25] = 0x1f;
    return frame;
}

Syscall syscall(const UserFrame& frame)
{
    return {
        frame.registers[rax_slot],
        {frame.registers[rdi_slot],
         frame.registers[rsi_slot],
         frame.registers[rdx_slot],
         frame.registers[r10_slot],
         frame.registers[r8_slot],
         frame.registers[r9_slot]}
    };
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[rax_slot] = static_cast<uptr>(value);
}

// User accesses walk the tables inside a kernel window. A page whose write
// access is withheld (copy-on-write) fails a write; the runtime's uaccess
// layer resolves it outside the window and retries.
//
// The kernel address of `address` for this access, from one read of its leaf:
// a copy uses the entry it checked, never a second read that a writer may
// have cleared meanwhile (nullptr: not accessible now).
static u8* user_bytes(const AddressSpace& space, uptr address, bool write)
{
    const auto entry = lookup(space, address);
    if (!permits(entry, write))
    {
        return nullptr;
    }
    return direct_pointer<u8>((entry & address_mask) + (address & (page_size - 1)));
}

static bool mapped_range(const Space& space, uptr address, usize size, bool write)
{
    if (size == 0)
    {
        return true;
    }
    if (address < user_begin || address >= user_end || size > user_end - address)
    {
        return false;
    }
    const auto last = address + size - 1;
    for (auto page = address & ~(page_size - 1); page <= last; page += page_size)
    {
        if (!permits(lookup(space, page), write))
        {
            return false;
        }
    }
    return true;
}

bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    const smp::KernelWindow window(space.root);
    const auto* value = storage(space);
    return value && mapped_range(*value, address, size, write);
}

// Read the entire short value before writing, including for overlapping aliases.
static inline void move_user_bytes(u8* out, const u8* in, usize length)
{
    if (length > 64)
    {
        bulk::move(out, in, length);
        return;
    }
    if (length == sizeof(uptr))
    {
        bulk::store_word(out, bulk::load_word(in));
    }
    else if (length == 2 * sizeof(uptr))
    {
        const auto low = bulk::load_word(in);
        const auto high = bulk::load_word(in + sizeof(uptr));
        bulk::store_word(out, low);
        bulk::store_word(out + sizeof(uptr), high);
    }
    else if (length == 1)
    {
        *out = *in;
    }
    else
    {
        bulk::move(out, in, length);
    }
}

// The window holds the pages while both permissions and addresses come
// from the same leaf samples. Check both halves before changing either.
template <bool Write>
[[gnu::always_inline]] static inline bool copy_pages(
    const Space& space,
    uptr address,
    std::conditional_t<Write, const u8*, u8*> buffer,
    usize size
)
{
    const auto resolve = [&](uptr at) -> u8*
    {
        const auto entry = lookup(space, at);
        return permits(entry, Write) ? direct_pointer<u8>((entry & address_mask) + (at & (page_size - 1))) : nullptr;
    };
    const auto move = [&](u8* page, usize length)
    {
        if constexpr (Write)
        {
            move_user_bytes(page, buffer, length);
        }
        else
        {
            move_user_bytes(buffer, page, length);
        }
    };
    if (size && size <= page_size)
    {
        auto* first = resolve(address);
        if (!first || !buffer)
        {
            return false;
        }
        const auto left = page_size - (address & (page_size - 1));
        if (size <= left)
        {
            move(first, size);
            return true;
        }
        auto* second = resolve(address + left);
        if (!second)
        {
            return false;
        }
        move(first, left);
        buffer += left;
        move(second, size - left);
        return true;
    }
    if ((size && !buffer) || !mapped_range(space, address, size, Write))
    {
        return false;
    }
    while (size)
    {
        const auto left = page_size - (address & (page_size - 1));
        const auto length = size < left ? size : left;
        auto* page = resolve(address);
        if (!page)
        {
            return false;
        }
        move(page, length);
        buffer += length;
        address += length;
        size -= length;
    }
    return true;
}

// These widths are fixed by the x86_64 Linux ABI. Keep the window and
// leaf checks, but return one bit and let the caller decide on recovery.
template <bool Write, usize Width>
static bool scalar_copy(const AddressSpace& space, uptr address, std::conditional_t<Write, const void*, void*> buffer)
{
    const smp::KernelWindow window(space.root);
    const auto* value = storage(space);
    return value
           && copy_pages<Write>(*value, address, static_cast<std::conditional_t<Write, const u8*, u8*>>(buffer), Width);
}

bool read_mask_word(const AddressSpace& space, uptr address, void* out)
{
    return scalar_copy<false, 8>(space, address, out);
}

bool write_mask_word(const AddressSpace& space, uptr address, const void* in)
{
    return scalar_copy<true, 8>(space, address, in);
}

bool write_clock_pair(const AddressSpace& space, uptr address, const void* in)
{
    return scalar_copy<true, 16>(space, address, in);
}

#if defined(OK_KERNEL_FREESTANDING)
std::byte* read_word_pair(const AddressSpace& space, uptr input, uptr output, void* word)
{
    if (!same_word_page(input, output) || !smp::in_kernel_window())
    {
        return nullptr;
    }
    auto* page = user_bytes(space, input - input % page_size, true);
    if (!page)
    {
        return nullptr;
    }
    __builtin_memcpy(word, page + input % page_size, sizeof(u64));
    return reinterpret_cast<std::byte*>(page + output % page_size);
}

bool write_poll_results(const AddressSpace& space, uptr address, std::span<const u16> events)
{
    const smp::KernelWindow window(space.root);
    return store_poll_results(address, events, [&](uptr at, usize) { return user_bytes(space, at, true); });
}
#endif

Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size)
{
    const smp::KernelWindow window(space.root);
    const auto* value = storage(space);
    return value && copy_pages<false>(*value, source, static_cast<u8*>(destination), size)
               ? Status::success()
               : Status::fault("user source range is not mapped readable memory");
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    const smp::KernelWindow window(space.root);
    const auto* value = storage(space);
    return value && copy_pages<true>(*value, destination, static_cast<const u8*>(source), size)
               ? Status::success()
               : Status::fault("user destination range is not mapped writable memory");
}

// The pointer outlives this call's window: the caller holds the owning mm
// or its own window (with_user_word) while it uses the word.
Result<u32*> user_word(const AddressSpace& space, uptr address, bool write)
{
    const smp::KernelWindow window(space.root);
    if (address % sizeof(u32))
    {
        return Status::invalid_argument("user word is misaligned");
    }
    auto* word = user_bytes(space, address, write);
    if (word == nullptr)
    {
        return Status::fault("user word is not mapped with the requested access");
    }
    return reinterpret_cast<u32*>(word);
}

const Trap* enter_pinned(AddressSpace& space, UserFrame& frame, uptr stack_top, u32* resident, Status& failure)
{
    if (!initialized)
    {
        failure = Status::not_initialized("native address space is unavailable");
        return nullptr;
    }
    auto& cpu = this_cpu();
    if (cpu.executing)
    {
        failure = Status::busy("this CPU is already executing native code");
        return nullptr;
    }
    // The caller opened this CPU's user window (begin_user), so the space
    // validated here is not freed before the window closes. A replacement
    // that marked it retiring first is refused here; the shared capture sees
    // the new space and the thread enters that one at its next dispatch.
    const auto* value = storage(space);
    if (value == nullptr)
    {
        failure = Status::not_initialized("native address space is unavailable");
        return nullptr;
    }
    const u64 code = lookup(*value, frame.pc);
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if (frame.sp <= user_begin || frame.sp > user_end)
    {
        failure = Status::fault("native user entry or stack pointer is invalid");
        return nullptr;
    }
    if ((frame.fs_base != 0 && (frame.fs_base < user_begin || frame.fs_base >= user_end))
        || (frame.gs_base != 0 && (frame.gs_base < user_begin || frame.gs_base >= user_end)))
    {
        failure = Status::fault("user TLS base lies outside the native user window");
        return nullptr;
    }
    if (!permits(code, false) || (code & no_execute) != 0)
    {
        failure = Status::not_found("native entry has no executable translation");
        return nullptr;
    }
    frame.flags = (frame.flags & 0x250fd5u) | 0x202u;
    uptr saved_mask;
    asm volatile("pushfq; pop %0; cli" : "=r"(saved_mask) : : "memory");
    const auto old_stack_top = cpu.tss.rsp[0];
    if (stack_top)
    {
        cpu.tss.rsp[0] = stack_top;
    }
    cpu.stack_top = cpu.tss.rsp[0];
    const auto old_root = read_cr3();
    // Before the interrupt service starts, the 8259 delivers the tick alone, to
    // the boot CPU; secondaries take only local interrupts then.
    const bool boot = cpu.logical == 0;
    cpu.kernel_fs = read_msr(0xc0000100);
    cpu.executing = true;
    const bool routed = !boot || interrupt::platform_irqs_started();
    const arch::x86::EntryPicMasks masks{routed, inb, outb};
    auto& timer = arch::x86::timers[cpu.logical];
    timer.arm(timer.user, false, !stack_top, static_cast<smp::CpuId>(cpu.logical));
    write_msr(0xc0000100, frame.fs_base);
    write_msr(0xc0000102, frame.gs_base); // GS_BASE after the swapgs to user mode.
    // Untagged, each CR3 load flushes every non-global translation. With
    // PCIDs, the space's PCID keeps its entries unless this CPU must drop
    // them, and the kernel's PCID 0 keeps its own across the entry.
    const bool tagged = cpu.tlb_tags.tagged();
    if (tagged)
    {
        const auto selection = cpu.tlb_tags.select(value->tlb.current());
        write_cr3(space.root | selection.tag | (selection.invalidate ? 0 : cr3_keep));
    }
    else
    {
        write_cr3(space.root);
    }
    ok_x86_execution_enter(&frame, resident);
    write_cr3(tagged ? old_root | cr3_keep : old_root);
    // Module code published while this CPU ran user code (SYSCALL does not serialize).
    arch::synchronize_published_code_on(static_cast<smp::CpuId>(cpu.logical));
    if (!stack_top || !timer.managed || cpu.last_trap.kind != TrapKind::syscall)
    {
        timer.cancel();
    }
    masks.restore(outb);
    cpu.executing = false;
    cpu.active_frame = nullptr;
    cpu.tss.rsp[0] = old_stack_top;
    cpu.resume_rsp = 0;
    cpu.user_rsp = 0;
    cpu.stack_top = old_stack_top;
    asm volatile("push %0; popfq" : : "r"(saved_mask) : "memory", "cc");
    return &cpu.last_trap;
}

Result<Trap> enter(AddressSpace& space, UserFrame& frame)
{
    Status failure;
    const auto* trap = enter_pinned(space, frame, 0, nullptr, failure);
    return trap ? Result<Trap>{*trap} : Result<Trap>{failure};
}

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& stack)
{
    return enter_batched(space, frame, stack, nullptr);
}

Result<Trap> enter_batched(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& stack, u32* resident)
{
    const auto top = stack.entry_top();
    if (!top)
    {
        return Status::invalid_argument("native entry requires a live owned kernel stack");
    }
    Status failure;
    const auto* trap = enter_pinned(space, frame, top, resident, failure);
    if (!trap)
    {
        return failure;
    }
    if (trap->kernel_stack_pointer && !stack.contains(trap->kernel_stack_pointer))
    {
        return Status::fault("privileged capture escaped the owned kernel stack");
    }
    return *trap;
}

extern "C" void ok_x86_execution_syscall(uptr capture)
{
    ok::smp::rcu_resume();
    this_cpu().last_trap = {TrapKind::syscall, 256, 0, 0, capture};
}

extern "C" void ok_x86_execution_trap(const SavedTrap* saved)
{
    ok::smp::rcu_resume();
    auto& cpu = this_cpu();
    auto& frame = *cpu.active_frame;
    __builtin_memcpy(frame.registers.data(), saved->registers, sizeof(saved->registers));
    frame.pc = saved->pc;
    frame.sp = saved->sp;
    frame.flags = saved->flags;
    uptr fault_address = 0;
    if (saved->vector == 14)
    {
        asm volatile("mov %%cr2, %0" : "=r"(fault_address));
    }
    const auto vector = saved->vector;
    cpu.last_trap = {
        vector == 256                                                      ? TrapKind::syscall
        : vector == ioapic::tick_vector() || vector == lapic::timer_vector ? TrapKind::timer
        : vector == 14                                                     ? TrapKind::page_fault
        : platform_vector(vector) || vector == lapic::ipi_vector || vector == lapic::spurious_vector
            ? TrapKind::interrupt
            : TrapKind::exception,
        static_cast<u32>(vector),
        saved->error,
        fault_address,
        reinterpret_cast<uptr>(saved)
    };
    // A device line routed to this CPU runs its top half here, on any CPU.
    if (vector != 256 && !complete_local(vector))
    {
        complete_irq(vector, interrupt::TimerWake::user);
    }
}

extern "C" [[noreturn]] void ok_x86_fatal_trap(uptr vector, uptr pc, uptr error)
{
    console("OK_NATIVE_KERNEL_FAULT vector=");
    console_hex(vector);
    console(" pc=");
    console_hex(pc);
    console(" error=");
    console_hex(error);
    console("\n");
    outb(0xf4, 0x11);
    for (;;)
    {
        asm volatile("cli; hlt" : : : "memory");
    }
}

#if defined(OK_LIBLINUX_NET)
bool domain_interrupt(uptr vector)
{
    if (platform_vector(vector))
    {
        complete_irq(vector);
        return vector == ioapic::tick_vector();
    }
    static_cast<void>(complete_local(vector));
    return vector == lapic::timer_vector;
}
#endif

// Interrupts the kernel takes in its explicit waits, on any CPU: the tick,
// device lines routed here, the local timer and IPIs. A secondary CPU's local
// timer ends its interrupt wait, as an IPI does (receive_ipi()).
extern "C" void ok_x86_execution_kernel_trap(const SavedTrap* saved)
{
    // Only maskable IRQs exclude both SWAPGS windows. Fault reporting
    // uses the saved frame and raw serial I/O without consulting GS.
    const auto vector = saved->vector;
    if (platform_vector(vector))
    {
        ok::smp::rcu_resume();
        ok_interrupt_wake();
        complete_irq(vector, interrupt::TimerWake::idle);
        return;
    }
    if (vector == lapic::timer_vector || vector == lapic::ipi_vector || vector == lapic::spurious_vector)
    {
        ok::smp::rcu_resume();
        if (vector != lapic::spurious_vector)
        {
            ok_interrupt_wake();
        }
        complete_local(vector);
        return;
    }
    ok_x86_fatal_trap(vector, saved->pc, saved->error);
}

} // namespace ok::arch::execution
