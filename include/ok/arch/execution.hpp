#pragma once

#include "ok/arch/kernel_entry_stack.hpp"
#include "ok/core/types.hpp"

#include <array>
#include <span>

namespace ok::arch::execution
{

inline constexpr usize page_size = 4096;
#if defined(__aarch64__) || defined(__arm__)
// QEMU virt RAM starts at 1 GiB. Only ARM32 shares the low MMIO
// aperture with user translations.
inline constexpr uptr layout_base = 0x10000000;
#if defined(__aarch64__)
inline constexpr uptr user_begin = 0x10000;
#else
inline constexpr uptr user_begin = layout_base;
#endif
inline constexpr uptr user_end = 0x40000000;
#elif defined(__i386__) || defined(__x86_64__) || (defined(__riscv) && __riscv_xlen == 64)
inline constexpr uptr user_begin = 0x10000;
inline constexpr uptr user_end = 0x80000000;
// Keep automatic placements independent of the lowest fixed load address.
inline constexpr uptr layout_base = 0x40000000;
#else
inline constexpr uptr user_begin = 0x40000000;
inline constexpr uptr user_end = 0x80000000;
inline constexpr uptr layout_base = user_begin;
#endif
// Every page of the user window can carry one mapping record.
inline constexpr usize user_window_pages = (user_end - user_begin) / page_size;

enum PageFlags : u8
{
    page_read = 1,
    page_write = 2,
    page_execute = 4,
};

// Backing addresses are supervisor direct pointers, like PhysicalFrame::address.
// Physical pages must belong to the caller's reserved, page-aligned backing
// storage. The backend allocates page tables, never application data pages.
struct PageMapping
{
    uptr virtual_address{0};
    uptr physical_address{0};
    u8 flags{page_read};
    // Runtime bookkeeping that backends ignore: write access is intended but
    // withheld for private copy-on-write or the first store to a file page.
    u8 copy_on_write{0};
    // The memory attribute (memory::MappingAttribute: 0 cached, 1
    // write-combining, 2 uncached). Records are always cached; a driver-backed
    // page (insert_device_page) carries what device_page_attribute granted.
    u8 attribute{0};
    // Named tmpfs file slot or ordinary file alias across EOF invalidation.
    u8 shm{};
    u16 shm_slot{};
    bool private_anonymous : 1 {};
    bool sealed_readonly : 1 {}; // FUTURE_WRITE preserves older aliases.
    // No frame or PTE yet. Low bits hold intended access.
    u8 deferred{};
    u32 shm_page{};
    // Only this portion of a cached ELF page comes from the file.
    u16 image_start{}, image_size{};
    const std::byte* image{};

    static constexpr u8 shm_revoked = 64;
    u32 block_id{};
    u8 sampled_access{};
    bool locked{}, aged{}, recent{};
    static constexpr u8 demand_zero = 8, demand_shared = 16, demand_image = 32, demand_packed = 64;
    static constexpr u8 demand_guard = 128;

    [[nodiscard]] constexpr bool guarded() const
    {
        return (deferred & ~7) == demand_guard;
    }

    [[nodiscard]] constexpr bool packed() const
    {
        return (deferred & ~7) == demand_packed;
    }

    [[nodiscard]] constexpr bool reservation() const
    {
        const auto kind = deferred & ~7;
        return (kind == demand_zero || kind == demand_shared || kind == demand_image
                || ((packed() || guarded()) && private_anonymous && !locked && !attribute))
               && (kind == demand_image) == (image != nullptr)
               && (!image || (image_size && usize(image_start) + image_size <= page_size)) && !physical_address
               && !flags && !copy_on_write && !shm && (deferred & 6) != 6 && virtual_address >= user_begin
               && virtual_address < user_end && !(virtual_address % page_size);
    }
};

// An mm writer saved the replaced slice before editing the directory.
// Only the previous view carries this synchronous undo log.
struct MappingChange
{
    const PageMapping* saved{};
    usize first{}, removed{}, inserted{};
};

// The attribute a driver-backed user page gets on this profile for a request
// (0 cached, 1 write-combining, 2 uncached), following the kernel mapping
// grant table (ok/arch/kernel_mappings.hpp): x86_64 (PAT), aarch64 (MAIR),
// ppc (WIMGE) and loongarch64 (MAT) express all three; MIPS has cached and
// uncached; the rest map RAM pages cached (their memory map decides).
[[nodiscard]] constexpr u8 device_page_attribute(u8 requested)
{
    if (requested > 2)
    {
        return 2;
    }
#if defined(__x86_64__) || defined(__aarch64__) || defined(__powerpc__) || defined(__PPC__) || defined(__loongarch64)
    return requested;
#elif defined(__mips__)
    return requested ? u8{2} : u8{0};
#else
    return 0;
#endif
}

// Contiguous records in strictly ascending virtual-address order. A backend
// may retain the view while the address space it created from it exists: the
// owner publishes edits through remap() or update_space() under mm. Only
// single-CPU refill backends read the records directly. Zero flags mean no
// translation, either PROT_NONE or a reservation awaiting first touch.
struct MappingView
{
    const PageMapping* records{};
    usize count{};
    const MappingChange* change{};

    constexpr MappingView() = default;

    constexpr MappingView(std::span<const PageMapping> contiguous)
        : records(contiguous.data())
        , count(contiguous.size())
    {
    }

    constexpr MappingView(const PageMapping* data, usize size)
        : records(data)
        , count(size)
    {
    }

    template <usize N>
    constexpr MappingView(const std::array<PageMapping, N>& data)
        : MappingView(data.data(), N)
    {
    }

    template <usize N>
    constexpr MappingView(const PageMapping (&data)[N])
        : MappingView(data, N)
    {
    }

    [[nodiscard]] constexpr usize size() const
    {
        return count;
    }

    [[nodiscard]] constexpr bool empty() const
    {
        return count == 0;
    }

    // Validate the public directory before a backend indexes it: bounded by
    // the user window, present when nonempty and strictly ascending, which
    // also excludes duplicate pages.
    [[nodiscard]] constexpr bool valid() const
    {
        if (count > user_window_pages || (count && !records))
        {
            return false;
        }
        for (usize index = 1; index < count; ++index)
        {
            if (records[index].virtual_address <= records[index - 1].virtual_address)
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr const PageMapping& operator[](usize index) const
    {
        return records[index];
    }

    [[nodiscard]] constexpr const PageMapping* begin() const
    {
        return records;
    }

    [[nodiscard]] constexpr const PageMapping* end() const
    {
        return records + count;
    }

    // The record of the page holding `address`, or null.
    [[nodiscard]] constexpr const PageMapping* find(uptr address) const
    {
        const uptr page = address & ~uptr{page_size - 1};
        usize low = 0, high = count;
        while (low < high)
        {
            const usize middle = low + (high - low) / 2;
            if (records[middle].virtual_address < page)
            {
                low = middle + 1;
            }
            else
            {
                high = middle;
            }
        }
        return low < count && records[low].virtual_address == page ? &records[low] : nullptr;
    }
};

struct AddressSpace
{
    uptr root{0};
    u32 slot{0};
    u32 generation{0};
};

// Serialized boot-CPU snapshot of backend slots, independent of process records.
// Includes allocated slots whose handles were never published to a process.
// `table_pages` counts the table-storage pages the backend holds, including its
// slot table; static kernel tables are excluded. These backends retire
// synchronously; runtime page/pin/quarantine owners are reported separately.
struct OwnershipReport
{
    Status failure{};
    usize address_spaces{};
    usize table_pages{};
    bool executing{};
};

[[nodiscard]] OwnershipReport ownership_report() noexcept;
// Shutdown retirement, after the last space was destroyed: returns the
// backend's address-space slot table storage (a fixed table is otherwise
// kept for lock-free lookups). Busy while a space or a native entry remains.
[[nodiscard]] Status release_idle_tables() noexcept;

// Register slots are architecture-private; use syscall()/set_return_value().
// A complete copy preserves a suspended user thread, including FP/SIMD and TLS.
// AVX/SVE and hardware SMP execution are not enabled by these native backends.
struct alignas(16) UserFrame
{
    std::array<uptr, 32> registers{};
    uptr pc{0};
    uptr sp{0};
    uptr flags{0};
    uptr fs_base{0};
    uptr gs_base{0};
    alignas(16) std::array<u8, 512> fp_state{};
};

struct Syscall
{
    uptr number{0};
    std::array<uptr, 6> arguments{};
};

enum class TrapKind : u8
{
    syscall,
    timer,
    page_fault,
    exception,
    // A device interrupt preempted user code; its top half already ran. The
    // thread resumes like a timer preemption but is not charged a CPU tick.
    interrupt,
};

struct Trap
{
    TrapKind kind{TrapKind::exception};
    u32 vector{0};
    uptr error_code{0};
    uptr fault_address{0};
    uptr kernel_stack_pointer{0};
};

[[nodiscard]] bool supported() noexcept;
Status initialize();
// Translation-table storage, supplied by the native runtime that owns user
// memory: `pages` zero-filled frames whose first address is aligned to
// `alignment` and is both the supervisor pointer and the address the
// translation hardware walks. Backends hold tables and slot records here only
// while an address space needs them and release each run as allocated.
[[nodiscard]] Result<uptr> allocate_table_pages(usize pages, usize alignment = page_size);
Status release_table_pages(uptr address, usize pages);
Result<AddressSpace> create_space(MappingView mappings);
Status destroy_space(AddressSpace& space);
// Re-synchronizes one present translation with its record after the runtime
// changed that record in place (physical frame and/or flags). The handle stays
// valid; only accessible records with an existing translation qualify. Not
// while the space executes. remap() and destroy_space() are the translation
// writers: the caller holds the owning process's mm, and each returns only
// after every window that could still use the old translation closed
// (quiesce_root), so the caller may free what it reached. Where other CPUs
// run (x86_64, aarch64, rv64) a new frame is installed only after that: the
// page is unmapped meanwhile, so no CPU reaches the old and the new frame at
// the same time. A user access in that gap faults and a kernel copy fails;
// the runtime resumes the one and retries the other holding mm.
Status remap(const AddressSpace& space, const PageMapping& mapping);

enum class Reference : u8
{
    cold,
    recent,
    probe
};
#if defined(OK_MEMORY_PRESSURE) && defined(OK_KERNEL_FREESTANDING)                                                     \
    && (defined(OK_ARCH_TARGET_I386) || defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_AARCH64)              \
        || defined(OK_ARCH_TARGET_RV32) || defined(OK_ARCH_TARGET_RV64))
// Under the mm writer. A missing or stale leaf cannot be counted cold.
Reference sample_reference(const AddressSpace& space, uptr address);
#else
inline Reference sample_reference(const AddressSpace&, uptr)
{
    return Reference::probe;
}
#endif
// remap() for every record of `mappings` whose access the runtime changed in
// place (the same frames; fork withholds write access), with one quiesce.
// Records without access (PROT_NONE) are skipped; every other one needs its
// translation. The same writer contract as remap().
Status protect(const AddressSpace& space, MappingView mappings);
// Moves a live space from the directory `previous`, which describes it now, to
// `next`: pages may appear, go, or change frame or access, and the handle stays
// valid. Only translations whose record differs are touched. A backend that
// keeps a view keeps `next` from here on. The same writer contract as remap():
// on return no CPU or window uses a translation `next` does not describe, so
// the caller may free what only `previous` reached. A refusal (a leaf table
// that could not be had, an inadmissible record) changes nothing. The changed
// pages hold no driver-backed translation.
Status update_space(const AddressSpace& space, MappingView previous, MappingView next);

// Driver-backed user pages (GPU plan K2 row 15, docs/modules/module-files.md):
// translations that no record describes, for frames a native module supplies
// when a process touches a page of a module file mapping. A space built from
// records (create_space) holds none; update_space() leaves them alone.
//
// insert_device_page() installs the translation of one page that has none
// (`page.flags` nonzero, `page.attribute` from device_page_attribute; the
// frame is kernel RAM the backend addresses like a record's). It allocates a
// leaf table when the page needs one. The caller holds the owning process's
// mm and the module mappings lock (module_maps), which orders it against
// clear_device_pages(). A user access may take a stale "not present" fault
// once more; the runtime resumes it.
//
// clear_device_pages() removes the driver-backed translations of
// [address, address + pages * page_size) and returns how many it found. The
// caller holds module_maps but not mm: it is the one translation writer that
// runs beside mm holders, and touches no record's translation. Where other
// CPUs run (x86_64, aarch64, rv64) the TLB generation moves here and the
// caller runs quiesce_root(space.root) after dropping its locks; only then has
// every CPU and kernel window stopped using the old frames. A stale or
// retiring handle clears nothing (its destroy quiesces it).
//
// The uniprocessor backends that read records rather than tables in their
// refill or user copies (arm32, rv32, loongarch64, mips, mips64, ppc) keep
// these pages in a small per-backend cache (DevicePageCache); a full cache
// evicts its oldest page, which faults again when touched.
Status insert_device_page(const AddressSpace& space, const PageMapping& page);
Result<usize> clear_device_pages(const AddressSpace& space, uptr address, usize pages);

// Execute at user privilege until a real syscall, hardware timer interrupt or
// CPU exception. Return to the original kernel call stack with the boot address
// space restored. The caller owns scheduling, syscall policy and process exit.
// The unowned entry is retained only for standalone diagnostic fixtures.
Result<Trap> enter(AddressSpace& space, UserFrame& frame);
Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& stack);
// A caller that entered on `from`, a copy of the thread's frame, and has
// written the copy back to `to` moves the backend's private-signal capture
// there. The MIPS o32, MIPS64 n64 and PPC32 captures name their frame by
// address; every other backend publishes none.
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__mips__)                                                                                              \
        || ((defined(__powerpc__) || defined(__PPC__)) && __SIZEOF_POINTER__ == 4                                      \
            && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__))
#define OK_ARCH_FRAME_BOUND_CAPTURE 1
void rebind_owned_capture(const UserFrame& from, const UserFrame& to) noexcept;
#else
inline void rebind_owned_capture(const UserFrame&, const UserFrame&) noexcept
{
}
#endif
[[nodiscard]] UserFrame initial_frame(uptr entry, uptr stack);
[[nodiscard]] Syscall syscall(const UserFrame& frame);
void set_return_value(UserFrame& frame, i64 value);

// User accesses. Each walks the translation tables inside a kernel window
// (ok/smp/bringup.hpp) and never calls back into the runtime: a page whose
// write access the runtime withholds (copy-on-write) is refused like any
// unwritable page. Runtime callers go through ok/user/uaccess.hpp, which
// resolves such a page outside the window and retries.
[[nodiscard]] bool user_range(const AddressSpace& space, uptr address, usize size, bool write = false);
Status copy_from_user(const AddressSpace& space, void* destination, uptr source, usize size);
Status copy_to_user(const AddressSpace& space, uptr destination, const void* source, usize size);
// A refused copy of at most one page has touched neither half on this backend.
#if defined(OK_ARCH_TARGET_X86_64)
inline constexpr bool checks_split_copy = true;
#else
inline constexpr bool checks_split_copy = false;
#endif
#if defined(OK_NATIVE_PROBE_HOOKS)
// Native probes only: called between a copy's range check and its own lookup
// of the space (the rv64 retired-space regression test).
extern void (*copy_after_range_hook)(const AddressSpace& space);
#endif
// The kernel pointer to the aligned 32-bit user word at `address` in its
// backing frame, for single atomic accesses (futex words). Validates like
// copy_from_user, or for `write` like copy_to_user: invalid_argument if
// misaligned, fault if not accessible. The pointer is valid only while the
// mapping cannot change: the caller holds the owning mm, or keeps a kernel
// window open around the access (uaccess::with_user_word).
[[nodiscard]] Result<u32*> user_word(const AddressSpace& space, uptr address, bool write);

} // namespace ok::arch::execution
