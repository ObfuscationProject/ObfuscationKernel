#include "../entry_fp.hpp"
#include "../untagged_spaces.hpp"
#if defined(OK_ARCH_SMP_START)
#include "../x86_64/ioapic.hpp"
#include "cpu_local.hpp"
#endif
#include "../installed_leaves.hpp"
#include "../user_walk.hpp"
#include "../x86_common/entry_pic.hpp"
#include "../x86_common/timer.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/arch/pci_window.hpp"
#include "ok/interrupt/platform.hpp"

#include <cstddef>

namespace ok::arch::execution
{
namespace
{
constexpr u64 present = 1;
constexpr u64 writable = 2;
constexpr u64 user = 4;
constexpr u64 uncached = 0x18; // PCD|PWT.
constexpr u64 no_execute = u64{1} << 63;
constexpr u64 address_mask = 0x000ffffffffff000ULL;
constexpr usize eax_slot = 7;
constexpr usize ebx_slot = 4;
constexpr usize ecx_slot = 6;
constexpr usize edx_slot = 5;
constexpr usize esi_slot = 1;
constexpr usize edi_slot = 0;
constexpr usize ebp_slot = 2;

struct alignas(page_size) Table
{
    u64 entries[512]{};
};

// Each space owns its fixed tables and one leaf table per 2 MiB of user
// window it maps, all from table storage.
struct Space
{
    Table* pdpt{};
    Table* directories[2]{};
    InstalledLeaves<0, 1024> tables{};

    u64& entry(usize index) const
    {
        return directories[index >> 9]->entries[index & 511];
    }
};

constinit UntaggedSpaces<Space> spaces;
namespace pc = arch::x86;
static_assert(pc::kernel_slot == 2 && pc::device_slot == 3);
// Device memory every address space reaches: the PCI driver windows and local APIC.
Table device_directory{};
constexpr auto pci_window = pci_driver_window<Architecture::i386>();
constexpr auto pci_spare_window = pci_driver_spare_window<Architecture::i386>();
static_assert(pci_window.base >> 30 == pci_spare_window.base >> 30, "both PCI windows share one page directory");
alignas(32) u64 kernel_pdpt[4]{};
bool initialized = false;
#if !defined(OK_ARCH_SMP_START)
bool executing = false;
Trap last_trap{};
#endif

struct [[gnu::packed]] DescriptorPointer
{
    u16 limit;
    uptr base;
};

#if !defined(OK_ARCH_SMP_START)
struct [[gnu::packed]] TaskState
{
    u32 previous{};
    u32 esp0{};
    u32 ss0{0x10};
    u32 reserved[22]{};
    u16 trap{};
    u16 io_bitmap_offset{sizeof(TaskState)};
};

static_assert(sizeof(TaskState) == 104);
#endif

struct [[gnu::packed]] InterruptGate
{
    u16 offset_low;
    u16 selector;
    u8 reserved;
    u8 attributes;
    u16 offset_high;
};

struct SavedTrap
{
    uptr registers[12];
    uptr vector;
    uptr error;
    uptr pc;
    uptr cs;
    uptr flags;
    uptr sp;
    uptr ss;
};

static_assert(sizeof(InterruptGate) == 8);
static_assert(offsetof(SavedTrap, vector) == 48);
static_assert(offsetof(SavedTrap, cs) == 60);
static_assert(offsetof(UserFrame, pc) == 128);
static_assert(offsetof(UserFrame, sp) == 132);
static_assert(offsetof(UserFrame, flags) == 136);
static_assert(offsetof(UserFrame, fp_state) == 160);
static_assert(alignof(UserFrame) >= 16);

#if defined(OK_ARCH_SMP_START)
extern "C" void ok_i386_trap_240();
extern "C" void ok_i386_fatal_task();
alignas(16) u8 fault_stacks[ok::smp::max_cpus][3][8192]{};
alignas(16) u8 secondary_interrupt_stacks[ok::smp::max_cpus - 1][16384]{};
#else
alignas(16) u64 gdt[8]{};
TaskState tss{};
#endif
alignas(16) InterruptGate idt[256]{};
alignas(16) u8 interrupt_stack[64 * 1024]{};

extern "C" void ok_i386_execution_enter(UserFrame*, u32*);
extern "C" void ok_i386_syscall_entry();
extern "C" void ok_i386_trap_239();
extern "C" void ok_i386_trap_255();
extern "C" const uptr ok_i386_execution_vectors[96];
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

namespace lapic = arch::x86::lapic;
using arch::x86::pc_timer;

u32 tick_vector()
{
#if defined(OK_ARCH_SMP_START)
    return arch::x86::ioapic::tick_vector();
#else
    return 32;
#endif
}

void complete_irq(uptr vector, interrupt::TimerWake wake = interrupt::TimerWake::idle)
{
#if defined(OK_ARCH_SMP_START)
    if (vector == lapic::ipi_vector)
    {
        lapic::end_of_interrupt();
        static_cast<void>(smp::receive_ipi());
        return;
    }
#endif
    if (vector == lapic::timer_vector)
    {
        lapic::end_of_interrupt();
        pc_timer().fired(wake);
        return;
    }
    if (vector < 32 || vector >= 96)
    {
        return;
    }
    if (vector == tick_vector())
    {
        pc_timer().fired(wake);
    }
    else if (interrupt::platform_irqs_started())
    {
        ok_interrupt_top_half(static_cast<interrupt::IrqLine>(vector - 32));
        return;
    }
#if defined(OK_ARCH_SMP_START)
    if (arch::x86::ioapic::active() || vector >= 64)
#else
    if (vector >= 64)
#endif
    {
        lapic::end_of_interrupt();
    }
    else
    {
        acknowledge_irq(vector);
    }
}

void install_gate(usize vector, uptr entry, u8 attributes = 0x8e)
{
    idt[vector] = {static_cast<u16>(entry), 0x08, 0, attributes, static_cast<u16>(entry >> 16)};
}

u64 data_descriptor(uptr base)
{
    return 0x00cff2000000ffffULL | (u64{base & 0xffffff} << 16) | (u64{base >> 24} << 56);
}

// A PAE walker can race a writer on a different CPU. CMPXCHG8B keeps
// the frame, present bit and NX bit together without borrowing the FPU.
u64 read_entry(u64& word)
{
#if defined(OK_ARCH_SMP_START)
    return __sync_val_compare_and_swap(&word, u64{0}, u64{0});
#else
    return word;
#endif
}

void write_entry(u64& word, u64 next)
{
#if defined(OK_ARCH_SMP_START)
    u64 old = read_entry(word);
    for (;;)
    {
        const u64 observed = __sync_val_compare_and_swap(&word, old, next);
        if (observed == old)
        {
            return;
        }
        old = observed;
    }
#else
    word = next;
#endif
}

Space* storage(const AddressSpace& space)
{
    return spaces.find(space);
}

u64 lookup(const AddressSpace& space, uptr address)
{
    if (address < user_begin || address >= user_end)
    {
        return 0;
    }
    const auto* value = storage(space);
    if (value == nullptr)
    {
        return 0;
    }
    const auto directory_entry = read_entry(value->entry(address >> 21));
    if ((directory_entry & (present | user)) != (present | user))
    {
        return 0;
    }
    auto* table = direct_pointer<Table>(directory_entry & address_mask);
    return read_entry(table->entries[(address >> 12) & 511]);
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
    if (value.directories[0] && value.directories[1])
    {
        value.tables.visit(
            [&](usize index)
            {
                auto& entry = value.entry(index);
                if (entry & present)
                {
                    auto* leaf = direct_pointer<Table>(entry & address_mask);
                    release_table(leaf, result);
                    entry = 0;
                }
            }
        );
    }
    release_table(value.directories[1], result);
    release_table(value.directories[0], result);
    release_table(value.pdpt, result);
    return result;
}

} // namespace

#if defined(OK_ARCH_SMP_START)
namespace x86
{
constinit CpuLocal ok_x86_cpu_locals[ok::smp::max_cpus]{};
static_assert(offsetof(CpuLocal, resume) == 8 && offsetof(CpuLocal, frame) == 12);
static_assert(offsetof(CpuLocal, fp) == 16 && offsetof(CpuLocal, kernel_fs) == 528);
constexpr u32 fatal_vectors[]{2, 8, 18};

void prepare_cpu(ok::smp::CpuId cpu, u32 apic)
{
    auto& state = ok_x86_cpu_locals[cpu];
    state = CpuLocal{};
    state.self = &state;
    state.logical = cpu;
    state.apic_id = apic;
    auto& gdt = state.gdt;
    auto& tss = state.tss;
    gdt[0] = 0;
    gdt[1] = 0x00cf9a000000ffffULL;
    gdt[2] = 0x00cf92000000ffffULL;
    gdt[3] = data_descriptor(0);
    gdt[4] = 0x00cffa000000ffffULL;
    const auto tss_address = reinterpret_cast<uptr>(&tss);
    gdt[5] =
        (sizeof(tss) - 1) | (u64{tss_address & 0xffffff} << 16) | (u64{0x89} << 40) | (u64{tss_address >> 24} << 56);
    gdt[6] = data_descriptor(0);
    gdt[7] = data_descriptor(0);
    tss.esp0 = reinterpret_cast<uptr>(interrupt_stack + sizeof(interrupt_stack));
    if (cpu)
    {
        auto& stack = secondary_interrupt_stacks[cpu - 1];
        tss.esp0 = reinterpret_cast<uptr>(stack + sizeof(stack));
    }
    gdt[8] = data_descriptor(reinterpret_cast<uptr>(&state)) & ~(u64{3} << 45);
    for (usize i = 0; i < 3; ++i)
    {
        auto& fault = state.faults[i];
        auto& stack = fault_stacks[cpu][i];
        fault.esp = reinterpret_cast<uptr>(stack + sizeof(stack)) - (fatal_vectors[i] == 8 ? 8 : 12);
        fault.cr3 = physical_address(kernel_pdpt);
        fault.eip = reinterpret_cast<uptr>(ok_i386_fatal_task);
        fault.eax = fatal_vectors[i];
        fault.gs = 0x40;
        const auto base = reinterpret_cast<uptr>(&fault);
        gdt[9 + i] = (sizeof(fault) - 1) | (u64{base & 0xffffff} << 16) | (u64{0x89} << 40) | (u64{base >> 24} << 56);
    }
}

void load_cpu(ok::smp::CpuId cpu)
{
    auto& gdt = ok_x86_cpu_locals[cpu].gdt;
    const DescriptorPointer gdtr{sizeof(gdt) - 1, reinterpret_cast<uptr>(gdt)};
    const DescriptorPointer idtr{sizeof(idt) - 1, reinterpret_cast<uptr>(idt)};
    asm volatile("lgdt %0; mov $0x28, %%ax; ltr %%ax; mov $0x40, %%ax; mov %%ax, %%gs; lidt %1"
                 :
                 : "m"(gdtr), "m"(idtr)
                 : "eax", "memory");
}
} // namespace x86

extern "C" [[noreturn]] void ok_i386_fatal(u32 vector)
{
    console("OK_NATIVE_KERNEL_FAULT vector=");
    console_hex(vector);
    console("\n");
    outb(0xf4, 0x11);
    for (;;)
    {
        asm volatile("cli; hlt");
    }
}
#else
extern "C"
{
    uptr ok_i386_execution_resume_esp = 0;
    UserFrame* ok_i386_execution_active_frame = nullptr;
    alignas(16) u8 ok_i386_execution_kernel_fp[512]{};
    u16 ok_i386_execution_kernel_fs = 0;
    u16 ok_i386_execution_kernel_gs = 0;
}
#endif

bool supported() noexcept
{
    return true;
}

Status release_idle_tables() noexcept
{
    return spaces.release_idle();
}

OwnershipReport ownership_report() noexcept
{
    OwnershipReport report{};
#if defined(OK_ARCH_SMP_START)
    for (const auto& state : x86::ok_x86_cpu_locals)
    {
        report.executing |= state.executing || state.frame || state.resume;
    }
#else
    report.executing = executing || ok_i386_execution_active_frame != nullptr || ok_i386_execution_resume_esp != 0;
#endif
    spaces.each(
        [&](const Space& value, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += 3 + value.tables.size();
            if (!value.pdpt || !value.directories[0] || !value.directories[1] || root != physical_address(value.pdpt))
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
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1u), "c"(0u));
    constexpr u32 required = (1u << 6) | (1u << 24) | (1u << 25) | (1u << 26);
    if ((d & required) != required)
    {
        return Status::unsupported("i386 native execution requires PAE, FXSR and SSE2");
    }
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0u));
    if (a < 0x80000001u)
    {
        return Status::unsupported("i386 native execution requires NX pages");
    }
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0u));
    if ((d & (1u << 20)) == 0)
    {
        return Status::unsupported("i386 native execution requires NX pages");
    }

    uptr cr0, cr4;
    asm volatile("mov %%cr0, %0; mov %%cr4, %1" : "=r"(cr0), "=r"(cr4));
    const auto* boot = direct_pointer<const u64>(read_cr3());
    if (!(cr0 & (1u << 31)) || !(cr4 & (1u << 5)) || boot[0] || boot[1] || !(boot[pc::kernel_slot] & present))
    {
        return Status::unsupported("i386 native initialization requires the supervisor PAE bootstrap");
    }
    uptr saved_flags;
    asm volatile("pushfl; pop %0; cli" : "=r"(saved_flags) : : "memory");
    kernel_pdpt[pc::kernel_slot] = boot[pc::kernel_slot];
    for (const auto window : {pci_window, pci_spare_window})
    {
        for (u64 at = window.base; at < window.base + window.size; at += u64{1} << 21)
        {
            device_directory.entries[(at >> 21) & 511] = at | present | writable | uncached | 0x80 | no_execute;
        }
    }
    static_assert(lapic::base >> 30 == pci_window.base >> 30);
    device_directory.entries[(lapic::base >> 21) & 511] =
        lapic::base | present | writable | uncached | 0x80 | no_execute;
#if defined(OK_ARCH_SMP_START)
    constexpr auto io = arch::x86::IoApic::window_begin;
    device_directory.entries[(io >> 21) & 511] = io | present | writable | uncached | 0x80 | no_execute;
#endif
    kernel_pdpt[pci_window.base >> 30] = physical_address(&device_directory) | present;
    cr4 |= (1u << 9) | (1u << 10);
    asm volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
    write_msr(0xc0000080, read_msr(0xc0000080) | 0x800);
    write_cr3(physical_address(kernel_pdpt));
    cr0 = (cr0 | (1u << 1)) & ~((1u << 2) | (1u << 3));
    asm volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");

#if !defined(OK_ARCH_SMP_START)
    gdt[0] = 0;
    gdt[1] = 0x00cf9a000000ffffULL;
    gdt[2] = 0x00cf92000000ffffULL;
    gdt[3] = data_descriptor(0);
    gdt[4] = 0x00cffa000000ffffULL;
    const auto tss_address = reinterpret_cast<uptr>(&tss);
    gdt[5] =
        (sizeof(tss) - 1) | (u64{tss_address & 0xffffff} << 16) | (u64{0x89} << 40) | (u64{tss_address >> 24} << 56);
    gdt[6] = data_descriptor(0);
    gdt[7] = data_descriptor(0);
    tss.esp0 = reinterpret_cast<uptr>(interrupt_stack + sizeof(interrupt_stack));
    const DescriptorPointer gdtr{sizeof(gdt) - 1, reinterpret_cast<uptr>(gdt)};
    asm volatile("lgdt %0; mov $0x28, %%ax; ltr %%ax" : : "m"(gdtr) : "eax", "memory");

#endif
    for (usize i = 0; i < 256; ++i)
    {
        install_gate(i, reinterpret_cast<uptr>(ok_i386_trap_255));
    }
    for (usize i = 0; i < 96; ++i)
    {
        install_gate(i, ok_i386_execution_vectors[i], i == 3 || i == 4 ? 0xee : 0x8e);
    }
    install_gate(lapic::timer_vector, reinterpret_cast<uptr>(ok_i386_trap_239));
    install_gate(128, reinterpret_cast<uptr>(ok_i386_syscall_entry), 0xee);
#if defined(OK_ARCH_SMP_START)
    install_gate(lapic::ipi_vector, reinterpret_cast<uptr>(ok_i386_trap_240));
    for (usize i = 0; i < 3; ++i)
    {
        idt[x86::fatal_vectors[i]] = {0, static_cast<u16>((9 + i) * 8), 0, 0x85, 0};
    }
    x86::prepare_cpu(0, 0);
    x86::load_cpu(0);
    x86::gs_ready = true;
#else
    const DescriptorPointer idtr{sizeof(idt) - 1, reinterpret_cast<uptr>(idt)};
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
#endif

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
    asm volatile("push %0; popfl" : : "r"(saved_flags) : "memory", "cc");
    return Status::success();
}

Result<AddressSpace> create_space(MappingView mappings)
{
    if (!initialized)
    {
        return Status::not_initialized("native execution backend is not initialized");
    }
    if (!admit_mappings<false>(mappings, admissible))
    {
        return Status::invalid_argument("invalid native user mapping directory or permissions");
    }
    auto entry = spaces.acquire();
    if (!entry)
    {
        return entry.status();
    }
    auto& value = entry.value()->space;
    auto fail = [&](Status status)
    {
        static_cast<void>(release_tables(value));
        static_cast<void>(spaces.release(value));
        return status;
    };
    for (Table** table : {&value.pdpt, &value.directories[0], &value.directories[1]})
    {
        auto allocated = allocate_table();
        if (!allocated)
        {
            return fail(allocated.status());
        }
        *table = allocated.value();
    }
    for (usize i = 0; i < 2; ++i)
    {
        value.pdpt->entries[i] = physical_address(value.directories[i]) | present;
    }
    value.pdpt->entries[pc::kernel_slot] = kernel_pdpt[pc::kernel_slot];
    value.pdpt->entries[pc::device_slot] = kernel_pdpt[pc::device_slot];
    auto open = [&](usize index) -> Result<u64*>
    {
        auto& directory_entry = value.entry(index);
        if ((directory_entry & present) == 0)
        {
            auto table = allocate_table();
            if (!table)
            {
                return table.status();
            }
            write_entry(directory_entry, physical_address(table.value()) | present | writable | user);
            value.tables.add(index);
        }
        return &direct_pointer<Table>(directory_entry & address_mask)->entries[0];
    };
    if (auto status = build_leaves<false, 1024>(mappings, open, leaf_entry); !status)
    {
        return fail(status);
    }
    spaces.publish(*entry.value(), physical_address(value.pdpt));
    return spaces.handle(*entry.value());
}

Status protect(const AddressSpace& space, MappingView mappings)
{
    for (const auto& mapping : mappings)
    {
        if (mapping.flags != 0)
        {
            if (auto status = remap(space, mapping); !status)
            {
                return status;
            }
        }
    }
    return Status::success();
}

#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)
Reference sample_reference(const AddressSpace& space, uptr address)
{
    auto* value = storage(space);
    if (!value || address < user_begin || address >= user_end)
    {
        return Reference::recent;
    }
    const auto directory = read_entry(value->entry(address >> 21));
    if (!(directory & present))
    {
        return Reference::recent;
    }
    auto* leaf = &direct_pointer<Table>(directory & address_mask)->entries[(address >> 12) & 511];
    const auto old = read_entry(*leaf);
    if (!(old & 1))
    {
        return Reference::recent;
    }
    if (!(old & u64{32}))
    {
        return Reference::cold;
    }
    write_entry(*leaf, old & ~u64{32});
    drain_translation(space.root);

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
#if defined(OK_ARCH_SMP_START)
    auto& executing = x86::this_cpu().executing;
#endif
    if (executing)
    {
        return Status::busy("cannot remap an address space during native execution");
    }
    if (!admissible(mapping) || mapping.flags == 0)
    {
        return Status::invalid_argument("invalid native user-page remap");
    }
    const auto directory_entry = read_entry(value->entry(mapping.virtual_address >> 21));
    if ((directory_entry & present) == 0)
    {
        return Status::not_found("native user page has no translation");
    }
    auto& entry = direct_pointer<Table>(directory_entry & address_mask)->entries[(mapping.virtual_address >> 12) & 511];
    if ((entry & present) == 0)
    {
        return Status::not_found("native user page has no translation");
    }
#if defined(OK_ARCH_SMP_START)
    write_entry(entry, 0);
    drain_translation(space.root);
#endif
    write_entry(entry, leaf_entry(mapping));
    return Status::success();
}

Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
#if defined(OK_ARCH_SMP_START)
    auto& executing = x86::this_cpu().executing;
#endif
    if (executing)
    {
        return Status::busy("cannot update an address space during native execution");
    }

    struct Tables
    {
        uptr root;
        Space& value;
        StagedTables<Table> staged{};

        void install(usize index, Table* table)
        {
            write_entry(value.entry(index), physical_address(table) | present | writable | user);
            value.tables.add(index);
            cursor.installed();
        }

        LeafCursor<u64, 512> cursor{};

        u64* leaf(uptr address)
        {
            return cursor.get(
                address,
                [&](uptr base) -> u64*
                {
                    const auto entry = read_entry(value.entry(base >> 21));
                    return (entry & present) ? direct_pointer<Table>(entry & address_mask)->entries : nullptr;
                }
            );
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
            const usize index = page.virtual_address >> 21;
            auto* entry = leaf(page.virtual_address);
            if (!entry)
            {
                return staged.stage(index, allocate_table);
            }
            return !described && (read_entry(*entry) & present)
                       ? Status::already_exists("user page has a translation no record describes")
                       : Status{};
        }

        void write(const PageMapping& page)
        {
            write_entry(*leaf(page.virtual_address), leaf_entry(page));
        }

        void clear(uptr address)
        {
            write_entry(*leaf(address), 0);
        }

        void settle()
        {
            drain_translation(root);
        }

        void publish()
        {
        }
    };

    return update_tables(previous, next, Tables{space.root, *value});
}

// The device mapping owner drains readers after dropping its mapping lock.
Status insert_device_page(const AddressSpace& space, const PageMapping& page)
{
    auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_found("native address-space handle is stale");
    }
    if (!admissible(page) || page.flags == 0)
    {
        return Status::invalid_argument("invalid driver-backed user page");
    }
    auto& directory_entry = value->entry(page.virtual_address >> 21);
    if ((directory_entry & present) == 0)
    {
        auto table = allocate_table();
        if (!table)
        {
            return table.status();
        }
        write_entry(directory_entry, physical_address(table.value()) | present | writable | user);
        value->tables.add(page.virtual_address >> 21);
    }
    auto& entry = direct_pointer<Table>(directory_entry & address_mask)->entries[(page.virtual_address >> 12) & 511];
    if (entry & present)
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
    write_entry(entry, leaf_entry(page));
    return Status::success();
}

Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages)
{
    auto* value = storage(space);
    if (value == nullptr || address < user_begin || address >= user_end || pages > (user_end - address) / page_size)
    {
        return usize{0};
    }
    usize cleared = 0;
    for (usize index = 0; index < pages; ++index)
    {
        const uptr page = address + index * page_size;
        const auto directory_entry = read_entry(value->entry(page >> 21));
        if ((directory_entry & present) == 0)
        {
            continue;
        }
        auto& entry = direct_pointer<Table>(directory_entry & address_mask)->entries[(page >> 12) & 511];
        if ((entry & present) == 0)
        {
            continue;
        }
        write_entry(entry, 0);
        ++cleared;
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
#if defined(OK_ARCH_SMP_START)
    auto& executing = x86::this_cpu().executing;
#endif
    if (executing)
    {
        return Status::busy("cannot destroy an address space during native execution");
    }
#if defined(OK_ARCH_SMP_START)
    if (auto status = spaces.retire(*value); !status)
    {
        return status;
    }
    drain_translation(space.root);
#endif
    const auto released = release_tables(*value);
    const auto retired = spaces.release(*value);
    space = {};
    return !released ? released : retired;
}

UserFrame initial_frame(uptr entry, uptr stack)
{
    UserFrame frame{};
    frame.pc = entry;
    frame.sp = stack;
    frame.flags = 0x202;
    frame.registers[8] = 0x3b;
    frame.registers[9] = 0x33;
    frame.registers[10] = 0x1b;
    frame.registers[11] = 0x1b;
    frame.registers[12] = 0x1b; // SS selector; frame.sp stores the architectural ESP.
    frame.fp_state[0] = 0x7f;   // x87 reset control word 0x037f.
    frame.fp_state[1] = 0x03;
    frame.fp_state[24] = 0x80; // MXCSR reset state 0x1f80.
    frame.fp_state[25] = 0x1f;
    return frame;
}

Syscall syscall(const UserFrame& frame)
{
    return {
        frame.registers[eax_slot],
        {frame.registers[ebx_slot],
         frame.registers[ecx_slot],
         frame.registers[edx_slot],
         frame.registers[esi_slot],
         frame.registers[edi_slot],
         frame.registers[ebp_slot]}
    };
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[eax_slot] = static_cast<uptr>(value);
}

#if defined(OK_ARCH_SMP_START)
static bool live_space(const AddressSpace& space)
{
    return spaces.find(space) != nullptr;
}

static Translation translation(const AddressSpace& space, uptr address)
{
    const auto entry = lookup(space, address);
    return {ram_base + static_cast<uptr>(entry & address_mask), permits(entry, false) ? unsigned(entry & 3) : 0u};
}

#else
bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    if (storage(space) == nullptr)
    {
        return false;
    }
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

Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size)
{
    if ((size != 0 && destination == nullptr) || !user_range(space, source, size))
    {
        return Status::fault("user source range is not mapped readable memory");
    }
    auto* out = static_cast<u8*>(destination);
    while (size != 0)
    {
        const auto offset = source & (page_size - 1);
        const auto length = size < page_size - offset ? size : page_size - offset;
        const auto* in = direct_pointer<const u8>((lookup(space, source) & address_mask) + offset);
        bulk::move(out, in, length);
        out += length;
        source += length;
        size -= length;
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    if ((size != 0 && source == nullptr) || !user_range(space, destination, size, true))
    {
        return Status::fault("user destination range is not mapped writable memory");
    }
    const auto* in = static_cast<const u8*>(source);
    while (size != 0)
    {
        const auto offset = destination & (page_size - 1);
        const auto length = size < page_size - offset ? size : page_size - offset;
        auto* out = direct_pointer<u8>((lookup(space, destination) & address_mask) + offset);
        bulk::move(out, in, length);
        in += length;
        destination += length;
        size -= length;
    }
    return Status::success();
}

Result<u32*> user_word(const AddressSpace& space, uptr address, bool write)
{
    if (address % sizeof(u32))
    {
        return Status::invalid_argument("user word is misaligned");
    }
    if (!user_range(space, address, sizeof(u32), write))
    {
        return Status::fault("user word is not mapped with the requested access");
    }
    return direct_pointer<u32>((lookup(space, address) & address_mask) + (address & (page_size - 1)));
}
#endif

static Result<Trap> enter_impl(AddressSpace& space, UserFrame& frame, uptr stack_top, u32* resident = nullptr)
{
    if (!initialized || storage(space) == nullptr)
    {
        return Status::not_initialized("native address space is unavailable");
    }
#if defined(OK_ARCH_SMP_START)
    auto& executing = x86::this_cpu().executing;
#endif
    if (executing)
    {
        return Status::busy("this CPU is already executing native code");
    }
    const auto code = lookup(space, frame.pc);
    if (!permits(code, false) || (code & no_execute) != 0)
    {
        return Status::fault("native user entry has invalid permissions");
    }
    for (usize i = 8; i < 12; ++i)
    {
        const auto selector = frame.registers[i] & 0xffff;
        if (selector > 3 && selector != 0x1b && selector != 0x23 && selector != 0x33 && selector != 0x3b)
        {
            return Status::fault("invalid native user segment selector");
        }
    }
    const auto stack_selector = frame.registers[12] & 0xffff;
    if (stack_selector != 0x1b && stack_selector != 0x33 && stack_selector != 0x3b)
    {
        return Status::fault("invalid native user stack selector");
    }
    const auto stack_base = stack_selector == 0x33 ? frame.fs_base : stack_selector == 0x3b ? frame.gs_base : 0;
    const auto stack_address = frame.sp + stack_base;
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if (stack_address < frame.sp || stack_address <= user_begin || stack_address > user_end)
    {
        return Status::fault("native user stack lies outside the user window");
    }
    if ((frame.fs_base != 0 && (frame.fs_base < user_begin || frame.fs_base >= user_end))
        || (frame.gs_base != 0 && (frame.gs_base < user_begin || frame.gs_base >= user_end)))
    {
        return Status::fault("user TLS base lies outside the native user window");
    }
    frame.flags = (frame.flags & 0x250fd5u) | 0x202u;
    uptr saved_mask;
    asm volatile("pushfl; pop %0; cli" : "=r"(saved_mask) : : "memory");
#if defined(OK_ARCH_SMP_START)
    auto& state = x86::this_cpu();
    auto& gdt = state.gdt;
    auto& tss = state.tss;
    auto& last_trap = state.last_trap;
#endif
    const auto old_stack_top = tss.esp0;
    if (stack_top)
    {
        tss.esp0 = stack_top;
    }
    const auto old_root = read_cr3();
#if defined(OK_ARCH_SMP_START)
    asm volatile("mov %%fs, %0" : "=m"(state.kernel_fs));
#else
    asm volatile("mov %%fs, %0; mov %%gs, %1" : "=m"(ok_i386_execution_kernel_fs), "=m"(ok_i386_execution_kernel_gs));
#endif
    executing = true;
#if defined(OK_ARCH_SMP_START)
    const bool routed = state.logical != 0 || interrupt::platform_irqs_started();
#else
    const bool routed = interrupt::platform_irqs_started();
#endif
    const arch::x86::EntryPicMasks masks{routed, inb, outb};
    pc_timer().arm(pc_timer().user, false, !stack_top);
    gdt[6] = data_descriptor(frame.fs_base);
    gdt[7] = data_descriptor(frame.gs_base);
    write_cr3(space.root);
    ok_i386_execution_enter(&frame, resident);
    write_cr3(old_root);
    if (!stack_top || !pc_timer().managed || last_trap.kind != TrapKind::syscall)
    {
        pc_timer().cancel();
    }
    masks.restore(outb);
    executing = false;
    tss.esp0 = old_stack_top;
#if defined(OK_ARCH_SMP_START)
    state.frame = nullptr;
    state.resume = 0;
#else
    ok_i386_execution_active_frame = nullptr;
    ok_i386_execution_resume_esp = 0;
#endif
    asm volatile("push %0; popfl" : : "r"(saved_mask) : "memory", "cc");
    return last_trap;
}

Result<Trap> enter(AddressSpace& space, UserFrame& frame)
{
    return enter_impl(space, frame, 0);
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
    auto result = enter_impl(space, frame, top, resident);
    if (result && result.value().kernel_stack_pointer && !stack.contains(result.value().kernel_stack_pointer))
    {
        return Status::fault("privileged capture escaped the owned kernel stack");
    }
    return result;
}

extern "C" void ok_i386_execution_trap(const SavedTrap* saved)
{
#if defined(OK_ARCH_SMP_START)
    smp::rcu_resume();
    auto& frame = *x86::this_cpu().frame;
    auto& last_trap = x86::this_cpu().last_trap;
#else
    auto& frame = *ok_i386_execution_active_frame;
#endif
    for (usize i = 0; i < 12; ++i)
    {
        frame.registers[i] = saved->registers[i];
    }
    frame.registers[12] = saved->ss;
    frame.pc = saved->pc;
    frame.sp = saved->sp;
    frame.flags = saved->flags;
    uptr fault_address = 0;
    if (saved->vector == 14)
    {
        asm volatile("mov %%cr2, %0" : "=r"(fault_address));
    }
    last_trap = {
        saved->vector == 128                                                     ? TrapKind::syscall
        : saved->vector == tick_vector() || saved->vector == lapic::timer_vector ? TrapKind::timer
        : saved->vector == 14                                                    ? TrapKind::page_fault
        : (saved->vector >= 32 && saved->vector < 96) || saved->vector == lapic::ipi_vector
                || saved->vector == lapic::spurious_vector
            ? TrapKind::interrupt
            : TrapKind::exception,
        static_cast<u32>(saved->vector),
        saved->error,
        fault_address,
        reinterpret_cast<uptr>(saved)
    };
    complete_irq(saved->vector, interrupt::TimerWake::user);
}

extern "C" void ok_i386_execution_kernel_trap(const SavedTrap* saved)
{
#if defined(OK_ARCH_SMP_START)
    smp::rcu_resume();
#endif
    if (saved->vector == lapic::spurious_vector && arch::x86::local_hz)
    {
        return;
    }
    if ((saved->vector >= 32 && saved->vector < 96) || saved->vector == lapic::timer_vector
        || saved->vector == lapic::ipi_vector)
    {
        ok_interrupt_wake();
        complete_irq(saved->vector);
        return;
    }
    console("OK_NATIVE_KERNEL_FAULT vector=");
    console_hex(saved->vector);
    console(" pc=");
    console_hex(saved->pc);
    console(" error=");
    console_hex(saved->error);
    console("\n");
    outb(0xf4, 0x11);
    for (;;)
    {
        asm volatile("cli; hlt" : : : "memory");
    }
}

} // namespace ok::arch::execution
