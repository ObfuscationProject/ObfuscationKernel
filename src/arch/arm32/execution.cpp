#include "../installed_leaves.hpp"
#if defined(OK_ARCH_SMP_START)
#include "../arm_common/gicv2.hpp"
#include "ok/smp/rcu.hpp"
#endif
#include "../single_user_tlb.hpp"
#include "../untagged_spaces.hpp"
#include "../user_walk.hpp"
#include "ok/arch/arm32/fp_state.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/interrupt/platform.hpp"

#include <cstddef>

namespace ok::arch::execution
{
namespace
{
struct alignas(16384) RootTable
{
    std::array<u32, 4096> entries{};
};

struct alignas(1024) LeafTable
{
    std::array<u32, 256> entries{};
};

constexpr usize root_pages = sizeof(RootTable) / page_size;
// Table storage pages hold four coarse tables: one page serves an aligned
// 4 MiB group of first-level entries.
constexpr usize leaves_per_page = page_size / sizeof(LeafTable);
// The kernel runs with the MMU off; tables live in the RAM sections every
// first-level table maps.
constexpr uptr table_begin = uptr{1024} << 20, table_end = uptr{1280} << 20;

using LeafPages = InstalledLeaves<(user_begin >> 22), ((user_end - user_begin) >> 22)>;

struct Space
{
    RootTable* root{};
    MappingView mappings{};
    LeafPages leaf_pages{};
};

constinit UntaggedSpaces<Space> spaces;
#if !defined(OK_ARCH_SMP_START)
constinit arch::detail::SingleUserTlb user_tlb;
// Driver-backed pages (execution.hpp), keyed by their space's root table: the
// leaves hold their translations and user copies find them here.
constinit DevicePageCache<device_page_cache_entries> device_pages;
#endif
bool initialized{};
#if defined(OK_ARCH_SMP_START)
constinit std::array<bool, smp::max_cpus> active{};
#else
bool entering{};
#endif

volatile u32& mmio(uptr address)
{
    return *reinterpret_cast<volatile u32*>(address);
}

constexpr uptr distributor = 0x08000000, cpu_interface = 0x08010000;

struct TimerState
{
    u32 cpsr, control, compare_low, compare_high;
    u32 distributor_control, cpu_control, mask, priority, enabled;
};

TimerState arm_timer()
{
    TimerState old{};
    asm volatile("mrs %0, cpsr\ncpsid if" : "=r"(old.cpsr)::"memory");
    asm volatile("mrc p15, 0, %0, c14, c2, 1" : "=r"(old.control));
    asm volatile("mrrc p15, 2, %0, %1, c14" : "=r"(old.compare_low), "=r"(old.compare_high));
#if !defined(OK_ARCH_SMP_START)
    old.distributor_control = mmio(distributor);
    old.cpu_control = mmio(cpu_interface);
    old.mask = mmio(cpu_interface + 4);
    old.priority = mmio(distributor + 0x41c);
    old.enabled = mmio(distributor + 0x100);
    mmio(distributor + 0x280) = 1u << 30;
    mmio(distributor + 0x41c) = (old.priority & 0xff00ffffu) | 0x00800000u;
    mmio(distributor + 0x100) = 1u << 30;
    mmio(distributor) = old.distributor_control | 1u;
    mmio(cpu_interface + 4) = 0xff;
    mmio(cpu_interface) = old.cpu_control | 1u;
#endif
    u32 frequency;
    asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(frequency));
    const u32 ticks = frequency / 100, enable = 1;
    asm volatile("mcr p15, 0, %0, c14, c2, 0\nmcr p15, 0, %1, c14, c2, 1\nisb" ::"r"(ticks), "r"(enable) : "memory");
    return old;
}

// The count past the user quantum's expiry, which CNTP_CVAL keeps after the
// trap path disabled the timer.
u64 timer_late()
{
    u32 compare_low, compare_high, count_low, count_high;
    asm volatile("mrrc p15, 2, %0, %1, c14" : "=r"(compare_low), "=r"(compare_high));
    asm volatile("isb\nmrrc p15, 0, %0, %1, c14" : "=r"(count_low), "=r"(count_high) : : "memory");
    const u64 compare = (u64{compare_high} << 32) | compare_low, count = (u64{count_high} << 32) | count_low;
    return count > compare ? count - compare : 0;
}

// A device line claimed in the user IRQ path: run its top half once the
// interrupt service owns the GIC, otherwise only complete it. 1023 is spurious.
void complete_irq(const Trap& trap)
{
    if (trap.kind == TrapKind::timer)
    {
#if defined(OK_ARCH_SMP_START)
        if (smp::current_cpu())
        {
            smp::local_tick();
            return;
        }
#endif
        ok_interrupt_tick();
    }
    if (trap.kind != TrapKind::interrupt || trap.vector >= 1020)
    {
        return;
    }
#if defined(OK_ARCH_SMP_START)
    if (trap.vector < 16)
    {
        asm volatile("dmb ish" : : : "memory");
        arm::GicV2::complete(trap.error_code);
        static_cast<void>(smp::receive_ipi());
        return;
    }
#endif
    if (interrupt::platform_irqs_started())
    {
        ok_interrupt_top_half(static_cast<interrupt::IrqLine>(trap.vector));
    }
    else
    {
        mmio(cpu_interface + 0x10) = trap.vector;
    }
}

void restore_timer(const TimerState& old)
{
    const u32 disable = 0;
    asm volatile("mcr p15, 0, %0, c14, c2, 1" ::"r"(disable) : "memory");
#if !defined(OK_ARCH_SMP_START)
    mmio(distributor + 0x180) = 1u << 30;
    mmio(distributor + 0x280) = 1u << 30;
    mmio(distributor + 0x41c) = old.priority;
    if (old.enabled & (1u << 30))
    {
        mmio(distributor + 0x100) = 1u << 30;
    }
    mmio(cpu_interface + 4) = old.mask;
    mmio(cpu_interface) = old.cpu_control;
    mmio(distributor) = old.distributor_control;
#endif
    asm volatile("mcrr p15, 2, %0, %1, c14\nmcr p15, 0, %2, c14, c2, 1\nisb" ::"r"(old.compare_low),
                 "r"(old.compare_high),
                 "r"(old.control)
                 : "memory");
    asm volatile("msr cpsr_c, %0" ::"r"(old.cpsr) : "memory");
}

Space* lookup(const AddressSpace& space)
{
    return spaces.find(space);
}

#if !defined(OK_ARCH_SMP_START)
const PageMapping* mapping(const Space& space, uptr address)
{
    const auto* page = space.mappings.find(address);
    if (page && page->flags)
    {
        return page;
    }
    return page ? nullptr : device_pages.find(reinterpret_cast<uptr>(space.root), address);
}
#endif

Result<uptr> allocate_table(usize pages, usize alignment)
{
    auto run = allocate_table_pages(pages, alignment);
    if (!run)
    {
        return run.status();
    }
    if (run.value() < table_begin || run.value() + pages * page_size > table_end)
    {
        static_cast<void>(release_table_pages(run.value(), pages));
        return Status::unsupported("native table storage lies outside the RAM sections");
    }
    return run.value();
}

// Leaf pages first, one per populated 4 MiB group, then the first-level table.
Status release_tables(Space& space)
{
    Status result{};
    auto release = [&](uptr address, usize pages)
    {
        if (auto status = release_table_pages(address, pages); !status && result)
        {
            result = status;
        }
    };
    if (space.root)
    {
        space.leaf_pages.visit(
            [&](usize index)
            {
                const usize group = index * leaves_per_page;
                uptr page = 0;
                for (usize section = group; section < group + leaves_per_page; ++section)
                {
                    if ((space.root->entries[section] & 3u) == 1u)
                    {
                        page = space.root->entries[section] & ~uptr{page_size - 1};
                        space.root->entries[section] = 0;
                    }
                }
                if (page)
                {
                    release(page, 1);
                }
            }
        );
        release(reinterpret_cast<uptr>(space.root), root_pages);
        space.root = nullptr;
    }
    return result;
}

bool admissible(const PageMapping& page)
{
    if (page.deferred)
    {
        return page.reservation();
    }
    return page.virtual_address >= user_begin && page.virtual_address < user_end
           && (page.virtual_address & (page_size - 1)) == 0 && page.physical_address != 0
           && (page.physical_address & (page_size - 1)) == 0 && (page.flags == 0 || (page.flags & page_read) != 0)
           && (page.flags & (page_write | page_execute)) != (page_write | page_execute)
           && (page.flags & ~(page_read | page_write | page_execute)) == 0;
}

u32 leaf_entry(const PageMapping& page)
{
    u32 flags = 0x72u; // User R/W, normal noncacheable small page.
#if defined(OK_ARCH_SMP_START)
    flags |= 1u << 10; // Shareability matches the privileged RAM alias.
#endif
    if (!(page.flags & page_write))
    {
        flags |= 1u << 9;
    }
    if (!(page.flags & page_execute))
    {
        flags |= 1u;
    }
    return static_cast<u32>(page.physical_address) | flags;
}

extern "C" void ok_arm32_enter_native(UserFrame* frame, uptr table, Trap* trap, uptr stack_top);
static_assert(offsetof(UserFrame, pc) == 128);
static_assert(offsetof(UserFrame, sp) == 132);
static_assert(offsetof(UserFrame, flags) == 136);
static_assert(offsetof(UserFrame, fp_state) == 160);
static_assert(offsetof(UserFrame, fp_state) + Arm32FpState::fpexc_offset == 420);
static_assert(offsetof(Trap, kernel_stack_pointer) == 16);
static_assert(offsetof(Trap, vector) == 4);
static_assert(offsetof(Trap, error_code) == 8);
static_assert(offsetof(Trap, fault_address) == 12);
} // namespace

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
    for (bool executing : active)
    {
        report.executing |= executing;
    }
#else
    report.executing = entering;
#endif
    spaces.each(
        [&](const Space& space, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += root_pages + space.leaf_pages.size();
            if (!space.root || root != reinterpret_cast<uptr>(space.root) || space.mappings.empty()
                || !space.mappings.valid())
            {
                report.failure = Status::io_error("native backend has an inconsistent mapping owner");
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
    uptr mode, sctlr, mpidr;
    asm volatile("mrs %0, cpsr\nmrc p15, 0, %1, c1, c0, 0\nmrc p15, 0, %2, c0, c0, 5"
                 : "=r"(mode), "=r"(sctlr), "=r"(mpidr));
#if defined(OK_ARCH_SMP_START)
    constexpr u32 translation = 1;
#else
    constexpr u32 translation = 0;
#endif
    if ((mode & 31) != 0x13 || (mpidr & 0xff) != 0 || (sctlr & 5) != translation)
    {
        return Status::unsupported("native virt ARM32 requires the boot SVC translation and cache state");
    }
#if defined(OK_ARCH_SMP_START)
    arm::GicV2::enable_distributor();
    arm::GicV2::reset_cpu_lines();
#endif
    initialized = true;
    return Status::success();
}

Result<AddressSpace> create_space(MappingView mappings)
{
    if (!initialized)
    {
        return Status::not_initialized("native execution is not initialized");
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
    auto& space = entry.value()->space;
    auto fail = [&](Status status)
    {
        static_cast<void>(release_tables(space));
        static_cast<void>(spaces.release(space));
        return status;
    };
    auto root = allocate_table(root_pages, sizeof(RootTable));
    if (!root)
    {
        return fail(root.status());
    }
    space.root = reinterpret_cast<RootTable*>(root.value());
#if defined(OK_ARCH_SMP_START)
    constexpr u32 shareable = 1u << 16;
#else
    constexpr u32 shareable = 0;
#endif
    // Identity-map platform MMIO and kernel RAM as privileged-only sections.
    for (usize i = 0; i < 256; ++i)
    {
        space.root->entries[i] = static_cast<u32>(i << 20) | shareable | 0x416u;
    }
    for (usize i = 1024; i < 1280; ++i)
    {
        space.root->entries[i] = static_cast<u32>(i << 20) | shareable | 0x1402u;
    }
    for (const auto& page : mappings)
    {
        if (!page.flags && !page.deferred)
        {
            continue; // PROT_NONE has no user translation.
        }
        const usize section = page.virtual_address >> 20;
        auto& root_entry = space.root->entries[section];
        if (load_descriptor(root_entry) == 0)
        {
            const usize group = section & ~(leaves_per_page - 1);
            uptr leaf_page = 0;
            for (usize index = group; index < group + leaves_per_page; ++index)
            {
                if ((space.root->entries[index] & 3u) == 1u)
                {
                    leaf_page = space.root->entries[index] & ~uptr{page_size - 1};
                }
            }
            if (!leaf_page)
            {
                auto allocated = allocate_table(1, page_size);
                if (!allocated)
                {
                    return fail(allocated.status());
                }
                leaf_page = allocated.value();
                space.leaf_pages.add(group / leaves_per_page);
            }
            store_descriptor(root_entry, static_cast<u32>(leaf_page + (section - group) * sizeof(LeafTable)) | 1u);
        }
        if ((root_entry & 3u) != 1u)
        {
            return fail(Status::invalid_argument("user mapping overlaps privileged platform section"));
        }
        if (!page.flags)
        {
            continue; // A reservation needs its table before first touch.
        }
        auto* leaf = reinterpret_cast<LeafTable*>(root_entry & ~uptr{1023});
        leaf->entries[(page.virtual_address >> 12) & 255u] = leaf_entry(page);
    }
    space.mappings = mappings;
    asm volatile("dsb sy\nisb" ::: "memory");
    spaces.publish(*entry.value(), reinterpret_cast<uptr>(space.root));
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

Status remap(const AddressSpace& space, const PageMapping& mapping)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
#if defined(OK_ARCH_SMP_START)
    auto& entering = active[smp::current_cpu()];
#endif
    if (entering)
    {
        return Status::busy("cannot remap an executing address space");
    }
    if (!admissible(mapping) || mapping.flags == 0)
    {
        return Status::invalid_argument("invalid ARM user remap");
    }
    const auto root_entry = stored->root->entries[mapping.virtual_address >> 20];
    if ((root_entry & 3u) != 1u)
    {
        return Status::not_found("native user page has no translation");
    }
    auto& entry =
        reinterpret_cast<LeafTable*>(root_entry & ~uptr{1023})->entries[(mapping.virtual_address >> 12) & 255u];
    if (entry == 0)
    {
        return Status::not_found("native user page has no translation");
    }
#if defined(OK_ARCH_SMP_START)
    store_descriptor(entry, 0);
    drain_translation(space.root);
    store_descriptor(entry, leaf_entry(mapping));
#else
    user_tlb.changed();
    entry = leaf_entry(mapping);
#endif
    asm volatile("dsb sy\nisb" ::: "memory");
    return Status::success();
}

static uptr coarse_page(const RootTable& root, usize group)
{
    for (usize index = group; index < group + leaves_per_page; ++index)
    {
        if ((root.entries[index] & 3u) == 1u)
        {
            return root.entries[index] & ~uptr{page_size - 1};
        }
    }
    return 0;
}

// The leaf entry of a user page in `root`, allocating its coarse table (as
// create_space groups them) when `allocate`; nullptr if it has none.
static u32* leaf_slot(RootTable& root, uptr address, LeafPages* leaf_pages)
{
    const usize section = address >> 20;
    auto& root_entry = root.entries[section];
    if (load_descriptor(root_entry) == 0)
    {
        if (!leaf_pages)
        {
            return nullptr;
        }
        const usize group = section & ~(leaves_per_page - 1);
        uptr leaf_page = coarse_page(root, group);
        if (!leaf_page)
        {
            auto allocated = allocate_table(1, page_size);
            if (!allocated)
            {
                return nullptr;
            }
            leaf_page = allocated.value();
            leaf_pages->add(group / leaves_per_page);
        }
        store_descriptor(root_entry, static_cast<u32>(leaf_page + (section - group) * sizeof(LeafTable)) | 1u);
    }
    if ((load_descriptor(root_entry) & 3u) != 1u)
    {
        return nullptr;
    }
    return &reinterpret_cast<LeafTable*>(load_descriptor(root_entry) & ~uptr{1023})->entries[(address >> 12) & 255u];
}

Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
#if defined(OK_ARCH_SMP_START)
    auto& entering = active[smp::current_cpu()];
#endif
    if (entering)
    {
        return Status::busy("cannot update an executing address space");
    }

    struct Tables
    {
        Space& value;
        StagedTables<LeafTable> staged{};

        LeafCursor<u32, 256> cursor{};
        bool changed{};

        u32* word(uptr address)
        {
            return cursor.get(address, [&](uptr base) { return leaf_slot(*value.root, base, nullptr); });
        }

        void install(usize group, LeafTable* page)
        {
            for (usize index = 0; index < leaves_per_page; ++index)
            {
                store_descriptor(value.root->entries[group + index], reinterpret_cast<uptr>(page + index) | 1u);
            }
            value.leaf_pages.add(group / leaves_per_page);
            cursor.installed();
        }

        Status prepare(const PageMapping& page, bool described)
        {
            if (!admissible(page))
            {
                return Status::invalid_argument("invalid ARM user mapping");
            }
            if (!page.flags && !page.deferred)
            {
                return {}; // PROT_NONE has no user translation.
            }
            const usize section = page.virtual_address >> 20;
            if (!value.root->entries[section])
            {
                const usize group = section & ~(leaves_per_page - 1);
                if (coarse_page(*value.root, group))
                {
                    return {};
                }
                return staged.stage(
                    group,
                    []() -> Result<LeafTable*>
                    {
                        auto run = allocate_table(1, page_size);
                        if (!run)
                        {
                            return run.status();
                        }
                        return reinterpret_cast<LeafTable*>(run.value());
                    }
                );
            }
            const auto* leaf = word(page.virtual_address);
            if (!leaf)
            {
                return Status::invalid_argument("user mapping overlaps privileged platform section");
            }
            return !described && *leaf ? Status::already_exists("user page has a translation no record describes")
                                       : Status{};
        }

        void write(const PageMapping& page)
        {
            // A partially populated group already owns this coarse table.
            const usize section = page.virtual_address >> 20;
            if (!value.root->entries[section])
            {
                const usize group = section & ~(leaves_per_page - 1);
                const uptr base = coarse_page(*value.root, group);
                store_descriptor(value.root->entries[section], (base + (section - group) * sizeof(LeafTable)) | 1u);
            }
            store_descriptor(*word(page.virtual_address), leaf_entry(page));
        }

        void clear(uptr address)
        {
            store_descriptor(*word(address), 0);
        }

        void settle()
        {
            drain_translation(reinterpret_cast<uptr>(value.root));
            changed = true;
        }

        void publish()
        {
            changed = true;
        }
    };

    Tables tables{*stored};
#if defined(OK_ARCH_SMP_START)
    auto status = update_tables<true>(previous, next, tables);
#else
    auto status = update_tables(previous, next, tables);
#endif
    if (status)
    {
#if !defined(OK_ARCH_SMP_START)
        if (tables.changed)
        {
            user_tlb.changed(space);
        }
#endif
        stored->mappings = next;
        asm volatile("dsb sy\nisb" ::: "memory");
    }
    return status;
}

#if !defined(OK_ARCH_SMP_START)
static void clear_device_leaf(const DevicePageCache<device_page_cache_entries>::Entry& entry)
{
    if (auto* leaf = leaf_slot(*reinterpret_cast<RootTable*>(entry.key), entry.page.virtual_address, nullptr))
    {
        *leaf = 0;
    }
}

// Driver-backed pages (execution.hpp). The leaf takes the translation and the
// cache the record user copies read; the next entry invalidates after edits.
// Every access is strongly ordered here, so the attribute changes nothing.
#endif
Status insert_device_page(const AddressSpace& space, const PageMapping& page)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
    if (!admissible(page) || page.flags == 0)
    {
        return Status::invalid_argument("invalid driver-backed user page");
    }
    if (stored->mappings.find(page.virtual_address))
    {
        return Status::already_exists("a record describes this user page");
    }
#if !defined(OK_ARCH_SMP_START)
    if (device_pages.find(reinterpret_cast<uptr>(stored->root), page.virtual_address))
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
#endif
    auto* leaf = leaf_slot(*stored->root, page.virtual_address, &stored->leaf_pages);
    if (leaf == nullptr)
    {
        return Status::no_memory("driver-backed user page has no leaf table");
    }
#if defined(OK_ARCH_SMP_START)
    if (load_descriptor(*leaf))
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
    store_descriptor(*leaf, leaf_entry(page));
#else
    user_tlb.changed();
    const auto displaced = device_pages.insert(reinterpret_cast<uptr>(stored->root), page);
    if (displaced.key)
    {
        clear_device_leaf(displaced);
    }
    *leaf = leaf_entry(page);
#endif
    asm volatile("dsb sy\nisb" ::: "memory");
    return Status::success();
}

Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages)
{
    auto* stored = lookup(space);
    if (stored == nullptr || pages == 0)
    {
        return usize{0};
    }
#if defined(OK_ARCH_SMP_START)
    if (address < user_begin || address >= user_end || pages > (user_end - address) / page_size)
    {
        return usize{0};
    }
    usize cleared = 0;
    for (usize i = 0; i < pages; ++i)
    {
        auto* leaf = leaf_slot(*stored->root, address + i * page_size, nullptr);
        if (leaf && load_descriptor(*leaf))
        {
            store_descriptor(*leaf, 0);
            ++cleared;
        }
    }
#else
    user_tlb.changed();
    const auto cleared = device_pages.clear(reinterpret_cast<uptr>(stored->root), address, pages, clear_device_leaf);
#endif
    asm volatile("dsb sy\nisb" ::: "memory");
    return cleared;
}

Status destroy_space(AddressSpace& space)
{
#if defined(OK_ARCH_SMP_START)
    auto& entering = active[smp::current_cpu()];
#endif
    if (entering)
    {
        return Status::busy("cannot destroy an executing address space");
    }
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
#if defined(OK_ARCH_SMP_START)
    if (auto status = spaces.retire(*stored); !status)
    {
        return status;
    }
    drain_translation(space.root);
#else
    user_tlb.changed(space);
    device_pages.clear(reinterpret_cast<uptr>(stored->root), 0, 0, [](const auto&) {});
#endif
    const auto released = release_tables(*stored);
    const auto retired = spaces.release(*stored);
    space = {};
    return !released ? released : retired;
}

UserFrame initial_frame(uptr entry, uptr stack)
{
    UserFrame frame{};
    frame.pc = entry & ~uptr{1};
    frame.flags = (entry & 1) ? 0x30 : 0x10;
    frame.sp = stack;
    frame.registers[13] = stack;
    Arm32FpState::set_fpexc(frame, Arm32FpState::enabled);
    return frame;
}

static Result<Trap> enter_impl(AddressSpace& space, UserFrame& frame, uptr stack_top)
{
    auto* stored = lookup(space);
    if (!initialized || stored == nullptr)
    {
        return Status::not_initialized("native address space is unavailable");
    }
#if defined(OK_ARCH_SMP_START)
    auto& entering = active[smp::current_cpu()];
#endif
    if (entering)
    {
        return Status::busy("nested native entry is unsupported");
    }
    if (!Arm32FpState::admitted(frame))
    {
        return Status::unsupported("ARM32 pending VFP exception state is not supported");
    }
#if defined(OK_ARCH_SMP_START)
    const bool executable = (translation(space, frame.pc).flags & page_execute) != 0;
#else
    const auto* entry = mapping(*stored, frame.pc);
    const bool executable = entry && (entry->flags & page_execute);
#endif
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if (!executable || (frame.pc & ((frame.flags & 0x20) ? 1u : 3u)) != 0 || frame.sp <= user_begin
        || frame.sp > user_end)
    {
        return Status::invalid_argument("invalid user entry frame");
    }
    uptr saved_mask;
    asm volatile("mrs %0, cpsr; cpsid if" : "=r"(saved_mask) : : "memory");
    entering = true;
    Trap trap{};
    frame.registers[13] = frame.sp;
    const auto timer = arm_timer();
#if !defined(OK_ARCH_SMP_START)
    // SVC runs with translation off. No kernel TLB entries can intervene.
    if (user_tlb.select(space))
    {
        asm volatile("dsb sy; mcr p15, 0, %0, c8, c7, 0; dsb sy; isb" : : "r"(uptr{0}) : "memory");
    }
#endif
    ok_arm32_enter_native(&frame, space.root, &trap, stack_top);
#if defined(OK_ARCH_SMP_START)
    smp::rcu_resume();
#endif
    if (trap.kind == TrapKind::timer && (!smp::concurrent_locks || smp::current_cpu() == 0))
    {
        interrupt::record_timer_latency(interrupt::TimerWake::user, timer_late(), arch::clock_frequency());
    }
    restore_timer(timer);
    complete_irq(trap);
    entering = false;
    asm volatile("msr cpsr_c, %0" : : "r"(saved_mask) : "memory", "cc");
    return trap;
}

Result<Trap> enter(AddressSpace& space, UserFrame& frame)
{
    return enter_impl(space, frame, 0);
}

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& stack)
{
    const auto top = stack.entry_top();
    if (!top)
    {
        return Status::invalid_argument("native entry requires a live owned kernel stack");
    }
    auto result = enter_impl(space, frame, top);
    if (result && result.value().kernel_stack_pointer && !stack.contains(result.value().kernel_stack_pointer))
    {
        return Status::fault("privileged capture escaped the owned kernel stack");
    }
    return result;
}

Syscall syscall(const UserFrame& frame)
{
    Syscall call{.number = frame.registers[7]};
    for (usize i = 0; i < call.arguments.size(); ++i)
    {
        call.arguments[i] = frame.registers[i];
    }
    return call;
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[0] = static_cast<uptr>(value);
}

#if defined(OK_ARCH_SMP_START)
static bool live_space(const AddressSpace& space)
{
    return spaces.find(space) != nullptr;
}

static Translation translation(const AddressSpace& space, uptr address)
{
    auto* stored = lookup(space);
    if (!stored || address < user_begin || address >= user_end)
    {
        return {};
    }
    auto* leaf = leaf_slot(*stored->root, address, nullptr);
    const auto entry = leaf ? load_descriptor(*leaf) : 0;
    if ((entry & 0x32u) != 0x32u)
    {
        return {};
    }
    const unsigned flags = page_read | ((entry & (1u << 9)) ? 0 : page_write) | ((entry & 1) ? 0 : page_execute);
    return {entry & ~uptr{page_size - 1}, flags};
}
#else
bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    const auto* stored = lookup(space);
    if (stored == nullptr)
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
    for (uptr cursor = address; cursor < address + size;)
    {
        const auto* page = mapping(*stored, cursor);
        if (page == nullptr || !(page->flags & (write ? page_write : page_read)))
        {
            return false;
        }
        const auto next = (cursor & ~(page_size - 1)) + page_size;
        cursor = next < address + size ? next : address + size;
    }
    return true;
}

Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size)
{
    if ((destination == nullptr && size != 0) || !user_range(space, source, size))
    {
        return Status::fault("invalid user read range");
    }
    const auto* stored = lookup(space);
    auto* output = static_cast<std::byte*>(destination);
    for (usize i = 0; i < size;)
    {
        const auto* page = mapping(*stored, source + i);
        const auto offset = (source + i) & (page_size - 1);
        const usize chunk = size - i < page_size - offset ? size - i : page_size - offset;
        const auto* input = reinterpret_cast<const std::byte*>(page->physical_address + offset);
        bulk::move(output + i, input, chunk);
        i += chunk;
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    if ((source == nullptr && size != 0) || !user_range(space, destination, size, true))
    {
        return Status::fault("invalid user write range");
    }
    const auto* stored = lookup(space);
    const auto* input = static_cast<const std::byte*>(source);
    for (usize i = 0; i < size;)
    {
        const auto* page = mapping(*stored, destination + i);
        const auto offset = (destination + i) & (page_size - 1);
        const usize chunk = size - i < page_size - offset ? size - i : page_size - offset;
        auto* output = reinterpret_cast<std::byte*>(page->physical_address + offset);
        bulk::move(output, input + i, chunk);
        i += chunk;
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
    return reinterpret_cast<u32*>(mapping(*lookup(space), address)->physical_address + (address & (page_size - 1)));
}
#endif
} // namespace ok::arch::execution
