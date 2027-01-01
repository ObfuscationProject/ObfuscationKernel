#include "../installed_leaves.hpp"
#if defined(OK_ARCH_SMP_START)
#include "../riscv_common/clint.hpp"
#include "../riscv_common/plic.hpp"
#include "ok/smp/rcu.hpp"
#endif
#include "../single_user_tlb.hpp"
#include "../untagged_spaces.hpp"
#include "../user_walk.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/interrupt/platform.hpp"

#include <cstddef>

namespace ok::arch::execution
{
namespace
{
constexpr u32 pte_valid = 1, pte_read = 2, pte_write = 4, pte_execute = 8, pte_user = 16, pte_accessed = 64,
              pte_dirty = 128;

struct alignas(page_size) Table
{
    std::array<u32, 1024> entries{};
};

using LeafPages = InstalledLeaves<(user_begin >> 22), ((user_end - user_begin) >> 22)>;

// Each space owns a root table and one leaf table per 4 MiB of user window it
// maps, all from table storage the M-mode kernel reaches untranslated.
struct Space
{
    Table* root{};
    MappingView mappings{};
    LeafPages leaves{};
};

constinit UntaggedSpaces<Space> spaces;
#if !defined(OK_ARCH_SMP_START)
constinit arch::detail::SingleUserTlb user_tlb;
// Driver-backed pages (execution.hpp), keyed by their space's root table: the
// leaves hold their translations and user copies find them here.
constinit DevicePageCache<device_page_cache_entries> device_pages;
#endif
bool initialized{false};
#if defined(OK_ARCH_SMP_START)
struct alignas(64) CpuBlock
{
    uptr logical{}, user_mie{};
    u64 user_deadline{};
    bool entering{};
};

static_assert(
    offsetof(CpuBlock, logical) == 0 && offsetof(CpuBlock, user_mie) == 4 && offsetof(CpuBlock, user_deadline) == 8
);

extern "C"
{
    constinit CpuBlock ok_rv32_cpu_blocks[ok::smp::max_cpus]{};
}

CpuBlock& this_cpu()
{
    CpuBlock* block;
    asm("mv %0, tp" : "=r"(block));
    return *block;
}

extern "C" uptr ok_riscv_cpu_block(u32 cpu, uptr) noexcept
{
    auto& block = ok_rv32_cpu_blocks[cpu];
    block.logical = cpu;
    return reinterpret_cast<uptr>(&block);
}

extern "C" void ok_riscv_secondary_execution() noexcept
{
    asm volatile("csrw pmpaddr0, %0; csrw pmpcfg0, %1; csrw satp, zero; sfence.vma; fence.i"
                 :
                 : "r"(~uptr{0}), "r"(uptr{0x1f})
                 : "memory");
    riscv::Clint::set_compare(~u64{0});
}
#else
bool entering{false};
constexpr uptr user_asid = uptr{1} << 22;
bool tagged{};
#endif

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

u32 table_entry(const Table& table)
{
    return (reinterpret_cast<uptr>(&table) >> 2) | pte_valid;
}

Result<Table*> allocate_table()
{
    auto page = allocate_table_pages(1);
    if (!page)
    {
        return page.status();
    }
    return reinterpret_cast<Table*>(page.value());
}

// Leaf tables first, then the fixed tables; the first refused release is
// reported.
Status release_tables(Space& space)
{
    Status result{};
    auto release = [&](Table*& table)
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
    };
    if (space.root)
    {
        space.leaves.visit(
            [&](usize index)
            {
                if (auto& entry = space.root->entries[index]; entry & pte_valid)
                {
                    auto* leaf = reinterpret_cast<Table*>((entry >> 10) << 12);
                    release(leaf);
                    entry = 0;
                }
            }
        );
    }
    release(space.root);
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
    u32 flags = pte_valid | pte_user | pte_accessed | pte_dirty;
    if (page.flags & page_read)
    {
        flags |= pte_read;
    }
    if (page.flags & page_write)
    {
        flags |= pte_write;
    }
    if (page.flags & page_execute)
    {
        flags |= pte_execute;
    }
    return static_cast<u32>(page.physical_address >> 2) | flags;
}

extern "C" void ok_rv32_enter_native(UserFrame* frame, uptr satp, Trap* trap, uptr stack_top, uptr fence);
#if !defined(OK_ARCH_SMP_START)
// mie for user mode, read by the entry assembly, which records the user
// quantum's mtimecmp expiry.
extern "C"
{
    constinit uptr ok_rv_user_mie = 0x80;
    constinit u64 ok_rv_user_deadline = 0;
}
#endif
static_assert(offsetof(UserFrame, pc) == 128);
static_assert(offsetof(UserFrame, sp) == 132);
static_assert(offsetof(UserFrame, flags) == 136);
static_assert(offsetof(UserFrame, fp_state) == 160);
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
    for (const auto& cpu : ok_rv32_cpu_blocks)
    {
        report.executing |= cpu.entering;
    }
#else
    report.executing = entering;
#endif
    spaces.each(
        [&](const Space& space, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += 1 + space.leaves.size();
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
    // The virt kernel remains in M-mode. U-mode uses Sv32 and returns directly
    // to the machine trap vector; no supervisor kernel mapping is exposed.
    uptr hart = 0;
    asm volatile("csrr %0, mhartid" : "=r"(hart));
    if (hart != 0)
    {
        return Status::unsupported("native initialization requires the boot hart");
    }
#if defined(OK_ARCH_SMP_START)
    ok_riscv_secondary_execution();
#else
    const uptr all_memory = ~uptr{0};
    const uptr permission = 0x1f; // PMP NAPOT region, R/W/X; PTEs enforce U access.
    asm volatile("csrw pmpaddr0, %0\ncsrw pmpcfg0, %1" ::"r"(all_memory), "r"(permission) : "memory");
    // M-mode runs untranslated. Probe the low WARL ASID bit under Sv32.
    uptr saved, probed;
    const uptr probe = (uptr{1} << 31) | user_asid;
    asm volatile("csrr %0, satp\ncsrw satp, %2\ncsrr %1, satp\ncsrw satp, %0\nsfence.vma zero, zero"
                 : "=&r"(saved), "=&r"(probed)
                 : "r"(probe)
                 : "memory");
    tagged = (probed & probe) == probe;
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
    for (Table** table : {&space.root})
    {
        auto allocated = allocate_table();
        if (!allocated)
        {
            return fail(allocated.status());
        }
        *table = allocated.value();
    }
    for (const auto& page : mappings)
    {
        if (!page.flags && !page.deferred)
        {
            continue; // PROT_NONE has no user translation.
        }
        auto& directory_entry = space.root->entries[page.virtual_address >> 22];
        if (directory_entry == 0)
        {
            auto table = allocate_table();
            if (!table)
            {
                return fail(table.status());
            }
            store_descriptor(directory_entry, table_entry(*table.value()));
            space.leaves.add(page.virtual_address >> 22);
        }
        if (!page.flags)
        {
            continue; // A reservation needs its table before first touch.
        }
        auto* leaf = reinterpret_cast<Table*>((directory_entry >> 10) << 12);
        leaf->entries[(page.virtual_address >> 12) & 1023u] = leaf_entry(page);
    }
    space.mappings = mappings;
    asm volatile("fence rw,rw\nfence.i" ::: "memory");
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
    auto& entering = this_cpu().entering;
#endif
    if (entering)
    {
        return Status::busy("cannot remap an executing address space");
    }
    if (!admissible(mapping) || mapping.flags == 0)
    {
        return Status::invalid_argument("invalid Sv32 user remap");
    }
    const auto middle = stored->root->entries[mapping.virtual_address >> 22];
    if ((middle & pte_valid) == 0)
    {
        return Status::not_found("native user page has no translation");
    }
    auto& entry = reinterpret_cast<Table*>((middle >> 10) << 12)->entries[(mapping.virtual_address >> 12) & 1023u];
    if ((entry & pte_valid) == 0)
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
    asm volatile("fence rw,rw\nfence.i" ::: "memory");
    return Status::success();
}

// The leaf entry of a user page under `root`, allocating its leaf table when
// `leaves` is given; nullptr if it has none.
static u32* leaf_slot(Table& root, uptr address, LeafPages* leaves)
{
    auto& directory_entry = root.entries[address >> 22];
    if ((load_descriptor(directory_entry) & pte_valid) == 0)
    {
        if (!leaves)
        {
            return nullptr;
        }
        auto table = allocate_table();
        if (!table)
        {
            return nullptr;
        }
        store_descriptor(directory_entry, table_entry(*table.value()));
        leaves->add(address >> 22);
    }
    return &reinterpret_cast<Table*>((load_descriptor(directory_entry) >> 10) << 12)->entries[(address >> 12) & 1023u];
}

#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)
Reference sample_reference(const AddressSpace& space, uptr address)
{
    auto* value = lookup(space);
    if (!value)
    {
        return Reference::recent;
    }
    auto* leaf = leaf_slot(*value->root, address, nullptr);
    if (!leaf || !(*leaf & 1))
    {
        return Reference::recent;
    }
    if (!(*leaf & pte_accessed))
    {
        return Reference::cold;
    }
#if defined(OK_ARCH_SMP_START)
    std::atomic_ref<u32>{*leaf}.fetch_and(~pte_accessed, std::memory_order_release);
    drain_translation(space.root);
#else
    *leaf &= ~pte_accessed;
    user_tlb.changed();
#endif
    asm volatile("fence rw,rw" ::: "memory");
    return Reference::recent;
}
#endif

Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
#if defined(OK_ARCH_SMP_START)
    auto& entering = this_cpu().entering;
#endif
    if (entering)
    {
        return Status::busy("cannot update an executing address space");
    }

    struct Tables
    {
        Space& value;
        StagedTables<Table> staged{};

        LeafCursor<u32, 1024> cursor{};
        bool changed{};

        u32* word(uptr address)
        {
            return cursor.get(address, [&](uptr base) { return leaf_slot(*value.root, base, nullptr); });
        }

        void install(usize index, Table* table)
        {
            store_descriptor(value.root->entries[index], table_entry(*table));
            value.leaves.add(index);
            cursor.installed();
        }

        Status prepare(const PageMapping& page, bool described)
        {
            if (!admissible(page))
            {
                return Status::invalid_argument("invalid Sv32 user mapping");
            }
            if (!page.flags && !page.deferred)
            {
                return {}; // PROT_NONE has no user translation.
            }
            const auto* entry = word(page.virtual_address);
            if (!entry)
            {
                return staged.stage(page.virtual_address >> 22, allocate_table);
            }
            return !described && *entry ? Status::already_exists("user page has a translation no record describes")
                                        : Status{};
        }

        void write(const PageMapping& page)
        {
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
        asm volatile("fence rw,rw\nfence.i" ::: "memory");
    }
    return status;
}

#if !defined(OK_ARCH_SMP_START)
static void clear_device_leaf(const DevicePageCache<device_page_cache_entries>::Entry& entry)
{
    if (auto* leaf = leaf_slot(*reinterpret_cast<Table*>(entry.key), entry.page.virtual_address, nullptr))
    {
        *leaf = 0;
    }
}

// Driver-backed pages (execution.hpp). The leaf takes the translation and the
// cache the record user copies read; the next entry fences edits. Sv32
// has no page attribute: RAM pages are cached.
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
    auto* leaf = leaf_slot(*stored->root, page.virtual_address, &stored->leaves);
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
    asm volatile("fence rw,rw" ::: "memory");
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
    asm volatile("fence rw,rw" ::: "memory");
    return cleared;
}

Status destroy_space(AddressSpace& space)
{
#if defined(OK_ARCH_SMP_START)
    auto& entering = this_cpu().entering;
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
    frame.pc = entry;
    frame.sp = stack;
    frame.registers[2] = stack;
    return frame;
}

// CLINT mtime, the counter mtimecmp compares against.
u64 machine_time()
{
    const auto* time = reinterpret_cast<volatile u32*>(uptr{0x200bff8});
    u32 high, low;
    do
    {
        high = time[1];
        low = time[0];
    } while (time[1] != high);
    return (u64{high} << 32) | low;
}

// A device interrupt in user mode: claim the PLIC source and run its top half
// once the interrupt service owns the PLIC, otherwise only complete it.
void complete_irq(Trap& trap)
{
    if (trap.kind == TrapKind::timer)
    {
#if defined(OK_ARCH_SMP_START)
        if (this_cpu().logical)
        {
            smp::local_tick();
            return;
        }
        const auto ok_rv_user_deadline = this_cpu().user_deadline;
#endif
        const u64 now = machine_time();
        interrupt::record_timer_latency(
            interrupt::TimerWake::user,
            now > ok_rv_user_deadline ? now - ok_rv_user_deadline : 0,
            arch::clock_frequency()
        );
        ok_interrupt_tick();
    }
    if (trap.kind != TrapKind::interrupt)
    {
        return;
    }
#if defined(OK_ARCH_SMP_START)
    if ((trap.error_code & 0xff) == 3)
    {
        riscv::Clint::clear_software();
        static_cast<void>(smp::receive_ipi());
        return;
    }
    const u32 source = riscv::Plic::claim();
#else
    auto& claim = *reinterpret_cast<volatile u32*>(uptr{0x0c200004});
    const u32 source = claim;
#endif
    trap.vector = source;
    if (source == 0)
    {
        return;
    }
    if (interrupt::platform_irqs_started())
    {
        ok_interrupt_top_half(static_cast<interrupt::IrqLine>(source));
    }
    else
    {
#if defined(OK_ARCH_SMP_START)
        riscv::Plic::complete(source);
#else
        claim = source;
#endif
    }
}

static Result<Trap> enter_impl(AddressSpace& space, UserFrame& frame, uptr stack_top)
{
    auto* stored = lookup(space);
    if (!initialized || stored == nullptr)
    {
        return Status::not_initialized("native address space is unavailable");
    }
#if defined(OK_ARCH_SMP_START)
    auto& entering = this_cpu().entering;
#endif
    if (entering)
    {
        return Status::busy("nested native entry is unsupported");
    }
#if defined(OK_ARCH_SMP_START)
    const bool executable = (translation(space, frame.pc).flags & page_execute) != 0;
#else
    const auto* entry = mapping(*stored, frame.pc);
    const bool executable = entry && (entry->flags & page_execute);
#endif
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if (!executable || (frame.pc & 1) != 0 || frame.sp <= user_begin || frame.sp > user_end)
    {
        return Status::invalid_argument("invalid user entry frame");
    }
    uptr saved_status;
    asm volatile("csrrc %0, mstatus, %1" : "=r"(saved_status) : "r"(uptr{8}) : "memory");
    entering = true;
    // User mode takes the machine timer and, once the interrupt service owns the
    // PLIC, machine external interrupts.
#if defined(OK_ARCH_SMP_START)
    this_cpu().user_mie =
        riscv::mie_mtie | riscv::mie_msie | (interrupt::platform_irqs_started() ? riscv::mie_meie : 0);
#else
    ok_rv_user_mie = interrupt::platform_irqs_started() ? 0x880 : 0x80;
#endif
    Trap trap{};
    const uptr satp = (uptr{1} << 31) | (space.root >> 12);
#if defined(OK_ARCH_SMP_START)
    ok_rv32_enter_native(&frame, satp, &trap, stack_top, ~uptr{0});
    smp::rcu_resume();
#else
    const uptr fence = tagged ? uptr{user_tlb.select(space)} : ~uptr{0};
    ok_rv32_enter_native(&frame, satp | (tagged ? user_asid : 0), &trap, stack_top, fence);
#endif
    entering = false;
    complete_irq(trap);
    // The assembly restored the masked status; re-enable only on the service stack.
    asm volatile("csrs mstatus, %0" : : "r"(saved_status & uptr{8}) : "memory");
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
    Syscall call{.number = frame.registers[17]};
    for (usize i = 0; i < call.arguments.size(); ++i)
    {
        call.arguments[i] = frame.registers[10 + i];
    }
    return call;
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[10] = static_cast<uptr>(value);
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
    if ((entry & (pte_valid | pte_user)) != (pte_valid | pte_user))
    {
        return {};
    }
    return {static_cast<uptr>((entry >> 10) << 12), (entry >> 1) & 7u};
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
