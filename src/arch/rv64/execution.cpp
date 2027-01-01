#include "../installed_leaves.hpp"
#include "../riscv_common/clint.hpp"
#include "../riscv_common/plic.hpp"
#include "../tlb_tags.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/arch/execution_spaces.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/kernel_work.hpp"

#include <cstddef>

namespace ok::arch::execution
{
namespace
{
constexpr u64 pte_valid = 1, pte_read = 2, pte_write = 4, pte_execute = 8, pte_user = 16, pte_accessed = 64,
              pte_dirty = 128;

struct alignas(page_size) Table
{
    std::array<u64, 512> entries{};
};

// Each space owns a root, two middle tables and one leaf table per 2 MiB of
// user window it maps, all from table storage the M-mode kernel reaches
// untranslated.
struct Space
{
    Table* root{};
    Table* middle[2]{};
    MappingView mappings{};
    InstalledLeaves<0, 1024> leaves{};
    detail::TlbSpaceTag tlb{};

    u64& directory(usize index) const
    {
        return middle[index >> 9]->entries[index & 511];
    }
};

constinit SpaceTable<Space, fixed_space_slots> spaces;
// The slot storage is fixed, so entries and user copies validate their space
// lock-free inside their window (ok/smp/bringup.hpp); slot acquire, publish,
// retire and release, space ids and TLB generation bumps are serialized by
// spaces_lock.
constinit smp::RankedSpinLock<smp::LockRank::arch_spaces> spaces_lock{};
using SpacesGuard = smp::RankedSpinLock<smp::LockRank::arch_spaces>::Guard;
constinit detail::TlbSpaceIds space_ids{};
constexpr unsigned satp_asid_shift = 44;
bool initialized{false};

Space* lookup(const AddressSpace& space)
{
    return spaces.find(space);
}

// The leaf word of a user page whose middle entry exists, else nullptr.
u64* leaf_word(const Space& space, uptr address)
{
    if (address >= user_end)
    {
        return nullptr;
    }
    const auto middle = load_directory_entry(space.directory(address >> 21));
    if ((middle & pte_valid) == 0)
    {
        return nullptr;
    }
    return &reinterpret_cast<Table*>((middle >> 10) << 12)->entries[(address >> 12) & 511u];
}

// The leaf entry of a user address, read as the hardware walks it; 0 when
// unmapped (PROT_NONE has no entry). User accesses go through the tables, not
// the runtime's records, which it edits in place before a remap.
u64 leaf(const Space& space, uptr address)
{
    if (address < user_begin || address >= user_end)
    {
        return 0;
    }
    auto* entry = leaf_word(space, address);
    return entry ? std::atomic_ref<u64>{*entry}.load(std::memory_order_acquire) : 0;
}

[[nodiscard]] bool permits(u64 entry, u64 access)
{
    return (entry & (pte_valid | pte_user | access)) == (pte_valid | pte_user | access);
}

[[nodiscard]] uptr frame_of(u64 entry)
{
    return static_cast<uptr>((entry >> 10) << 12);
}

u64 table_entry(const Table& table)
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
    if (space.middle[0] && space.middle[1])
    {
        space.leaves.visit(
            [&](usize index)
            {
                if (auto& entry = space.directory(index); entry & pte_valid)
                {
                    auto* leaf = reinterpret_cast<Table*>((entry >> 10) << 12);
                    release(leaf);
                    entry = 0;
                }
            }
        );
    }
    release(space.middle[1]);
    release(space.middle[0]);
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
           && (page.physical_address & (page_size - 1)) == 0 && (page.physical_address >> 56) == 0
           && (page.flags == 0 || (page.flags & page_read) != 0)
           && (page.flags & (page_write | page_execute)) != (page_write | page_execute)
           && (page.flags & ~(page_read | page_write | page_execute)) == 0;
}

u64 leaf_entry(const PageMapping& page)
{
    u64 flags = pte_valid | pte_user | pte_accessed | pte_dirty;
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
    return static_cast<u64>(page.physical_address >> 2) | flags;
}

// `fence`: 0 keeps the TLB, ~0 flushes it whole on entry and exit (untagged),
// anything else is the ASID whose entries go before U-mode runs.
extern "C" void ok_rv64_enter_native(UserFrame* frame, uptr satp, Trap* trap, uptr stack_top, uptr fence);

// One hart's entry state, reached through tp: boot.S points hart 0 at the
// first block and a started hart gets its block from the start mailbox. The
// logical id comes first (ops.cpp reads it); the entry assembly reads the user
// mie and records the quantum's mtimecmp expiry at the next two offsets.
struct alignas(64) CpuBlock
{
    uptr logical{};
    uptr user_mie{};
    u64 user_deadline{};
    uptr hart{};
    std::atomic<bool> executing{};
    // The satp ASIDs this hart gives user spaces; untagged without ASIDLEN.
    detail::CpuTlbTags tlb_tags{};
};

static_assert(
    offsetof(CpuBlock, logical) == 0 && offsetof(CpuBlock, user_mie) == 8 && offsetof(CpuBlock, user_deadline) == 16
);

CpuBlock& this_cpu()
{
    CpuBlock* block;
    asm("mv %0, tp" : "=r"(block));
    return *block;
}

static_assert(offsetof(UserFrame, pc) == 256);
static_assert(offsetof(UserFrame, sp) == 264);
static_assert(offsetof(UserFrame, flags) == 272);
static_assert(offsetof(UserFrame, fp_state) == 304);
static_assert(offsetof(Trap, kernel_stack_pointer) == 24);
static_assert(offsetof(Trap, vector) == 4);
static_assert(offsetof(Trap, error_code) == 8);
static_assert(offsetof(Trap, fault_address) == 16);
} // namespace
} // namespace ok::arch::execution

extern "C"
{
    constinit std::array<ok::arch::execution::CpuBlock, ok::smp::max_cpus> ok_rv64_cpu_blocks{};
    // execution.S: the machine-mode fault vector of the kernel.
    void ok_rv64_kernel_fault() noexcept;
}

namespace ok::arch::execution
{
namespace
{
// PMP entry 0 as one NAPOT region over all memory, R/W/X: U-mode runs only
// under a PMP match, and the PTEs enforce its access. Each hart has its own.
void allow_user_memory()
{
    const uptr all_memory = ~uptr{0};
    const uptr permission = 0x1f;
    asm volatile("csrw pmpaddr0, %0\ncsrw pmpcfg0, %1" ::"r"(all_memory), "r"(permission) : "memory");
}

// ASIDLEN is WARL: write ones to the whole ASID field and count what sticks,
// lowest bits first. The M-mode kernel never translates, so a transient Sv39
// satp with no root is harmless.
void prepare_tlb_tags(CpuBlock& cpu)
{
    uptr saved, probed;
    const uptr probe = (uptr{8} << 60) | (uptr{0xffff} << satp_asid_shift);
    asm volatile("csrr %0, satp\ncsrw satp, %2\ncsrr %1, satp\ncsrw satp, %0\nsfence.vma zero, zero"
                 : "=&r"(saved), "=&r"(probed)
                 : "r"(probe)
                 : "memory");
    u32 bits = 0;
    while (bits < 16 && ((probed >> (satp_asid_shift + bits)) & 1) != 0)
    {
        ++bits;
    }
    cpu.tlb_tags.configure(bits);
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
        smp::max_cpus,
        false,
        [](u32 cpu) -> const auto& { return ok_rv64_cpu_blocks[cpu].tlb_tags; }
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
    for (const auto& block : ok_rv64_cpu_blocks)
    {
        report.executing = report.executing || block.executing.load(std::memory_order_acquire);
    }
    spaces.each(
        [&](const Space& space, uptr root)
        {
            ++report.address_spaces;
            report.table_pages += 3 + space.leaves.size();
            if (!space.root || !space.middle[0] || !space.middle[1] || root != reinterpret_cast<uptr>(space.root)
                || space.mappings.empty() || !space.mappings.valid())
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
    // The virt kernel remains in M-mode. U-mode uses Sv39 and returns directly
    // to the machine trap vector; no supervisor kernel mapping is exposed.
    // Started harts set up their own part (ok_riscv_secondary_execution).
    if (riscv::Clint::hart_id() != 0)
    {
        return Status::unsupported("native virt execution initializes on boot hart 0");
    }
    // boot.S already did; probes that link this backend alone rely on it here.
    asm volatile("mv tp, %0" : : "r"(&ok_rv64_cpu_blocks[0]) : "memory");
    allow_user_memory();
    prepare_tlb_tags(ok_rv64_cpu_blocks[0]);
    initialized = true;
    return Status::success();
}

Result<AddressSpace> create_space(MappingView mappings)
{
    if (!initialized)
    {
        return Status::not_initialized("native execution is not initialized");
    }
    if (!admit_mappings(mappings, admissible))
    {
        return Status::invalid_argument("invalid native user mapping directory or permissions");
    }
    auto entry = []() -> Result<decltype(spaces)::Entry*>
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
    auto& space = entry.value()->space;
    auto fail = [&](Status status)
    {
        static_cast<void>(release_tables(space));
        const SpacesGuard guard(spaces_lock);
        static_cast<void>(spaces.release(space));
        return status;
    };
    for (Table** table : {&space.root, &space.middle[0], &space.middle[1]})
    {
        auto allocated = allocate_table();
        if (!allocated)
        {
            return fail(allocated.status());
        }
        *table = allocated.value();
    }
    space.root->entries[0] = table_entry(*space.middle[0]);
    space.root->entries[1] = table_entry(*space.middle[1]);
    auto open = [&](usize index) -> Result<u64*>
    {
        auto& directory_entry = space.directory(index);
        if (directory_entry == 0)
        {
            auto table = allocate_table();
            if (!table)
            {
                return table.status();
            }
            directory_entry = table_entry(*table.value());
            space.leaves.add(index);
        }
        return &reinterpret_cast<Table*>((directory_entry >> 10) << 12)->entries[0];
    };
    if (auto status = build_leaves<true, 1024>(mappings, open, leaf_entry); !status)
    {
        return fail(status);
    }
    space.mappings = mappings;
    asm volatile("fence rw,rw\nfence.i" ::: "memory");
    {
        const SpacesGuard guard(spaces_lock);
        spaces.publish(*entry.value(), reinterpret_cast<uptr>(space.root));
    }
    return spaces.handle(*entry.value());
}

// New stores visible to every walker and this hart's instruction fetch, then
// the generation moves.
static void publish_leaves(Space& stored)
{
    asm volatile("fence rw,rw\nfence.i" ::: "memory");
    const SpacesGuard guard(spaces_lock);
    stored.tlb.changed();
}

// Order code stores before sending active harts through the entry fence.i.
static void settle_leaves(const AddressSpace& space, Space& stored)
{
    publish_leaves(stored);
    static_cast<void>(smp::quiesce_root(space.root));
}

// Writer order (the owning process's mm held) for the present leaves of
// `mappings`. A frame change, new code or switch from execute to write
// clears the leaf first. It is written only after quiesce_root, then the
// generation moves again (a hart may have cached the invalid entry in the
// gap): no hart reaches the old and the new frame at the same time. A user
// access in the gap faults (the runtime resumes it once the page is mapped)
// and a kernel copy fails (uaccess retries). A hart that cached an old entry
// fences it at its next entry: untagged harts fence every entry, and a tagged
// one fences the ASID once the generation moved. The caller frees what an old
// entry reached only after this returns.
static Status rewrite(const AddressSpace& space, Space& stored, MappingView mappings)
{
    LeafCursor<u64, 512> cursor;
    auto leaf_at = [&](uptr address)
    { return cursor.get(address, [&](uptr base) { return leaf_word(stored, base); }); };
    Status result{};
    usize changed = 0, moved = 0, done = 0;
    bool drain_writers = false;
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
            result = Status::invalid_argument("invalid Sv39 user remap");
            break;
        }
        auto* entry = leaf_at(mapping.virtual_address);
        const auto old = entry ? std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) : 0;
        if ((old & pte_valid) == 0)
        {
            result = Status::not_found("native user page has no translation");
            break;
        }
        const auto replacement = leaf_entry(mapping);
        const bool move = frame_of(old) != frame_of(replacement)
                          || (!(old & pte_execute) && (mapping.flags & page_execute))
                          || ((old & pte_execute) && (mapping.flags & page_write));
        drain_writers |= (old & pte_write) && (mapping.flags & page_execute) && frame_of(old) == frame_of(replacement);
        std::atomic_ref<u64>{*entry}.store(move ? 0 : replacement, std::memory_order_release);
        moved += move ? 1 : 0;
        ++changed;
    }
    if (changed == 0)
    {
        return result;
    }
    if (drain_writers)
    {
        settle_leaves(space, stored);
    }
    settle_leaves(space, stored);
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
    publish_leaves(stored);
    return result;
}

#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)
Reference sample_reference(const AddressSpace& space, uptr address)
{
    auto* value = lookup(space);
    if (!value)
    {
        return Reference::recent;
    }
    auto* leaf = leaf_word(*value, address);
    if (!leaf)
    {
        return Reference::recent;
    }
    const auto old = std::atomic_ref<u64>{*leaf}.fetch_and(~pte_accessed, std::memory_order_acq_rel);
    if (!(old & 1))
    {
        return Reference::recent;
    }
    if (!(old & pte_accessed))
    {
        return Reference::cold;
    }
    settle_leaves(space, *value);
    return Reference::recent;
}
#endif

Status remap(const AddressSpace& space, const PageMapping& mapping)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
    if (mapping.flags == 0)
    {
        return Status::invalid_argument("invalid Sv39 user remap");
    }
    return rewrite(space, *stored, MappingView{&mapping, 1});
}

// A run of records shares the same quiescence.
Status protect(const AddressSpace& space, MappingView mappings)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
    return rewrite(space, *stored, mappings);
}

// Publish only fully zeroed tables to concurrent walkers.
static void install_table(Space& value, usize index, Table* table)
{
    asm volatile("fence rw,rw" ::: "memory");
    const SpacesGuard guard(spaces_lock);
    std::atomic_ref<u64>{value.directory(index)}.store(table_entry(*table), std::memory_order_release);
    value.leaves.add(index);
}

// Pages that appear, go or change (execution.hpp), in update_tables' order.
Status update_space(const AddressSpace& space, MappingView previous, MappingView next)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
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
                return Status::invalid_argument("invalid Sv39 user mapping");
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
            return !described && (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & pte_valid)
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
            settle_leaves(space, value);
        }

        void publish()
        {
            publish_leaves(value);
        }
    };

    auto status = update_tables<true>(previous, next, Tables{space, *stored});
    if (status)
    {
        stored->mappings = next;
    }
    return status;
}

void prepare_device_code(const AddressSpace& space)
{
    if (auto* stored = lookup(space))
    {
        settle_leaves(space, *stored);
    }
}

// Driver-backed pages (execution.hpp). Sv39 without Svpbmt has no page
// attribute: RAM pages are cached (device_page_attribute grants 0).
Status insert_device_page(const AddressSpace& space, const PageMapping& page)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::not_found("stale native address space");
    }
    if (!admissible(page) || page.flags == 0)
    {
        return Status::invalid_argument("invalid driver-backed user page");
    }
    if (!leaf_word(*stored, page.virtual_address))
    {
        auto table = allocate_table();
        if (!table)
        {
            return table.status();
        }
        install_table(*stored, page.virtual_address >> 21, table.value());
    }
    auto* entry = leaf_word(*stored, page.virtual_address);
    if (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & pte_valid)
    {
        return Status::already_exists("driver-backed user page already has a translation");
    }
    publish_leaf(std::atomic_ref<u64>{*entry}, leaf_entry(page));
    // A hart may have cached the invalid entry: the generation moves, so a
    // tagged hart fences the ASID at its next entry (untagged ones always do).
    publish_leaves(*stored);
    return Status::success();
}

Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages)
{
    const SpacesGuard guard(spaces_lock);
    auto* stored = lookup(space);
    if (stored == nullptr || address < user_begin || address >= user_end || pages > (user_end - address) / page_size)
    {
        return usize{0};
    }
    usize cleared = 0;
    for (usize index = 0; index < pages; ++index)
    {
        ok::smp::rcu_checkpoint();
        auto* entry = leaf_word(*stored, address + index * page_size);
        if (entry == nullptr || (std::atomic_ref<u64>{*entry}.load(std::memory_order_relaxed) & pte_valid) == 0)
        {
            continue;
        }
        std::atomic_ref<u64>{*entry}.store(0, std::memory_order_release);
        ++cleared;
    }
    if (cleared)
    {
        asm volatile("fence rw,rw" ::: "memory");
        stored->tlb.changed();
    }
    return cleared;
}

Status destroy_space(AddressSpace& space)
{
    auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::invalid_argument("stale native address space");
    }
    // Retiring: no new window finds the space; quiesce_root waits for the
    // windows that found it before the tables go back.
    {
        const SpacesGuard guard(spaces_lock);
        static_cast<void>(spaces.retire(*stored));
    }
    static_cast<void>(smp::quiesce_root(space.root));
    const auto released = release_tables(*stored);
    const SpacesGuard guard(spaces_lock);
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

// An interrupt in user mode. The boot hart's timer is the system tick, a
// secondary's only its local tick. An IPI is acknowledged at the CLINT. A
// device line routed to this hart is claimed through its own PLIC context and
// its top half run once the interrupt service owns the PLIC, otherwise only
// completed.
void complete_irq(Trap& trap, const CpuBlock& cpu)
{
    if (trap.kind == TrapKind::timer && cpu.logical != 0)
    {
        smp::local_tick();
    }
    else if (trap.kind == TrapKind::timer)
    {
        const u64 now = riscv::Clint::time();
        interrupt::record_timer_latency(
            interrupt::TimerWake::user,
            now > cpu.user_deadline ? now - cpu.user_deadline : 0,
            arch::clock_frequency()
        );
        ok_interrupt_tick();
    }
    if (trap.kind != TrapKind::interrupt)
    {
        return;
    }
    if ((trap.error_code & 0xff) == 3)
    {
        riscv::Clint::clear_software();
        static_cast<void>(smp::receive_ipi());
        return;
    }
    const u32 source = riscv::Plic::claim();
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
        riscv::Plic::complete(source);
    }
}

static Result<Trap> enter_impl(AddressSpace& space, UserFrame& frame, uptr stack_top)
{
    if (!initialized)
    {
        return Status::not_initialized("native address space is unavailable");
    }
    auto& cpu = this_cpu();
    if (cpu.executing.load(std::memory_order_relaxed))
    {
        return Status::busy("nested native entry is unsupported");
    }
    // The caller opened this hart's user window (begin_user), so the space
    // validated here is not freed before the window closes. A replacement
    // that marked it retiring first is refused here; the shared capture sees
    // the new space and the thread enters that one at its next dispatch.
    const auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::not_initialized("native address space is unavailable");
    }
    const auto tlb = stored->tlb.current();
    // Like Linux, the stack need not be mapped; only an access to it faults (a
    // detached musl thread unmaps its own stack before its exit syscall).
    if ((frame.pc & 1) != 0 || frame.sp <= user_begin || frame.sp > user_end)
    {
        return Status::invalid_argument("invalid user entry frame");
    }
    if (!permits(leaf(*stored, frame.pc), pte_execute))
    {
        return Status::not_found("native entry has no executable translation");
    }
    uptr saved_status;
    asm volatile("csrrc %0, mstatus, %1" : "=r"(saved_status) : "r"(uptr{8}) : "memory");
    cpu.executing.store(true, std::memory_order_release);
    // User mode takes this hart's timer and IPIs and, once the interrupt
    // service owns the PLIC, the device lines routed to this hart.
    cpu.user_mie = riscv::mie_mtie | riscv::mie_msie | (interrupt::platform_irqs_started() ? riscv::mie_meie : 0);
    Trap trap{};
    uptr satp = (uptr{8} << 60) | (space.root >> 12), fence = ~uptr{0};
    if (cpu.tlb_tags.tagged())
    {
        const auto selection = cpu.tlb_tags.select(tlb);
        satp |= uptr{selection.tag} << satp_asid_shift;
        fence = selection.invalidate ? selection.tag : 0;
    }
    ok_rv64_enter_native(&frame, satp, &trap, stack_top, fence);
    ok::smp::rcu_resume();
    cpu.executing.store(false, std::memory_order_release);
    arch::synchronize_published_code();
    complete_irq(trap, cpu);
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

// User accesses walk the tables inside a kernel window. A page whose write
// access is withheld (copy-on-write) fails a write; the runtime's uaccess
// layer resolves it outside the window and retries.
//
// The kernel address of `address` for this access, from one read of its leaf:
// a copy uses the entry it checked, never a second read that a writer may
// have cleared meanwhile (nullptr: not accessible now).
static std::byte* user_bytes(const Space& stored, uptr address, bool write)
{
    const auto entry = leaf(stored, address);
    if (!permits(entry, write ? pte_write : pte_read))
    {
        return nullptr;
    }
    return reinterpret_cast<std::byte*>(frame_of(entry) + (address & (page_size - 1)));
}

bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    const smp::KernelWindow window(space.root);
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
        if (!permits(leaf(*stored, cursor), write ? pte_write : pte_read))
        {
            return false;
        }
        const auto next = (cursor & ~(page_size - 1)) + page_size;
        cursor = next < address + size ? next : address + size;
    }
    return true;
}
#if defined(OK_NATIVE_PROBE_HOOKS)
// The native probe's hook between a copy's range check and its own lookup:
// a regression test retires the space there, as a reap on another hart may.
void (*copy_after_range_hook)(const AddressSpace& space) = nullptr;

inline void after_range(const AddressSpace& space)
{
    if (const auto hook = copy_after_range_hook)
    {
        hook(space);
    }
}
#else
inline void after_range(const AddressSpace&)
{
}
#endif
Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size)
{
    const smp::KernelWindow window(space.root);
    if ((destination == nullptr && size != 0) || !user_range(space, source, size))
    {
        return Status::fault("invalid user read range");
    }
    after_range(space);
    // The second lookup can miss: a writer that marked the space retiring
    // after user_range's lookup (its process exited and was reaped) waits for
    // this window before it frees the tables, but find() no longer names it.
    const auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::fault("user space retired during the copy");
    }
    auto* output = static_cast<std::byte*>(destination);
    for (usize i = 0; i < size;)
    {
        const auto* input = user_bytes(*stored, source + i, false);
        if (input == nullptr)
        {
            return Status::fault("user source page changed during the copy");
        }
        const auto offset = (source + i) & (page_size - 1);
        const usize chunk = size - i < page_size - offset ? size - i : page_size - offset;
        bulk::move(output + i, input, chunk);
        i += chunk;
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size)
{
    const smp::KernelWindow window(space.root);
    if ((source == nullptr && size != 0) || !user_range(space, destination, size, true))
    {
        return Status::fault("invalid user write range");
    }
    after_range(space);
    // As in copy_from_user: the space may have been retired since user_range.
    const auto* stored = lookup(space);
    if (stored == nullptr)
    {
        return Status::fault("user space retired during the copy");
    }
    const auto* input = static_cast<const std::byte*>(source);
    for (usize i = 0; i < size;)
    {
        auto* output = user_bytes(*stored, destination + i, true);
        if (output == nullptr)
        {
            return Status::fault("user destination page changed during the copy");
        }
        const auto offset = (destination + i) & (page_size - 1);
        const usize chunk = size - i < page_size - offset ? size - i : page_size - offset;
        bulk::move(output, input + i, chunk);
        i += chunk;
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
    const auto* stored = lookup(space);
    auto* word = stored == nullptr ? nullptr : user_bytes(*stored, address, write);
    if (word == nullptr)
    {
        return Status::fault("user word is not mapped with the requested access");
    }
    return reinterpret_cast<u32*>(word);
}
} // namespace ok::arch::execution

// Secondary-hart start (smp.cpp): the block a started hart's tp points at,
// and that hart's own part of initialize(), which it runs first.
extern "C" ok::uptr ok_riscv_cpu_block(ok::u32 cpu, ok::uptr hart) noexcept
{
    auto& block = ok_rv64_cpu_blocks[cpu];
    block.logical = cpu;
    block.hart = hart;
    return reinterpret_cast<ok::uptr>(&block);
}

// The machine-mode fault report (execution.S ok_rv64_kernel_fault). The
// kernel runs in M-mode with mstatus.MIE clear, so a trap taken outside a
// user entry is a fault: a bad load, store or fetch. Before this vector it
// went to mtvec 0 and spun there with no word on the console. The report
// writes the trap's registers to the virt UART directly (no console lock:
// the faulting hart may hold it) and halts the hart. A fault inside the
// report halts at once.
namespace
{
constinit std::array<std::atomic<bool>, 16> ok_rv64_faulted{};
constinit std::atomic_flag ok_rv64_fault_uart{};

void fault_putc(char value)
{
    volatile auto* const uart = reinterpret_cast<volatile ok::u8*>(ok::uptr{0x10000000});
    if (value == '\n')
    {
        fault_putc('\r');
    }
    for (ok::u32 spin = 0; spin < 1'000'000 && (uart[5] & (1u << 5)) == 0; ++spin)
    {
    }
    uart[0] = static_cast<ok::u8>(value);
}

void fault_puts(const char* text)
{
    while (*text)
    {
        fault_putc(*text++);
    }
}

void fault_hex(ok::uptr value)
{
    fault_puts("0x");
    for (int shift = 60; shift >= 0; shift -= 4)
    {
        fault_putc("0123456789abcdef"[(value >> shift) & 15]);
    }
}
} // namespace

// One 2 KiB stack per hart id for the report (execution.S switches to it:
// the faulting stack pointer may be the fault).
extern "C"
{
    alignas(16) constinit std::array<std::byte, 16 * 2048> ok_rv64_fault_stacks{};
}

extern "C" [[noreturn]] void ok_rv64_kernel_fault_report(
    ok::uptr cause,
    ok::uptr epc,
    ok::uptr value,
    ok::uptr ra,
    ok::uptr sp,
    ok::uptr hart
) noexcept
{
    if (hart < ok_rv64_faulted.size() && !ok_rv64_faulted[hart].exchange(true, std::memory_order_acq_rel))
    {
        // Other harts' reports go one at a time; a stuck one does not keep this one out.
        bool owned = false;
        for (ok::u32 spin = 0; spin < 10'000'000 && !owned; ++spin)
        {
            owned = !ok_rv64_fault_uart.test_and_set(std::memory_order_acquire);
        }
        fault_puts("\nOK_RV64_KERNEL_FAULT hart=");
        fault_hex(hart);
        fault_puts(" cause=");
        fault_hex(cause);
        fault_puts(" epc=");
        fault_hex(epc);
        fault_puts(" tval=");
        fault_hex(value);
        fault_puts(" ra=");
        fault_hex(ra);
        fault_puts(" sp=");
        fault_hex(sp);
        fault_puts("\n");
        if (owned)
        {
            ok_rv64_fault_uart.clear(std::memory_order_release);
        }
    }
    for (;;)
    {
        asm volatile("wfi");
    }
}

extern "C" void ok_riscv_secondary_execution() noexcept
{
    using namespace ok::arch;
    asm volatile("csrw mie, zero" : : : "memory");
    // A started hart's kernel faults report too (boot.S sets hart 0's).
    asm volatile("csrw mtvec, %0" : : "r"(&ok_rv64_kernel_fault) : "memory");
    riscv::Clint::set_compare(~ok::u64{0});
    execution::allow_user_memory();
    execution::prepare_tlb_tags(execution::this_cpu());
}
