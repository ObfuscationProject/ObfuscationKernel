#include "../../boot/pci.hpp"
#include "../arm_common/gicv2.hpp"
#include "../entry_fp.hpp"
#include "../installed_leaves.hpp"
#include "../tlb_tags.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/kernel_work.hpp"
#include "secondary.hpp"

#include <cstddef>

namespace ok::arch::execution
{

// Everything one entry owns lives in its CPU's block, which TPIDR_EL1 names
// on every CPU; tables, vectors and the timer period are shared and fixed
// once initialize() ran. NativeInstructions<aarch64>::cpu_index() reads `cpu`.
struct alignas(64) CpuBlock
{
    u32 cpu{};
    uptr resume_sp{};
    // SP_EL1 while user code runs: the owned entry stack, or CPU 0's
    // interrupt stack for an unowned diagnostic entry.
    uptr stack_top{};
    UserFrame* active_frame{};
    bool executing{};
    Trap last_trap{};
    alignas(64) u8 kernel_fp[512]{};
    // The ASIDs this CPU gives user spaces.
    detail::CpuTlbTags tlb_tags{};
};

static_assert(offsetof(CpuBlock, cpu) == 0);
static_assert(offsetof(CpuBlock, resume_sp) == 8);
static_assert(offsetof(CpuBlock, stack_top) == 16);
static_assert(offsetof(CpuBlock, active_frame) == 24);
static_assert(offsetof(CpuBlock, kernel_fp) == 128);

extern "C"
{
    constinit CpuBlock ok_aarch64_cpu_blocks[ok::smp::max_cpus]{};
}

namespace
{
constexpr u64 valid = 1;
constexpr u64 table_or_page = 3;
constexpr u64 user_access = 1u << 6;
constexpr u64 read_only = 1u << 7;
constexpr u64 normal_memory = (1u << 2) | (3u << 8);
constexpr u64 accessed = 1u << 10;
constexpr u64 not_global = 1u << 11;
constexpr u64 privileged_xn = u64{1} << 53;
constexpr u64 user_xn = u64{1} << 54;
constexpr u64 address_mask = 0x0000fffffffff000ULL;
constexpr uptr ram_begin = 0x40000000;
constexpr uptr ram_end = 0x80000000;
constexpr u32 timer_irq = arm::GicV2::timer_ppi;
// 39-bit VA, 4 KiB granule, inner-shareable WBWA tables, 40-bit physical
// addresses, and TTBR1 disabled. The kernel identity maps QEMU virt RAM and MMIO.
// TTBR0 holds the ASID (A1 clear). Each CPU sets TCR.AS (16-bit ASIDs) from
// its own ID_AA64MMFR0_EL1, so a CPU never sets a RES0 bit or reports a width
// it does not use.
constexpr u64 tcr = 25 | (u64{1} << 8) | (u64{1} << 10) | (u64{3} << 12) | (u64{1} << 23) | (u64{2} << 32);
constexpr u64 tcr_asid16 = u64{1} << 36;
constexpr unsigned ttbr_asid_shift = 48;
// Attr0 Device-nGnRnE (kernel MMIO blocks), Attr1 Normal WBWA (RAM and user
// pages), Attr2 Normal non-cacheable and Attr3 Device-nGnRE (the kernel
// mapping window's write-combining and uncached pages, ok/arch/kernel_mappings.hpp).
constexpr u64 mair = 0x0444ff00;
constexpr u64 fp_control = u64{3} << 20;
// A secondary CPU's SCTLR_EL1 is UNKNOWN at reset, so it is written whole: the
// MMU and both caches, stack alignment checks, EL0 WFI/WFE untrapped as the
// boot CPU's reset value has them, and the ARMv8.0 RES1 bits.
constexpr u64 secondary_control = (u64{1} << 0) | (u64{1} << 2) | (u64{1} << 3) | (u64{1} << 4) | (u64{1} << 12)
                                  | (u64{1} << 16) | (u64{1} << 18) | (u64{1} << 11) | (u64{1} << 20) | (u64{1} << 22)
                                  | (u64{1} << 23) | (u64{1} << 28) | (u64{1} << 29);

struct alignas(page_size) Table
{
    u64 entries[512]{};
};

// Each space owns a root and a directory table and one leaf table per 2 MiB of
// user window it maps, all from table storage.
struct Space
{
    Table* root{};
    Table* directory{};
    InstalledLeaves<> tables{};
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
// Kernel-only low MMIO uses ASID 0. RAM and the mapping windows are global.
Table kernel_root{};
Table kernel_directory{};
// The kernel mapping window (ok/arch/kernel_mappings.hpp): root entry 2,
// shared by the kernel root and every space, 64 MiB of 4 KiB pages.
constexpr usize window_tables = 32;
Table window_directory{};
Table ecam_directory{};
Table window_tables_storage[window_tables]{};
bool initialized = false;
// The kernel's own translation (kernel_root, MMU and caches on) is enabled.
bool kernel_translation = false;
u64 timer_period = 0;
alignas(16) u8 interrupt_stack[64 * 1024]{};

CpuBlock& this_cpu()
{
    uptr block;
    asm("mrs %0, tpidr_el1" : "=r"(block));
    return *reinterpret_cast<CpuBlock*>(block);
}

extern "C" void ok_arm_execution_enter(UserFrame*, u32*);
extern "C" void ok_arm_execution_vectors();
extern "C" void ok_platform_console_write_char(char);

static_assert(offsetof(UserFrame, pc) == 256);
static_assert(offsetof(UserFrame, sp) == 264);
static_assert(offsetof(UserFrame, flags) == 272);
static_assert(offsetof(UserFrame, fs_base) == 280);
static_assert(offsetof(UserFrame, gs_base) == 288);
static_assert(offsetof(UserFrame, fp_state) == 304);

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

void select_root(uptr root)
{
    asm volatile("dsb ishst; msr ttbr0_el1, %0; isb; tlbi vmalle1is; dsb ish; isb" : : "r"(root) : "memory");
}

// This CPU's ID_AA64MMFR0_EL1.ASIDBits: 2 means 16-bit ASIDs, 0 the 8-bit
// minimum.
u32 asid_bits()
{
    u64 features;
    asm volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(features));
    return ((features >> 4) & 15) == 2 ? 16 : 8;
}

u64 translation_control(u32 bits)
{
    return tcr | (bits == 16 ? tcr_asid16 : 0);
}

// This CPU's user translation for one entry. The ASID's stale entries go
// first, while TTBR0 still selects the kernel's ASID 0, so no walk can refill
// them in between; the switch itself invalidates nothing.
void select_user_root(uptr root, detail::TlbSelection selection)
{
    const u64 asid = u64{selection.tag} << ttbr_asid_shift;
    if (selection.invalidate)
    {
        asm volatile("tlbi aside1, %0; dsb nsh" : : "r"(asid) : "memory");
    }
    asm volatile("dsb ishst; msr ttbr0_el1, %0; isb" : : "r"(root | asid) : "memory");
}

void select_kernel_root()
{
    asm volatile("msr ttbr0_el1, %0; isb" : : "r"(reinterpret_cast<uptr>(&kernel_root)) : "memory");
}

void populate_kernel()
{
    auto& root = kernel_root;
    auto& directory = kernel_directory;
    root.entries[0] = reinterpret_cast<uptr>(&directory) | table_or_page;
    root.entries[1] = ram_begin | valid | normal_memory | accessed | user_xn;
    // Never let a cached device block match the same VA under a user ASID.
    constexpr usize mmio_end = 0x10000000;
    for (usize i = 0; i < mmio_end / (2 * 1024 * 1024); ++i)
    {
        directory.entries[i] = i * 2 * 1024 * 1024 | valid | accessed | not_global | privileged_xn | user_xn;
    }
    // The kernel mapping window's shared directory, in every root.
    for (usize i = 0; i < window_tables; ++i)
    {
        window_directory.entries[i] = reinterpret_cast<uptr>(&window_tables_storage[i]) | table_or_page;
    }
    root.entries[2] = reinterpret_cast<uptr>(&window_directory) | table_or_page;
    if (boot::pci_hosts.count)
    {
        const auto& host = boot::pci_hosts.hosts[0];
        const u64 start = host.ecam & ~u64{0x1fffff};
        for (u64 at = start; at < host.ecam + host.config_size(); at += 0x200000)
        {
            ecam_directory.entries[(at - start) >> 21] = at | valid | accessed | privileged_xn | user_xn;
        }
        root.entries[3] = reinterpret_cast<uptr>(&ecam_directory) | table_or_page;
    }
}

Space* storage(const AddressSpace& space)
{
    return spaces.find(space);
}

// The leaf word of a user page whose directory entry exists, else nullptr.
u64* leaf_word(const Space& value, uptr address)
{
    const auto directory_entry = load_directory_entry(value.directory->entries[(address >> 21) & 511]);
    if ((directory_entry & table_or_page) != table_or_page)
    {
        return nullptr;
    }
    return &reinterpret_cast<Table*>(directory_entry & address_mask)->entries[(address >> 12) & 511];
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
    auto* entry = leaf_word(*value, address);
    return entry ? std::atomic_ref<u64>{*entry}.load(std::memory_order_acquire) : 0;
}

bool permits(u64 entry, bool write)
{
    return (entry & (table_or_page | user_access)) == (table_or_page | user_access)
           && (!write || (entry & read_only) == 0);
}

bool admissible(const PageMapping& mapping)
{
    if (mapping.deferred)
    {
        return mapping.reservation();
    }
    return mapping.virtual_address >= user_begin && mapping.virtual_address < user_end
           && (mapping.virtual_address & (page_size - 1)) == 0 && mapping.physical_address >= ram_begin
           && mapping.physical_address < ram_end && (mapping.physical_address & (page_size - 1)) == 0
           && (mapping.flags == 0 || (mapping.flags & page_read) != 0)
           && (mapping.flags & ~(page_read | page_write | page_execute)) == 0
           && (mapping.flags & (page_write | page_execute)) != (page_write | page_execute);
}

u64 leaf_entry(const PageMapping& mapping)
{
    u64 entry =
        mapping.physical_address | table_or_page | normal_memory | accessed | not_global | user_access | privileged_xn;
    if ((mapping.flags & page_write) == 0)
    {
        entry |= read_only;
    }
    if ((mapping.flags & page_execute) == 0)
    {
        entry |= user_xn;
    }
    return entry;
}

// The table walker uses physical addresses. Keep its tables in identity-mapped RAM.
Result<Table*> allocate_table()
{
    auto page = allocate_table_pages(1);
    if (!page)
    {
        return page.status();
    }
    if (page.value() < ram_begin || page.value() >= ram_end)
    {
        static_cast<void>(release_table_pages(page.value(), 1));
        return Status::unsupported("native table storage lies outside supervisor RAM");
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

// Release user leaves before the fixed tables and report the first failure.
Status release_tables(Space& value)
{
    Status result{};
    if (value.directory)
    {
        value.tables.visit(
            [&](usize index)
            {
                if (auto& entry = value.directory->entries[index]; (entry & table_or_page) == table_or_page)
                {
                    auto* leaf = reinterpret_cast<Table*>(entry & address_mask);
                    release_table(leaf, result);
                    entry = 0;
                }
            }
        );
    }
    release_table(value.directory, result);
    release_table(value.root, result);
    return result;
}

void clean_code(uptr address)
{
    u64 cache_type;
    asm volatile("mrs %0, ctr_el0" : "=r"(cache_type));
    const auto stride = usize{4} << ((cache_type >> 16) & 15);
    for (usize offset = 0; offset < page_size; offset += stride)
    {
        asm volatile("dc cvau, %0" : : "r"(address + offset) : "memory");
    }
}
} // namespace

bool supported() noexcept
{
    return true;
}

TlbTagReport tlb_tag_report(u32 online_mask) noexcept
{
    return summarize_tlb_tags(
        online_mask,
        ok::smp::max_cpus,
        false,
        [](u32 cpu) -> const auto& { return ok_aarch64_cpu_blocks[cpu].tlb_tags; }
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
    for (const auto& block : ok_aarch64_cpu_blocks)
    {
        report.executing = report.executing || block.executing || block.active_frame != nullptr || block.resume_sp != 0;
    }
    spaces.each(
        [&](const Space& value, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += 2 + value.tables.size();
            if (!value.root || !value.directory || root != reinterpret_cast<uptr>(value.root))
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
    u64 current_el, control;
    asm volatile("mrs %0, CurrentEL; mrs %1, sctlr_el1" : "=r"(current_el), "=r"(control));
    if (current_el != 4)
    {
        return Status::unsupported("AArch64 native execution requires an EL1 kernel");
    }
    // Translation on is refused unless this kernel turned it on itself for
    // its mapping window (aarch64::enable_kernel_translation).
    if ((control & 1) != 0 && !kernel_translation)
    {
        return Status::unsupported("AArch64 native setup requires the boot identity environment");
    }
    u64 saved_mask;
    asm volatile("mrs %0, daif; msr daifset, #0xf" : "=r"(saved_mask) : : "memory");
    // Runners without boot.S's kernel path still enter on CPU 0's block.
    auto& boot_cpu = ok_aarch64_cpu_blocks[0];
    asm volatile("msr tpidr_el1, %0" : : "r"(&boot_cpu) : "memory");
    populate_kernel();
    boot_cpu.stack_top = reinterpret_cast<uptr>(interrupt_stack + sizeof(interrupt_stack));
    const u64 vectors = reinterpret_cast<uptr>(ok_arm_execution_vectors);
    const auto bits = asid_bits();
    asm volatile("msr vbar_el1, %0; msr mair_el1, %1; msr tcr_el1, %2; msr cpacr_el1, %3; isb"
                 :
                 : "r"(vectors), "r"(mair), "r"(translation_control(bits)), "r"(fp_control)
                 : "memory");
    // The one broadcast invalidation: from here on every CPU starts clean and
    // user entries invalidate only their own ASIDs.
    select_root(reinterpret_cast<uptr>(&kernel_root));
    boot_cpu.tlb_tags.configure(bits);
    control |= (u64{1} << 0) | (u64{1} << 2) | (u64{1} << 12); // MMU, data cache, instruction cache.
    asm volatile("ic iallu; dsb sy; isb; msr sctlr_el1, %0; isb" : : "r"(control) : "memory");
    kernel_translation = true;

    // QEMU virt's GICv2 private physical timer interrupt and the IPI SGI. Other
    // device IRQs stay masked until a driver explicitly establishes its own
    // hardware IRQ path.
    arm::GicV2::reset_cpu_lines();
    arm::GicV2::enable_distributor();
    asm volatile("mrs %0, cntfrq_el0; msr cntp_ctl_el0, xzr; dsb sy" : "=r"(timer_period) : : "memory");
    timer_period /= 100;
    if (timer_period == 0)
    {
        timer_period = 1;
    }
    initialized = true;
    asm volatile("msr daif, %0" : : "r"(saved_mask) : "memory");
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
    for (Table** table : {&value.root, &value.directory})
    {
        auto allocated = allocate_table();
        if (!allocated)
        {
            return fail(allocated.status());
        }
        *table = allocated.value();
    }
    value.root->entries[0] = reinterpret_cast<uptr>(value.directory) | table_or_page;
    for (usize i = 1; i <= 3; ++i)
    {
        value.root->entries[i] = kernel_root.entries[i];
    }
    auto open = [&](usize index) -> Result<u64*>
    {
        auto& directory_entry = value.directory->entries[index];
        if ((directory_entry & valid) == 0)
        {
            auto table = allocate_table();
            if (!table)
            {
                return table.status();
            }
            directory_entry = reinterpret_cast<uptr>(table.value()) | table_or_page;
            value.tables.add(index);
        }
        return &reinterpret_cast<Table*>(directory_entry & address_mask)->entries[0];
    };
    if (auto status = build_leaves(
            mappings,
            open,
            [](const PageMapping& page)
            {
                if (page.flags & page_execute)
                {
                    clean_code(page.physical_address);
                }
                return leaf_entry(page);
            }
        );
        !status)
    {
        return fail(status);
    }
    // Table stores must be visible to the walker before the root is selected,
    // and new code to every CPU's instruction fetch.
    asm volatile("dsb ish; ic ialluis; dsb ish; isb" : : : "memory");
    {
        const SpacesGuard guard(spaces_lock);
        spaces.publish(*entry.value(), reinterpret_cast<uptr>(value.root));
    }
    return spaces.handle(*entry.value());
}

// A sibling can fetch as soon as it sees the valid leaf.
static void prepare_live_code(const PageMapping& page)
{
    if (page.flags & page_execute)
    {
        clean_code(page.physical_address);
        asm volatile("dsb ish; ic ialluis; dsb ish; isb" : : : "memory");
    }
}

static void publish_leaves(Space& value)
{
    asm volatile("dsb ish; isb" : : : "memory");
    const SpacesGuard guard(spaces_lock);
    value.tlb.changed();
}

// Writer order (the owning process's mm held) for the present leaves of
// `mappings`. Ordinary permission changes are written in place, then the
// generation moves and quiesce_root returns. A frame or W^X switch needs
// break before make, and more: the leaf goes invalid, every CPU drops this
// address in every ASID (TLBI VAAE1IS), the generation moves and
// quiesce_root waits for every window that may still use the old frame; only
// then is the new leaf written and the generation moved again. No CPU reaches
// the old and the new frame at the same time. A user access in the gap takes
// a translation fault the runtime resumes once the page is mapped; a kernel
// copy fails and uaccess retries. A CPU that cached an old entry under its
// own ASID invalidates it at its next entry, once the generation moved. The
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
        if ((old & valid) == 0)
        {
            result = Status::not_found("native user page has no translation");
            break;
        }
        const std::atomic_ref<u64> word{*entry};
        const auto replacement = leaf_entry(mapping);
        if ((old & address_mask) != (replacement & address_mask)
            || (!(old & read_only) && (mapping.flags & page_execute))
            || (!(old & user_xn) && (mapping.flags & page_write)))
        {
            word.store(0, std::memory_order_relaxed);
            asm volatile("dsb ishst; tlbi vaae1is, %0; dsb ish" : : "r"(mapping.virtual_address >> 12) : "memory");
            ++moved;
        }
        else
        {
            if (old & user_xn)
            {
                prepare_live_code(mapping);
            }
            word.store(replacement, std::memory_order_relaxed);
        }
        ++changed;
    }
    if (changed == 0)
    {
        return result;
    }
    publish_leaves(value);
    static_cast<void>(ok::smp::quiesce_root(space.root));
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
        const std::atomic_ref<u64> word{*leaf_at(mapping.virtual_address)};
        if (word.load(std::memory_order_relaxed) == 0)
        {
            prepare_live_code(mapping);
            publish_leaf(word, leaf_entry(mapping));
        }
    }
    publish_leaves(value);
    return result;
}

#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)
Reference sample_reference(const AddressSpace& space, uptr address)
{
    auto* value = storage(space);
    if (!value)
    {
        return Reference::recent;
    }
    auto* leaf = leaf_word(*value, address);
    if (!leaf)
    {
        return Reference::recent;
    }
    const auto old = std::atomic_ref<u64>{*leaf}.fetch_and(~accessed, std::memory_order_acq_rel);
    if (!(old & 1))
    {
        return Reference::recent;
    }
    if (!(old & accessed))
    {
        return Reference::cold;
    }
    asm volatile("dsb ishst; tlbi vaae1is, %0; dsb ish" : : "r"(address >> 12) : "memory");
    publish_leaves(*value);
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
    asm volatile("dsb ishst" : : : "memory");
    const SpacesGuard guard(spaces_lock);
    std::atomic_ref<u64>{value.directory->entries[index]}.store(
        reinterpret_cast<uptr>(table) | table_or_page,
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
                return staged.stage((page.virtual_address >> 21) & 511, allocate_table);
            }
            return !described && (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & valid)
                       ? Status::already_exists("user page has a translation no record describes")
                       : Status{};
        }

        void write(const PageMapping& page)
        {
            prepare_live_code(page);
            publish_leaf(std::atomic_ref<u64>{*word(page.virtual_address)}, leaf_entry(page));
        }

        void clear(uptr address)
        {
            // Break before make, for every CPU and ASID (rewrite).
            std::atomic_ref<u64>{*word(address)}.store(0, std::memory_order_relaxed);
            asm volatile("dsb ishst; tlbi vaae1is, %0; dsb ish" : : "r"(address >> 12) : "memory");
        }

        void settle()
        {
            publish_leaves(value);
            static_cast<void>(ok::smp::quiesce_root(space.root));
        }

        void publish()
        {
            publish_leaves(value);
        }
    };

    return update_tables(previous, next, Tables{space, *value});
}

// Driver-backed pages (execution.hpp). The attribute selects the MAIR index
// the kernel mapping window uses: 2 Normal non-cacheable (write-combining),
// 3 Device-nGnRE (uncached, never executable).
static u64 device_leaf(const PageMapping& page)
{
    u64 entry = leaf_entry(page);
    if (page.attribute != 0)
    {
        entry &= ~(u64{7} << 2);
        entry |= u64{page.attribute == 1 ? 2U : 3U} << 2;
        if (page.attribute == 2)
        {
            entry |= user_xn;
        }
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
        install_table(*value, (page.virtual_address >> 21) & 511, table.value());
    }
    const std::atomic_ref<u64> word{*leaf_word(*value, page.virtual_address)};
    if (word.load(std::memory_order_relaxed) & valid)
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
    prepare_live_code(page);
    // Invalid to valid needs no break before make.
    publish_leaf(word, device_leaf(page));
    publish_leaves(*value);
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
        const uptr page = address + index * page_size;
        auto* entry = leaf_word(*value, page);
        if (entry == nullptr || (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & valid) == 0)
        {
            continue;
        }
        std::atomic_ref<u64>{*entry}.store(0, std::memory_order_relaxed);
        asm volatile("dsb ishst; tlbi vaae1is, %0" : : "r"(page >> 12) : "memory");
        ++cleared;
    }
    if (cleared)
    {
        asm volatile("dsb ish; isb" : : : "memory");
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
    static_cast<void>(ok::smp::quiesce_root(space.root));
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
    return frame;
}

Syscall syscall(const UserFrame& frame)
{
    return {
        frame.registers[8],
        {frame.registers[0],
         frame.registers[1],
         frame.registers[2],
         frame.registers[3],
         frame.registers[4],
         frame.registers[5]}
    };
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[0] = static_cast<uptr>(value);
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
    return reinterpret_cast<u8*>((entry & address_mask) + (address & (page_size - 1)));
}

bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    const smp::KernelWindow window(space.root);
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
    const smp::KernelWindow window(space.root);
    if ((size != 0 && destination == nullptr) || !user_range(space, source, size))
    {
        return Status::fault("user source range is not mapped readable memory");
    }
    auto* out = static_cast<u8*>(destination);
    while (size != 0)
    {
        const auto offset = source & (page_size - 1);
        const auto length = size < page_size - offset ? size : page_size - offset;
        const auto* in = user_bytes(space, source, false);
        if (in == nullptr)
        {
            return Status::fault("user source page changed during the copy");
        }
        bulk::move(out, in, length);
        out += length;
        source += length;
        size -= length;
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    const smp::KernelWindow window(space.root);
    if ((size != 0 && source == nullptr) || !user_range(space, destination, size, true))
    {
        return Status::fault("user destination range is not mapped writable memory");
    }
    const auto* in = static_cast<const u8*>(source);
    while (size != 0)
    {
        const auto offset = destination & (page_size - 1);
        const auto length = size < page_size - offset ? size : page_size - offset;
        auto* out = user_bytes(space, destination, true);
        if (out == nullptr)
        {
            return Status::fault("user destination page changed during the copy");
        }
        bulk::move(out, in, length);
        in += length;
        destination += length;
        size -= length;
    }
    return Status::success();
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

static Result<Trap> enter_impl(AddressSpace& space, UserFrame& frame, uptr stack_top, u32* resident = nullptr)
{
    if (!initialized)
    {
        return Status::not_initialized("native address space is unavailable");
    }
    auto& cpu = this_cpu();
    if (cpu.executing)
    {
        return Status::busy("this CPU already executes native code");
    }
    if (!stack_top && !cpu.stack_top)
    {
        return Status::invalid_argument("a secondary CPU enters native code only on an owned kernel stack");
    }
    // The caller opened this CPU's user window (begin_user), so the space
    // validated here is not freed before the window closes. A replacement
    // that marked it retiring first is refused here; the shared capture sees
    // the new space and the thread enters that one at its next dispatch.
    const auto* value = storage(space);
    if (value == nullptr)
    {
        return Status::not_initialized("native address space is unavailable");
    }
    const u64 code = lookup(space, frame.pc);
    const auto tlb = value->tlb.current();
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if ((frame.pc & 3) != 0 || frame.sp <= user_begin || frame.sp > user_end || (frame.sp & 15) != 0)
    {
        return Status::fault("native user entry or stack pointer is invalid");
    }
    if ((frame.fs_base != 0 && (frame.fs_base < user_begin || frame.fs_base >= user_end))
        || (frame.gs_base != 0 && (frame.gs_base < user_begin || frame.gs_base >= user_end)))
    {
        return Status::fault("user TLS base lies outside the native user window");
    }
    if (!permits(code, false) || (code & user_xn) != 0)
    {
        return Status::not_found("native entry has no executable translation");
    }
    frame.flags &= 0xf0000000; // Preserve NZCV only; always EL0t with IRQs enabled.
    u64 saved_mask;
    asm volatile("mrs %0, daif; msr daifset, #0xf" : "=r"(saved_mask) : : "memory");
    const auto old_stack_top = cpu.stack_top;
    if (stack_top)
    {
        cpu.stack_top = stack_top;
    }
    cpu.executing = true;
    select_user_root(space.root, cpu.tlb_tags.select(tlb));
    asm volatile("msr cntp_tval_el0, %0; msr cntp_ctl_el0, %1; isb" : : "r"(timer_period), "r"(u64{1}) : "memory");
    ok_arm_execution_enter(&frame, resident);
    asm volatile("msr cntp_ctl_el0, xzr; isb" : : : "memory");
    // Records this CPU's synchronization with module code published meanwhile.
    arch::synchronize_published_code();
    cpu.executing = false;
    cpu.active_frame = nullptr;
    cpu.resume_sp = 0;
    cpu.stack_top = old_stack_top;
    asm volatile("msr daif, %0" : : "r"(saved_mask) : "memory");
    // BTYPE, SSBS or DIT of newer processors are not kept, nor shown in a signal frame.
    frame.flags &= 0xf0000000;
    return cpu.last_trap;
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

extern "C" void ok_arm_execution_trap(u64 vector, uptr capture_sp)
{
    // GIC and driver MMIO are reachable only on the kernel translation.
    select_kernel_root();
    ok::smp::rcu_resume();
    u64 syndrome, fault_address;
    asm volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(syndrome), "=r"(fault_address));
    auto& cpu = this_cpu();
    if (vector == 9)
    {
        using arm::GicV2;
        const auto acknowledge = GicV2::claim();
        const auto irq = acknowledge & 0x3ff;
        asm volatile("msr cntp_ctl_el0, xzr; isb" : : : "memory");
        // The timer and IPIs complete here; any other ID is a device line whose
        // top half masks and completes it once the interrupt service runs.
        // A device line reaches whichever CPU it is routed to; the global
        // tick belongs to CPU 0 and the others' timer is their local tick.
        if (irq < 16)
        {
            // The sender's reasons are read after the claim; the SGI's EOI
            // carries the source CPU bits of the full IAR value.
            asm volatile("dmb ish" : : : "memory");
            GicV2::complete(acknowledge);
            static_cast<void>(ok::smp::receive_ipi());
        }
        else if (irq == timer_irq && cpu.cpu != 0)
        {
            GicV2::complete(acknowledge);
            ok::smp::local_tick();
        }
        else if (irq == timer_irq)
        {
            // CNTP_CVAL keeps the user quantum's expiry.
            u64 compare, count;
            asm volatile("mrs %0, cntp_cval_el0; mrs %1, cntpct_el0" : "=r"(compare), "=r"(count));
            interrupt::record_timer_latency(
                interrupt::TimerWake::user,
                count > compare ? count - compare : 0,
                arch::clock_frequency()
            );
            GicV2::complete(acknowledge);
            ok_interrupt_tick();
        }
        else if (irq >= 32 && irq < 1020 && interrupt::platform_irqs_started())
        {
            ok_interrupt_top_half(static_cast<interrupt::IrqLine>(irq));
        }
        else if (irq < 1020)
        {
            GicV2::complete(acknowledge);
        }
        cpu.last_trap = {irq == timer_irq ? TrapKind::timer : TrapKind::interrupt, irq, 0, 0, capture_sp};
        return;
    }
    const auto exception_class = (syndrome >> 26) & 0x3f;
    const bool page_fault = exception_class == 0x20 || exception_class == 0x24;
    cpu.last_trap = {
        vector == 8 && exception_class == 0x15 ? TrapKind::syscall
        : page_fault                           ? TrapKind::page_fault
                                               : TrapKind::exception,
        static_cast<u32>(exception_class),
        syndrome,
        page_fault || exception_class == 0x34 ? fault_address : 0,
        capture_sp
    };
}

extern "C" [[noreturn]] void ok_arm_execution_kernel_fault(u64 vector)
{
    select_kernel_root();
    u64 syndrome, pc, address;
    asm volatile("mrs %0, esr_el1; mrs %1, elr_el1; mrs %2, far_el1" : "=r"(syndrome), "=r"(pc), "=r"(address));
    console("OK_NATIVE_KERNEL_FAULT vector=");
    console_hex(vector);
    console(" pc=");
    console_hex(pc);
    console(" syndrome=");
    console_hex(syndrome);
    console(" address=");
    console_hex(address);
    console("\n");
    for (;;)
    {
        asm volatile("msr daifset, #0xf; wfe" : : : "memory");
    }
}
} // namespace ok::arch::execution

namespace ok::arch::aarch64
{
u64* kernel_window_entry(usize index) noexcept
{
    using namespace execution;
    return &window_tables_storage[index / 512].entries[index % 512];
}

// The boot CPU's kernel translation for the kernel mapping window before the
// native backend starts (debug kernels map from their test points first):
// kernel_root with the RAM, MMIO and window entries, the MAIR and TCR the
// backend uses, then the MMU and both caches. initialize() later accepts
// this state. Runs with interrupts masked; secondary CPUs start only after
// initialize() and enable their own.
Status enable_kernel_translation()
{
    using namespace execution;
    if (kernel_translation)
    {
        return Status::success();
    }
    u64 current_el, control, saved_mask;
    asm volatile("mrs %0, CurrentEL; mrs %1, sctlr_el1" : "=r"(current_el), "=r"(control));
    if (current_el != 4)
    {
        return Status::unsupported("AArch64 kernel translation requires an EL1 kernel");
    }
    if ((control & 1) != 0)
    {
        return Status::unsupported("AArch64 translation is already on under another table");
    }
    asm volatile("mrs %0, daif; msr daifset, #0xf" : "=r"(saved_mask) : : "memory");
    populate_kernel();
    const auto bits = asid_bits();
    asm volatile("msr mair_el1, %0; msr tcr_el1, %1; isb" : : "r"(mair), "r"(translation_control(bits)) : "memory");
    select_root(reinterpret_cast<uptr>(&kernel_root));
    control |= (u64{1} << 0) | (u64{1} << 2) | (u64{1} << 12); // MMU, data cache, instruction cache.
    asm volatile("ic iallu; dsb sy; isb; msr sctlr_el1, %0; isb" : : "r"(control) : "memory");
    kernel_translation = true;
    asm volatile("msr daif, %0" : : "r"(saved_mask) : "memory");
    return Status::success();
}

// A secondary CPU shares the boot CPU's translation and vectors; its block
// has no unowned entry stack. It starts with 8-bit ASIDs (only the kernel's
// ASID 0 is used before its first user entry) and widens them itself.
Status prepare_secondary(ok::smp::CpuId cpu, SecondaryStart& start)
{
    using namespace execution;
    if (!initialized)
    {
        return Status::not_initialized("native execution backend is not initialized");
    }
    if (cpu == 0 || cpu >= ok::smp::max_cpus)
    {
        return Status::invalid_argument("not a secondary CPU");
    }
    auto& block = ok_aarch64_cpu_blocks[cpu];
    block = {};
    block.cpu = cpu;
    start.cpu_block = reinterpret_cast<uptr>(&block);
    start.mair = mair;
    start.tcr = tcr;
    start.vbar = reinterpret_cast<uptr>(ok_arm_execution_vectors);
    start.cpacr = fp_control;
    start.ttbr0 = reinterpret_cast<uptr>(&kernel_root);
    start.sctlr = secondary_control;
    return Status::success();
}

void prepare_local_tlb_tags()
{
    using namespace execution;
    const auto bits = asid_bits();
    // TLB entries may hold the ASID size they were cached under: drop this
    // CPU's (kernel ASID 0 only) after the change.
    if (bits == 16)
    {
        asm volatile("msr tcr_el1, %0; isb; tlbi vmalle1; dsb nsh; isb" : : "r"(translation_control(bits)) : "memory");
    }
    this_cpu().tlb_tags.configure(bits);
}
} // namespace ok::arch::aarch64
