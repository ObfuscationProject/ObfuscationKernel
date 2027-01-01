#pragma once
// Private to the native runtime units (src/user/runtime.cpp and src/user/runtime/).
// The runtime is one serialized boot-CPU owner; every declaration here has
// exactly one definition in one unit, and all state is constant-initialized.
#include "../../arch/entry_fp.hpp"
#include "../native_lifecycle.hpp"
#include "../signals/private_signal_scheduler_relocation.hpp"
#include "futex_buckets.hpp"
#include "ok/abi/linux_udp_options.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/core/native_shutdown.hpp"
#include "ok/display/seat.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/group_quiesce.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/smp/process_work.hpp"
#include "ok/uapi/job_control.h"
#include "ok/uapi/signal.h"
#include "ok/user/job_control_signals.hpp"
#include "ok/user/native_console_control_profile.hpp"
#include "ok/user/native_group_signal_profile.hpp"
#include "ok/user/native_process_group_signal.hpp"
#include "ok/user/native_sessions_profile.hpp"
#include "ok/user/native_signal_action.hpp"
#include "ok/user/native_signal_config.hpp"
#include "ok/user/native_sleep.hpp"
#include "ok/user/runtime.hpp"
#include "ok/user/uaccess.hpp"
#include "wait_scan.hpp"
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
#define OK_PRIVATE_POLL_MASK 1
#include "../native_poll_mask.hpp"
#include "../signals/child_exit_lifecycle.hpp"
#include "../signals/process_pending.hpp"
#include "../signals/wait_state.hpp"
#include "ok/user/native_signal_target.hpp"
#include "ok/user/native_sleep_interruption.hpp"
#if defined(__i386__)
#include "ok/arch/i386/signal.hpp"
#elif defined(__arm__)
#include "ok/arch/arm32/signal.hpp"
#elif defined(__aarch64__)
#include "ok/arch/aarch64/signal.hpp"
#include "ok/user/native_signal_trampoline.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#elif defined(__powerpc__) || defined(__PPC__)
#include "ok/arch/ppc/signal.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#define OK_PRIVATE_PPC32_SIGNAL 1
#elif defined(__mips64)
#include "ok/arch/mips64/signal.hpp"
#include "ok/user/native_mips64_n64_elf_admission.hpp"
#include "ok/user/native_signal_trampoline.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#define OK_PRIVATE_MIPS64_N64_SIGNAL 1
#elif defined(__mips__) && !defined(__mips64)
#include "ok/arch/mips/signal.hpp"
#include "ok/user/native_mips_o32_elf_admission.hpp"
#include "ok/user/native_signal_trampoline.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#define OK_PRIVATE_MIPS_O32_SIGNAL 1
#elif defined(__loongarch64)
#include "ok/arch/loongarch64/signal.hpp"
#include "ok/user/native_signal_trampoline.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#elif defined(__riscv)
#include "ok/arch/riscv/signal.hpp"
#include "ok/user/native_signal_trampoline.hpp"
#define OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE 1
#else
#include "ok/arch/x86_64/signal.hpp"
#endif
#endif
#include "ok/user/native_futex.hpp"
#include "ok/user/native_futex_requeue_sdk_profile.hpp"
#include "ok/user/native_poll.hpp"
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_PRIVATE_FUTEX_PEER_FIXTURE)
#include "../../../tests/native/private_futex_peer_shared.hpp"
#endif
#include "ok/abi/linux_futex_wake_operation.hpp"
#include "ok/user/native_copy_on_write.hpp"
#include "ok/user/native_entry_stacks.hpp"
#include "ok/user/native_pty_pair_dispatch.hpp"
#include "ok/user/native_select.hpp"
#include "ok/user/native_shared_files.hpp"
#include "ok/user/native_shared_files_sdk_profile.hpp"
#ifdef OK_KERNEL_FREESTANDING
#include "ok/arch/service_stack.hpp"
#endif
#include <ok/net/tcp_accept_copied.hpp>
#include "../native_shared_capture.hpp"
#include "../native_syscall_origin.hpp"
#if defined(OK_PRIVATE_MIPS64_N64_SIGNAL) || defined(OK_PRIVATE_PPC32_SIGNAL)
#include "../native_syscall_restart_publication.hpp"
#endif
#include "../linux_udp_captured_decode.hpp"
#include "../linux_udp_immediate_access.hpp"
#include "../linux_udp_operation_body.hpp"
#include "../linux_udp_receive_owner_store.hpp"
#include "../tcp_captured_accept.hpp"
#include "../tcp_immediate_access.hpp"
#include "../tcp_timeout.hpp"
#include "../tcp_transfer.hpp"
#include "ok/abi/linux_dynamic_exec.hpp"
#include "ok/abi/linux_exec.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/execution.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/core/kernel.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/memory/object_pool.hpp"
#include "ok/net/native_udp_poll.hpp"
#include "ok/sched/process.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/time/public_clock.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/clock_set.hpp"
#include "ok/user/console_control_dispatch.hpp"
#include "ok/user/linux_bootstrap.hpp"
#include "ok/user/module_mappings.hpp"
#include "ok/user/native_credentials.hpp"
#include "ok/user/native_metadata.hpp"
#include "ok/user/native_mount_info.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
template <typename T>
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
using ProcessTable = memory::OwnerColumn<T, sched::max_processes>;
#else
using ProcessTable = std::array<T, sched::max_processes>;
#endif

template <typename T>
struct ThreadTable
{
    ProcessTable<std::array<T, sched::max_threads_per_process>> rows{};

    auto& block(usize index)
    {
        return rows[index];
    }

    T& operator[](usize index)
    {
        return block(index / sched::max_threads_per_process)[index % sched::max_threads_per_process];
    }

    static constexpr usize size()
    {
        return sched::max_thread_slots;
    }
};
namespace hw = arch::execution;
namespace lu = abi::linux_user;
using LinuxExec = lu::ExecBootstrap<lu::configured_native_profile()>;
using LinuxDynamicExec = lu::DynamicExec<lu::configured_native_profile()>;
using Personality = sched::UserPersonality;

// Job-control numbering of a personality; native numbers are Linux generic.
[[nodiscard]] constexpr const job::Numbering& private_job_numbering(Personality personality)
{
    return personality == Personality::linux ? job::linux_numbering<lu::configured_native_profile()> : job::native;
}

void copy_bytes(void* dst, const void* src, usize size);
using Pages = MappingPages;
extern NativePagePool page_pool;
#ifdef OK_KERNEL_FREESTANDING
Status start_clock_pages();
Status release_idle_pages();
bool clock_pages_ready();
Status map_clock_pages(Pages& pages, sched::MemoryMap& memory);
#else
inline Status release_idle_pages()
{
    return hw::release_idle_tables();
}
#endif
extern SharedMemoryFiles shared_files;
#ifdef OK_PRIVATE_SIGNAL_HAS_TRAMPOLINE
using PrivateSignalCode = SignalTrampoline<lu::configured_native_profile()>;
constexpr uptr private_signal_code_address = hw::user_end - hw::page_size;
#endif
// Flat backing for hosted fixtures only.
#if !defined(OK_KERNEL_FREESTANDING) && !defined(OK_HOSTED_OWNER_ROWS)
extern std::array<std::byte, memory::KernelEntryStackPool::arena_bytes> entry_stack_arena;
#endif
extern memory::KernelEntryStackPool entry_stacks;
using SyscallOrigins = SyscallOriginTable<lu::configured_native_profile()>;
extern SyscallOrigins syscall_origins;
extern VfsStatContinuation<lu::configured_native_profile()> vfs_continuations;

// User entries by outcome, per CPU: written only by that CPU (a load and a
// store), summed by entry_total for reports and admission digests.
struct alignas(64) EntryCpu
{
    std::atomic<uptr> syscalls{}, timers{}, interrupts{}, faults{}, rejections{};
};

extern std::array<EntryCpu, smp::max_cpus> entry_cpus;
void count_entry(std::atomic<uptr> EntryCpu::* counter);
[[nodiscard]] u64 entry_total(std::atomic<uptr> EntryCpu::* counter);
// Every outcome on every CPU.
[[nodiscard]] u64 entry_total();

#ifdef OK_PROCESS_COST_MODEL
struct ProcessCost
{
    void (*after_snapshot)(sched::ProcessResources&){};
    usize initialized_records{}, saved_records{};
    usize owner_batches{}, checked_frames{}, release_batches{}, zero_batches{}, image_batches{}, image_hits{},
        fault_holds{}, lookups{}, map_rebuilds{};
    usize fork_batches{}, owners{}, areas{}, aliases{}, retirement{}, zero_bytes{}, image_bytes{}, protects{},
        protected_pages{};
};

inline thread_local ProcessCost process_cost;
#endif

struct QuarantinedSpace
{
    enum class Ownership : u8
    {
        borrowed,
        pending,
        discharged
    };
    hw::AddressSpace space{};
    Pages pages;

    // Per-record state lives in the directory's retirement bytes.
    u8& state(usize index)
    {
#ifdef OK_PROCESS_COST_MODEL
        ++process_cost.retirement;
#endif
        return pages.retirement(index);
    }

    RetirementField<Ownership, 3, 0> ownership(usize index)
    {
        return {&state(index)};
    }

    RetirementField<bool, 4, 2> pin_held(usize index)
    {
        return {&state(index)};
    }

    void reset(Ownership value)
    {
        for (usize index = 0; index < pages.size(); ++index)
        {
            state(index) = u8(value);
        }
    }

    QuarantinedSpace* next{};
    QuarantinedSpace** previous{};
    QuarantinedSpace* retry_next{};
    u32 saved_space{}, saved_translations{};
    usize pinned_count{};
    bool used{};
    bool reserved{};
    // Claimed by one CPU that works on it with mm_retire_lock released.
    bool busy{};
    bool table_retired{};
    bool pin_complete{};
};

// A process holds at most one live space and transactions build one
// replacement at a time: one slot per process plus one candidate.
inline constexpr usize space_quarantine_slots = sched::max_processes + 1;
// The shrink of a shared memory file, one at a time, keeps the old directory
// of every process that maps it until it commits. Such a slot never holds a
// space, so a backend with fixed slots does not count it.
inline constexpr usize shm_quarantine_slots = sched::max_processes;

// mm_retire_lock (rank mm_retire) covers each slot's state words (used,
// reserved, busy, space, table_retired, pin_complete) and quarantine_live.
// A slot's pages, ownership bits and pin count belong to the CPU that
// reserved it or claimed it busy; that CPU destroys tables and releases
// frames after unlocking (entries are popped under the lock, destroyed
// outside it).
// Concurrent retirements own stable records until the final unclaim.
// Additional pages are reserved before process publication.
class RetirementRows
{
    static constexpr usize capacity = space_quarantine_slots + shm_quarantine_slots;
    static constexpr usize per_page = 4096 / sizeof(QuarantinedSpace);
    static_assert(per_page);
    QuarantinedSpace* head_{};
    QuarantinedSpace* free_{};
    usize committed_{};
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
    memory::TaskRuns runs_;
#else
    std::array<QuarantinedSpace, capacity> storage_{};
#endif
public:
    struct Cursor
    {
        QuarantinedSpace* row;
        bool operator==(const Cursor&) const = default;

        Cursor& operator++()
        {
            row = row->next;
            return *this;
        }

        QuarantinedSpace& operator*() const
        {
            return *row;
        }
    };

    static constexpr usize size()
    {
        return capacity;
    }

    Cursor begin()
    {
        return {head_};
    }

    Cursor end()
    {
        return {};
    }
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
    Status bind(memory::FrameAllocator& frames)
    {
        return runs_.bind(frames, frames.free_frames());
    }
#endif
    Status provision(usize count)
    {
        if (count > capacity)
        {
            return Status::no_memory("retirement rows exhausted");
        }
        while (committed_ < count)
        {
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
            auto page = runs_.allocate_object_run(1, 4096, false);
            if (!page)
            {
                return page.status();
            }
#endif
            for (usize i = 0; i < per_page && committed_ < capacity; ++i)
            {
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
                auto* row =
                    new (reinterpret_cast<void*>(page.value() + i * sizeof(QuarantinedSpace))) QuarantinedSpace{};
#else
                auto* row = &storage_[committed_];
#endif
                row->next = free_;
                free_ = row;
                ++committed_;
            }
        }
        return {};
    }

    QuarantinedSpace* reserve()
    {
        if (!free_ && !provision(committed_ + 1))
        {
            return nullptr;
        }
        auto* row = free_;
        free_ = row->next;
        row->next = head_;
        if (head_)
        {
            head_->previous = &row->next;
        }
        row->previous = &head_;
        head_ = row;
        row->reserved = true;
        return row;
    }

    void recycle(QuarantinedSpace& row)
    {
        *row.previous = row.next;
        if (row.next)
        {
            row.next->previous = row.previous;
        }
        row.previous = nullptr;
        row.next = free_;
        free_ = &row;
    }
};

extern RetirementRows quarantined_spaces;
Status prepare_retirement(usize owners);
extern smp::FineLock<smp::LockRank::mm_retire> mm_retire_lock;
// Slots in use, read without the lock to skip an empty retry pass.
extern std::atomic<u32> quarantine_live;
// A free slot reserved for the caller, or null when every slot is taken.
[[nodiscard]] QuarantinedSpace* reserve_quarantine();
void cancel_quarantine(QuarantinedSpace& saved);
// The caller's reserved or free-claimed slot becomes used and stays busy.
void publish_quarantine(QuarantinedSpace& saved, const hw::AddressSpace& space, bool table_retired, bool pin_complete);
// Marks a used slot whose space matches (any, for root 0) busy for the caller.
[[nodiscard]] QuarantinedSpace* claim_quarantine(const hw::AddressSpace& space, bool retired_only);
void unclaim_quarantine(QuarantinedSpace& saved);
void set_quarantine_state(QuarantinedSpace& saved, bool table_retired, bool pin_complete);
[[nodiscard]] bool space_quarantined(const hw::AddressSpace& space);
// Status includes a string view. Copy all its words under the leaf lock. Every
// step on every CPU asks only whether the runtime failed: a flag answers that,
// so that healthy CPUs do not queue for one lock.
extern smp::RankedSpinLock<smp::LockRank::runtime_status> runtime_status_lock;

class RuntimeFailure final
{
public:
    constexpr RuntimeFailure() = default;

    RuntimeFailure(const RuntimeFailure& other)
        : value_(other.snapshot())
        , failed_(!value_)
    {
    }

    RuntimeFailure& operator=(const RuntimeFailure& other)
    {
        store(other.snapshot());
        return *this;
    }

    template <typename T>
    requires std::convertible_to<const T&, Status>
    RuntimeFailure& operator=(const T& value)
    {
        store(value);
        return *this;
    }

    void store(const Status& value)
    {
        const decltype(runtime_status_lock)::Guard guard(runtime_status_lock);
        store_locked(value);
    }

    // The caller holds runtime_status_lock.
    void store_locked(const Status& value)
    {
        value_ = value;
        failed_.store(!value, std::memory_order_release);
    }

    [[nodiscard]] Status snapshot() const
    {
        if (ok())
        {
            return {};
        }
        const decltype(runtime_status_lock)::Guard guard(runtime_status_lock);
        return value_;
    }

    operator Status() const
    {
        return snapshot();
    }

    void publish_failure(Status status)
    {
        const decltype(runtime_status_lock)::Guard guard(runtime_status_lock);
        if (value_ && !status)
        {
            store_locked(status);
        }
    }

    // `return runtime_failure;` from a Result-returning function.
    template <typename T>
    operator Result<T>() const
    {
        return Result<T>{snapshot()};
    }

    [[nodiscard]] bool ok() const
    {
        return !failed_.load(std::memory_order_acquire);
    }

    [[nodiscard]] StatusCode code() const
    {
        return snapshot().code();
    }

    [[nodiscard]] std::string_view message() const
    {
        return snapshot().message();
    }

    [[nodiscard]] explicit operator bool() const
    {
        return ok();
    }

private:
    Status value_{};
    std::atomic<bool> failed_{};
};

class RuntimeFlag final
{
public:
    constexpr RuntimeFlag() = default;

    RuntimeFlag(const RuntimeFlag& other) noexcept
        : value_(static_cast<bool>(other))
    {
    }

    RuntimeFlag& operator=(const RuntimeFlag& other)
    {
        return *this = static_cast<bool>(other);
    }

    RuntimeFlag& operator=(bool value)
    {
        value_.store(value, std::memory_order_release);
        return *this;
    }

    operator bool() const
    {
        return value_.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> value_{};
};

extern RuntimeFlag started;
// Records the runtime's failure and stops it, both under runtime_status_lock.
void fail_runtime(const Status& status);
extern Kernel* runtime_kernel;
extern RuntimeFailure runtime_failure;

// Outlive the description guard so its final release is published too.
struct NetworkFailure
{
    Status status{};

    ~NetworkFailure()
    {
        if (!status)
        {
            runtime_failure.publish_failure(status);
        }
    }
};

extern ShutdownOwner original_shutdown_owner;
extern std::atomic<bool> shutdown_admission_closed;
extern bool shutdown_retirement_started, shutdown_retirement_completed;
// Per CPU: inside step(). Whether its last step found nothing to run is the
// scheduler's idle flag (SchedulerState::enter_idle).
extern std::array<std::atomic<bool>, smp::max_cpus> runtime_step_active;
// Set by the shutdown wait for other CPUs' steps (wait_other_steps) before it
// scans runtime_step_active; a step that published itself active and then
// finds it set returns at once.
extern std::atomic<bool> steps_closed;
bool any_step_active();
bool run_step(Kernel& kernel, bool direct);
void end_user_timer();
bool return_window_open(smp::CpuId cpu, u64 now);
void record_return_time(smp::CpuId cpu, u64 now);

struct RepeatContext
{
    Kernel& kernel;
    const sched::CpuSlot& slot;
    const hw::AddressSpace& entered;
    hw::UserFrame& frame;
    const hw::KernelEntryStackView& view;
    memory::KernelEntryStackHandle lease;
    u64 pid, tid;
    smp::CpuId cpu;
    bool checked_io{};
    bool checked_owner{};
#ifdef OK_GPR_ENTRY
    hw::EntryFp* fp{};
#endif

    void spill()
    {
#ifdef OK_GPR_ENTRY
        fp->spill();
#endif
    }

    // The last sibling may have replaced the image before leaving.
    bool owns_image() const
    {
        const auto& live = slot.process->resources().native_space;
        return !slot.thread->wait_registration.active() && !slot.thread->syscall_deferred && live.root == entered.root
               && live.slot == entered.slot && live.generation == entered.generation;
    }

    std::optional<i64> repeat_socket(lu::TcpCall operation, u16 description);
#if defined(OK_ARCH_TARGET_X86_64) && defined(__x86_64__)
    std::optional<bool> repeat_signal_frame(lu::Operation op);
    std::optional<i64> repeat_mapping(lu::Operation op);
    bool repeat_private_fault(const hw::Trap& trap);
#endif
    bool repeat_other(const hw::Trap& trap, u64& last_trap, lu::Operation op);
    bool repeat_immediate(const hw::Trap& trap, u64& last_trap);
};

// The calling CPU's service stack: the linked boot stack on CPU 0, the stack
// bring-up allocated on a secondary.
Status require_cpu_service_stack();
extern std::atomic<bool> secondary_admission;
// A post forbids even the first user entry of an already selected thread.
// Clear only before picking. A later pick synchronizes through the task lock.
inline constinit std::array<std::atomic<bool>, smp::max_cpus> signal_return{};
// The backend entry for the shared capture: leaves the kernel lock while this
// CPU runs user code (src/user/runtime/smp.cpp).
Result<hw::Trap> enter_unlocked(
    hw::AddressSpace& space,
    hw::UserFrame& frame,
    const hw::KernelEntryStackView& view,
    memory::KernelEntryStackHandle lease,
    u64 pid,
    u64 tid
);
// Group transitions (spec 4.8, smp.cpp). The frozen check of a kernel lock
// acquisition made for a thread of `pid` (smp::bkl_frozen_check).
bool group_frozen(u64 pid) noexcept;
// Claims exec or exit for `claimer` and waits, the kernel lock released,
// until no other thread of the group runs on a CPU.
sched::QuiesceResult quiesce_group(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ThreadId claimer,
    sched::GroupTransition kind,
    sched::ExitRequest request = {},
    std::optional<sched::ExitRequest>* owed = nullptr
);
// A memory-constrained spawn can give up and thaw a slow sibling.
sched::SchedulerState::ClaimOutcome freeze_vfork(
    sched::SchedulerState& scheduler,
    sched::ProcessId pid,
    sched::ThreadId caller,
    bool wait
);
void wait_cache_reclaim();
#ifdef OK_MEMORY_PRESSURE
void service_pressure(Kernel& kernel, u64 now);
#endif
// A kill or fatal decision that never waits: pending_exit, probes, queue
// entries for parked threads and kicks for running ones (spec 4.8).
void request_group_exit(Kernel& kernel, sched::ProcessId pid, sched::ExitRequest request);
// finish's quiesce: false when the exit is left to the group (another exit
// claims it, an exec runs, or the caller is a thread of another process and
// the group exits at its next pick).
// A kill accepted before the exit claim replaces `request` with its status.
bool quiesce_for_exit(Kernel& kernel, sched::ProcessId pid, sched::ExitRequest& request);
// The shutdown drain (spec 1.4): once shutdown is pending, waits, with the
// kernel lock released and serving interrupts, until no other CPU runs a
// step and every other CPU's slot is empty.
Status wait_other_steps(Kernel& kernel);
// The status a recorded kill or fatal decision owes: the signal state names
// its signal (SIGKILL wins) and is consumed.
sched::ExitRequest owed_exit(sched::ProcessId pid, sched::ExitRequest request);
// Every lease of a quiesced group is inactive.
Status validate_quiesced_leases(std::span<const sched::ThreadControlBlock> threads);
// The delivery point (spec 4.8): a picked thread of a process with a pending
// exit exits the group with the recorded status. False when none is pending.
bool deliver_pending_exit(Kernel& kernel, sched::ProcessId pid);
// runtime/smp.cpp: the rescue kill's exit claim; true when the caller finishes the group.
bool claim_rescue_exit(Kernel& kernel, sched::ProcessId pid, u8 signal);
// User CPU hotplug and affinity (hotplug.cpp). A thread's finished hotplug
// request: the stored result, consumed once by the step's resume chain when
// the woken writer is dispatched again (never for a newly trapped syscall).
std::optional<i64> cpu_control_resume(const sched::ThreadControlBlock& thread);
// A thread retires, or exec replaces its image: its armed or done record
// goes, a running one is abandoned to the service.
void cpu_control_retire(const sched::ThreadControlBlock& thread);
void cpu_control_retire(memory::KernelEntryStackHandle lease, sched::ProcessId pid, sched::ThreadId tid);
i64 sched_affinity_get(Kernel& kernel, sched::ProcessId pid, u64 target, u64 length, uptr output);
i64 sched_affinity_set(Kernel& kernel, sched::ProcessId pid, u64 target, u64 length, uptr input);
i64 cpu_number(Kernel& kernel, sched::ProcessId pid, uptr cpu, uptr node);
void report_affinity_broken(Kernel& kernel);
void report_cpu_hotplug();
#ifdef OK_PRIVATE_MIPS_O32_SIGNAL
// The backend owns capability/capture tokens; this table owns per-lease state.
using PrivateMipsReadiness = MipsO32SignalReadiness;
extern memory::LeaseTable<PrivateMipsReadiness> private_mips_states;
bool private_mips_reset(const sched::ThreadControlBlock& thread);
bool private_mips_initial(const sched::ThreadControlBlock& thread);
bool private_mips_inherit(const sched::ThreadControlBlock& parent, const sched::ThreadControlBlock& child);
bool private_mips_begin(const sched::ThreadControlBlock& thread);
bool private_mips_capture(const sched::ThreadControlBlock& thread);
void private_mips_refuse(const sched::ThreadControlBlock& thread);
void private_mips_revoke(const sched::ThreadControlBlock& thread);
#endif
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
using PrivateN64Readiness = Mips64N64SignalReadiness;
namespace private_n64_backend = hw::mips64_n64_private;

struct PrivateN64State
{
    PrivateN64Readiness readiness{};
    u64 image_generation{};
};

extern memory::LeaseTable<PrivateN64State> private_n64_states;
PrivateN64Readiness::Identity private_n64_identity(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
PrivateN64Readiness* private_n64_state(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
void private_n64_revoke_slot(u32 slot);
void private_n64_revoke(const sched::ThreadControlBlock& thread);
bool private_n64_initial(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread);
bool private_n64_inherit(
    const sched::ProcessControlBlock& parent_process,
    const sched::ThreadControlBlock& parent,
    const sched::ProcessControlBlock& child_process,
    const sched::ThreadControlBlock& child
);
bool private_n64_begin(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const hw::KernelEntryStackView& view
);
void private_n64_refuse(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread);
bool private_n64_capture(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const hw::KernelEntryStackView& view
);
Status private_n64_completion(const sched::ProcessControlBlock& process, const hw::UserFrame& frame, i64 result);
#endif
#ifdef OK_PRIVATE_PPC32_SIGNAL
using PrivatePpcReadiness = Ppc32PersistentReadiness;
namespace private_ppc_backend = hw::ppc32_private;

struct PrivatePpcState
{
    PrivatePpcReadiness readiness{};
    Ppc32ImageAdmission image{};
    Ppc32OwnedLease lease{};
    hw::UserFrame initial_frame{};
    u64 image_generation{};
    bool initial{}, initial_relocation{};
    bool refused{}; // The last entry ran nothing and left no capture.
};

extern memory::LeaseTable<PrivatePpcState> private_ppc_states;

PrivatePpcReadiness::Identity private_ppc_identity(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
PrivatePpcReadiness* private_ppc_state(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
void private_ppc_revoke_slot(u32 slot);
void private_ppc_revoke(const sched::ThreadControlBlock& thread);
// After an entry that the backend refused: the image and the lease stay, and
// handlers wait for the next capture.
void private_ppc_refuse(const sched::ThreadControlBlock& thread);
bool private_ppc_initial(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    Ppc32ImageAdmission image
);
bool private_ppc_inherit(
    const sched::ProcessControlBlock& parent_process,
    const sched::ThreadControlBlock& parent,
    const sched::ProcessControlBlock& child_process,
    const sched::ThreadControlBlock& child,
    bool clone
);
bool private_ppc_begin(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const hw::KernelEntryStackView& view
);
bool private_ppc_capture(
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const hw::KernelEntryStackView& view
);
Status private_ppc_completion(const sched::ProcessControlBlock& process, const hw::UserFrame& frame, i64 result);
#endif
struct QuarantinedEntryStack
{
    memory::KernelEntryStackOwner owner{};
    memory::KernelEntryStackHandle handle{};
};

extern memory::LeaseTable<QuarantinedEntryStack> stranded_entry_stacks;
// For markers emitted when a preemption interrupted user output: starts a new
// line first, so the marker never joins a partial user line.
void emit_line(std::string_view text);
// Writes this CPU's staged diagnostic text that ends no line yet (emit keeps
// each CPU's lines whole on the console).
void flush_emit();
#ifdef OK_PRIVATE_POLL_MASK
extern PollSignalMasks poll_signal_masks;
extern SignalWaitState<lu::configured_native_profile()> signal_waits;

using PrivateSignalWaitState = SignalWaitState<lu::configured_native_profile()>;
void emit(std::string_view text);
void emit_number(u64 value);
void private_signal_wait_trace_retire(const PrivateSignalWaitState::Record& r, std::string_view cause);
Status retire_signal_stack(sched::ThreadControlBlock& thread);
void private_signal_thread_retire(sched::ProcessId pid, sched::ThreadId tid, memory::KernelEntryStackHandle lease);
#endif
Status cancel_native_vfs_thread(const sched::ThreadControlBlock& thread);
memory::ObjectHandle linux_udp_receive_object(sched::ProcessId pid, sched::ThreadId tid);
Status retire_native_thread(
    sched::ThreadControlBlock& thread
#ifdef OK_PRIVATE_POLL_MASK
    ,
    std::string_view signal_wait_cause = "thread"
#endif
);
Status prepare_native_thread(sched::ThreadControlBlock& thread);

// One readiness pass evaluates an epoll instance once, however many
// registrations and paths lead to it. Walking every path would multiply the
// duplicates of each level.
struct NestedResults
{
    struct Entry
    {
        u32 generation{};
        u16 events{};
        bool timer{};
    };

    // Part of every nested level's stack. An instance beyond these is evaluated
    // again on each path.
    std::array<Entry, 16> entries{};
    usize count{};

    [[nodiscard]] const Entry* find(u32 generation) const
    {
        for (usize i = 0; i < count; ++i)
        {
            if (entries[i].generation == generation)
            {
                return &entries[i];
            }
        }
        return nullptr;
    }
};

// Poll retains descriptions, epoll only the instance. The owner rechecks every user
// range on completion, including payloads that could not yet be queued.
struct PollWait
{
    // Only a socket transfer or select constructs its large payload.
    PollWait() noexcept
    {
    }

    PollWait(PollWait&&) noexcept = default;

    u64 syscall{};
    uptr resume{};
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    sched::WaitTicket ticket{};
    u32 console_epoch{}, continue_generation{};
    uptr output{};
    usize count{};
    sched::FileBuffer<ok_pollfd, sched::descriptor_ceiling, 16> fds{};
    sched::FileBuffer<u16, sched::descriptor_ceiling, 16> descriptions{};
    sched::DeadlineWait timeout{};
    PollTimeoutOutput timeout_output{};
    bool big_endian{std::endian::native == std::endian::big};
    u16 read_normal{}, write_normal{};
    bool linux_events{};
    bool select_sets{};
    net::tcp::Handle tcp_endpoint{};
    u64 installation{};
    // epoll_wait: records to `output`, at most epoll_capacity (EpollOutput).
    bool epoll{};
    sched::EpollCursor cursor{};
    u16 epoll_description{sched::invalid_description};
    u32 epoll_capacity{};
    u8 epoll_record{}, epoll_data_offset{};

    struct Report
    {
        u64 data{}, edge{}, stamp_now{};
        u32 events{};
        bool timer{}; // The last readiness pass found an expiry in this entry.
        bool timerfd{};
        sched::EpollTicket ticket{};
    };

    sched::FileBuffer<Report, sched::descriptor_ceiling, 8> reports{};

    union
    {
        TcpTransfer transfer;
        SelectSets sets;
    };

    bool reserve(usize n)
    {
        return fds.ensure(&page_pool, n) && descriptions.ensure(&page_pool, n)
               && (!epoll || reports.ensure(&page_pool, n));
    }

    void registration(usize i, const sched::EpollEntry& entry)
    {
        fds[i] = {entry.fd, static_cast<i16>(entry.events & 0x23c7u), 0};
        descriptions[i] = entry.description;
        reports[i] = {entry.data, entry.edge, 0, entry.events};
    }

    // An epoll instance's registrations evaluated as a descriptor: depth.
    u8 nesting{};
    // The outermost wait's.
    NestedResults results{};
    NestedResults* nested{};

    union
    {
        std::array<SelectMask, 3> ready_sets;
    };

    void select(const SelectSets& input)
    {
        select_sets = true;
        ::new (&sets) SelectSets(input);
        ::new (&ready_sets) std::array<SelectMask, 3>{};
    }

    // Earliest timerfd expiry in the last readiness pass, including nested epoll.
    u64 timer_deadline{};

    void watch_timer(u64 next)
    {
        if (next && (!timer_deadline || next < timer_deadline))
        {
            timer_deadline = next;
        }
    }

    // Set by poll_ready(): the device source of a ready console or socket.
    sched::WakeSource ready_source{sched::WakeSource::thread};
    // Set by its last arm: a watched source has no channel entry (no channel
    // covers it) and a timer re-evaluates it.
    bool unwatched{};
    // Set by its last arm: a module file is watched, whose producer (module
    // code) owes no wake marks, so the exact poll audit skips this wait
    // (docs/modules/module-files.md).
    bool unaudited{};
};

using PollObjectsLayout = memory::ObjectPool<PollWait, NativePagePool, 1, true>;
static_assert(sched::max_user_threads == memory::KernelEntryStackPool::capacity);
constexpr usize poll_object_pages =
    (sched::max_user_threads + PollObjectsLayout::slots_per_page - 1) / PollObjectsLayout::slots_per_page;
using PollObjects = memory::ObjectPool<PollWait, NativePagePool, poll_object_pages, true>;
extern PollObjects poll_objects;

// One wait index entry (poll, PTY, child and UDP waits): identities
// only, the records live in owned pages. Since WP7a a free call arms its wait
// without the kernel lock, so the entry is its thread's entry-stack lease
// slot (lease_wait_slot), written only by its owner or its quiescer; other
// CPUs scan the identity words without a lock: the object is stored before
// the pid is published and the pid cleared before the object.
struct PollWaitIndex
{
    std::atomic<u32> pid{};
    std::atomic<u32> tid{};
    memory::ObjectHandle object{};

    u16 index{}; // Lease position survives assignment of the wait identity.

    constexpr PollWaitIndex() = default;

    PollWaitIndex(sched::ProcessId owner, sched::ThreadId thread, memory::ObjectHandle wait)
        : pid(static_cast<u32>(owner))
        , tid(static_cast<u32>(thread))
        , object(wait)
    {
    }

    PollWaitIndex(const PollWaitIndex& other)
        : pid(other.pid.load(std::memory_order_acquire))
        , tid(other.tid.load(std::memory_order_relaxed))
        , object(other.object)
    {
    }

    PollWaitIndex& operator=(const PollWaitIndex& other)
    {
        const auto owner = other.pid.load(std::memory_order_acquire);
        pid.store(0, std::memory_order_release);
        tid.store(other.tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
        object = other.object;
        pid.store(owner, std::memory_order_release);
        return *this;
    }
};

// The entry `thread` arms in (spec 3.8): its entry-stack lease's slot, or
// nullptr while that one is in use; a thread without a lease (the hosted
// models' threads, under the kernel lock) takes the first free entry.
template <class Table>
PollWaitIndex* lease_wait_slot(Table& table, const sched::ThreadControlBlock& thread)
{
    if (thread.entry_stack.pool && thread.entry_stack.slot < table.size())
    {
        auto& entry = table[thread.entry_stack.slot];
        if (entry.pid.load(std::memory_order_acquire))
        {
            return nullptr;
        }
        entry.index = static_cast<u16>(thread.entry_stack.slot);
        return &entry;
    }
    for (auto& entry : table)
    {
        if (!entry.pid.load(std::memory_order_acquire))
        {
            return &entry;
        }
    }
    return nullptr;
}

// The entry `thread` armed (lease_wait_slot), found by its lease alone.
template <class Table>
auto* thread_wait_entry(Table& table, const sched::ThreadControlBlock& thread)
{
    const auto owned = [&](auto& entry) { return entry.pid == thread.owner && entry.tid == thread.tid; };
    if (thread.entry_stack.pool && thread.entry_stack.slot < table.size())
    {
        auto& entry = table[thread.entry_stack.slot];
        return owned(entry) ? &entry : nullptr;
    }
    for (auto& entry : table)
    {
        if (owned(entry))
        {
            return &entry;
        }
    }
    return static_cast<decltype(&*table.begin())>(nullptr);
}

template <class Table>
memory::ObjectHandle thread_wait_object(const Table& table, const sched::ThreadControlBlock& thread)
{
    const auto* entry = thread_wait_entry(table, thread);
    return entry ? entry->object : memory::ObjectHandle{};
}

// Only the owner or its quiescer may read the published object.
template <class Table, typename Wait>
const sched::ThreadControlBlock* unlink_wait_index(
    Kernel& kernel,
    Table& table,
    const Wait& wait,
    memory::ObjectHandle object
)
{
    if (!wait.pid)
    {
        return nullptr;
    }
    const auto* owner = kernel.scheduler().find_thread(wait.pid, wait.tid);
    const auto clear = [&](PollWaitIndex& entry)
    {
        if (entry.pid.load(std::memory_order_acquire) == wait.pid && entry.tid == wait.tid && entry.object == object)
        {
            table.mark(entry.index, false);
            entry = {};
        }
    };
    if (owner && owner->entry_stack.pool && owner->entry_stack.slot < table.size())
    {
        clear(table[owner->entry_stack.slot]);
    }
    else
    {
        for (auto& entry : table)
        {
            clear(entry);
        }
    }
    return owner;
}

// This bounded index contains identities only; the records live in owned pages.
extern WaitTable<PollWaitIndex> poll_waits;
Status activate_pool(Kernel* kernel = nullptr);
void emit(std::string_view text);
void emit_number(u64 value);

struct FutexWait
{
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    uptr address{};
    FutexKeyDomain domain{FutexKeyDomain::private_address_space};

    struct Key
    {
        FutexKeyDomain domain{FutexKeyDomain::private_address_space};
        sched::ProcessId pid{};
        uptr address{};
        memory::PhysicalFrame frame{};
        usize word_offset{};
        bool shared{};
    } key{};

    bool pin_owned{};
    memory::PhysicalFrame pending_transfer_frame{};
    bool pending_transfer_pin_owned{};
    // Queue position (futex_buckets.hpp): guarded by the bucket that lists
    // the wait; `bucket` (futex_no_bucket when unlisted) is also loaded by
    // the owner without a lock. A waker never retires the record.
    FutexWait *bucket_prev{}, *bucket_next{};
    FutexWait* transfer_next{}; // Temporary chain under the bucket pair.
    u32 bucket{futex_no_bucket};
    u64 queue_sequence{};
    sched::WaitTicket ticket{};
    sched::DeadlineWait timeout{};
    u32 expected{}, operation{}, mask{~u32{0}};
    u64 syscall{}, origin{};
    uptr timeout_address{};
};

SyscallOrigins::FutexBinding futex_origin_binding(memory::ObjectHandle object, const FutexWait& wait);
using FutexObjectsLayout = memory::ObjectPool<FutexWait, NativePagePool, 1, true>;
constexpr usize futex_object_pages =
    (sched::max_user_threads + FutexObjectsLayout::slots_per_page - 1) / FutexObjectsLayout::slots_per_page;
using FutexObjects = memory::ObjectPool<FutexWait, NativePagePool, futex_object_pages, true>;
extern FutexObjects futex_objects;

// The futex wait index (spec 3.8): one entry per entry-stack lease slot, so
// a waiting thread (FUTEX_WAIT runs without the kernel lock since WP6)
// writes only its own lease's entry; its quiescer clears it at teardown.
// Other CPUs scan the identity words without a lock: the object is stored
// before the pid is published and the pid cleared before the object.
struct FutexWaitIndex
{
    std::atomic<u32> pid{};
    std::atomic<u32> tid{};
    memory::ObjectHandle object{};

    constexpr FutexWaitIndex() = default;

    FutexWaitIndex(sched::ProcessId owner, sched::ThreadId thread, memory::ObjectHandle wait)
        : pid(static_cast<u32>(owner))
        , tid(static_cast<u32>(thread))
        , object(wait)
    {
    }

    FutexWaitIndex(const FutexWaitIndex& other)
        : pid(other.pid.load(std::memory_order_acquire))
        , tid(other.tid.load(std::memory_order_relaxed))
        , object(other.object)
    {
    }

    FutexWaitIndex& operator=(const FutexWaitIndex& other)
    {
        const auto owner = other.pid.load(std::memory_order_acquire);
        pid.store(0, std::memory_order_release);
        tid.store(other.tid.load(std::memory_order_relaxed), std::memory_order_relaxed);
        object = other.object;
        pid.store(owner, std::memory_order_release);
        return *this;
    }
};

#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
using FutexIndexTable = memory::LeaseTable<FutexWaitIndex>;
#else
// Hosted futex models also create waiters without an entry-stack lease.
using FutexIndexTable = std::array<FutexWaitIndex, sched::max_processes>;
#endif
extern FutexIndexTable futex_waits;
// The 64 futex hash buckets (spec 4.5): FineLock<futex_bucket> each.
using FutexBucketTable = FutexBuckets<FutexWait, smp::FineLock<smp::LockRank::futex_bucket>>;
extern FutexBucketTable futex_buckets;

[[nodiscard]] inline u32 futex_address_bucket(FutexKeyDomain domain, sched::ProcessId pid, uptr address)
{
    // Fold all the compared bits, including high addresses on LP64.
    const u64 key = (static_cast<u64>(pid) * 0x9e3779b9U) ^ static_cast<u64>(address);
    return FutexBucketTable::index_of(static_cast<u32>(key ^ (key >> 32)) + static_cast<u32>(domain));
}

[[nodiscard]] u32 futex_bucket_of(const FutexWait::Key& key);
[[nodiscard]] usize wake_futex_key(Kernel& kernel, const FutexWait::Key& key, u32 value, u32 mask = ~u32{0});
Result<u64> futex_clock(bool realtime);
void review_futex_clock(Kernel& kernel, const sched::ThreadControlBlock& thread, u64 now);

// One per thread slot. A ready wake retries the saved request, never the guest registers.
struct LockWait
{
    sched::WaitTicket ticket{};
    sched::RecordLock request{};
    i32 fd{};
    u16 description{sched::invalid_description};
    u32 flock{};
};

extern ThreadTable<LockWait> lock_waits;
i64 sysv_detach(sched::ProcessResources&, uptr);
void sysv_mapped(sched::ProcessResources&, ipc::sysv::Attachment&, uptr);
bool sysv_completed(sched::WaitTicket);
void sysv_cancel(u64 pid, u64 tid = 0);
void sysv_release(sched::ProcessControlBlock&, bool);
void sysv_unmap(sched::ProcessResources&, uptr, usize);
bool sysv_fork(sched::ProcessResources&, sched::ProcessResources&, u64);
void sysv_shutdown();
i64 queue_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    lu::Operation op,
    bool& complete
);
void cancel_queue_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid = 0);
void cancel_lock_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid = 0);
usize file_request_count();
void interrupt_file_wait(Kernel& kernel, sched::ThreadControlBlock& thread, sched::WaitTicket ticket);
void cancel_file_requests(Kernel& kernel, sched::ProcessId pid);
Status wait_for_file_requests(sched::SchedulerState& scheduler, sched::ProcessControlBlock& process, bool& complete);
void cancel_descriptor_waits(Kernel& kernel, sched::ProcessId pid);
std::optional<i64> resume_lock(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
);

// A blocking read owns the original request and open description. A
// descriptor number is only a name in a mutable shared table, not ownership.
struct PipeReadWait
{
    usize slot{};
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    sched::WaitTicket ticket{};
    u64 request{};
    uptr output{};
    usize count{};
    i32 fd{}; // Diagnostic only; never resolve this name after blocking.
    u16 description{sched::invalid_description};
    u16 pipe{sched::invalid_description};
    PipeVectors vectors{};
};

SyscallOrigins::PipeBinding pipe_origin_binding(memory::ObjectHandle object, const PipeReadWait& wait);
constexpr usize pipe_read_capacity = sched::max_user_threads;
using PipeReadObjectsLayout = memory::ObjectPool<PipeReadWait, NativePagePool, 1, true>;
constexpr usize pipe_read_object_pages =
    (pipe_read_capacity + PipeReadObjectsLayout::slots_per_page - 1) / PipeReadObjectsLayout::slots_per_page;
using PipeReadObjects = memory::ObjectPool<PipeReadWait, NativePagePool, pipe_read_object_pages, true>;
extern PipeReadObjects pipe_read_objects;

// A waker sees only the scheduler ticket. The running owner or its
// quiescer alone follows this handle into the mutable request.
struct PipeContinuation
{
    memory::ObjectHandle object{};
    sched::WaitTicket ticket{};
    u16 pipe{};
    bool writing{}, stream{};
};

struct PipeSlot
{
    using Lock = smp::FineLock<smp::LockRank::wait_hash>;
    Lock lock{};
    std::atomic<u32> pid{};
    PipeContinuation call{};
    u16 index{};
};

extern WaitTable<PipeSlot> pipe_slots;
PipeContinuation pipe_continuation(const sched::ThreadControlBlock& thread);

// Writes retain the copied request and original open description across waits.
// A revoked restart permit cannot turn a partial write into a fresh call.
struct IoOwner
{
    hw::AddressSpace space{};
    memory::KernelEntryStackHandle lease{};
    hw::UserFrame frame{};
    Personality personality{};
    u64 image{}, epoch{};

    void capture(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread);
    [[nodiscard]] bool current(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    ) const;
};

struct PipeWriteWait : IoOwner
{
    bool linux_pipe{};
    usize slot{};
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    sched::WaitTicket ticket{};
    u64 request{};
    u64 origin_capture{}; // Admission authority survives a later origin revocation.
    uptr input{};
    usize count{};
    usize committed{};
    i32 fd{}; // Diagnostic only; never resolve this name after blocking.
    u16 description{sched::invalid_description};
    u16 pipe{sched::invalid_description};
    PipeVectors vectors{};
};

SyscallOrigins::PipeWriteBinding pipe_write_origin_binding(memory::ObjectHandle object, const PipeWriteWait& wait);
constexpr usize pipe_write_capacity = sched::max_user_threads;
using PipeWriteObjectsLayout = memory::ObjectPool<PipeWriteWait, NativePagePool, 1, true>;
constexpr usize pipe_write_object_pages =
    (pipe_write_capacity + PipeWriteObjectsLayout::slots_per_page - 1) / PipeWriteObjectsLayout::slots_per_page;
using PipeWriteObjects = memory::ObjectPool<PipeWriteWait, NativePagePool, pipe_write_object_pages, true>;
extern PipeWriteObjects pipe_write_objects;
static_assert(pipe_write_capacity == pipe_read_capacity);

// The mark belongs to the job check, which can precede the link.
inline Result<sched::WaitTicket> register_terminal_wait(
    sched::SchedulerState& scheduler,
    sched::ThreadWaitReason reason,
    u64 key
)
{
    auto ticket = scheduler.register_current_wait(reason, key);
    if (ticket)
    {
        const auto* thread = scheduler.current_thread();
        const auto* process = scheduler.find(ticket.value().owner);
        if (thread && process
            && thread->terminal_gate_mark != scheduler.wait_snapshot(*process, *thread).continue_generation)
        {
            static_cast<void>(scheduler.complete_wait(ticket.value(), sched::WaitCompletion::ready));
        }
    }
    return ticket;
}

struct PtyWait : IoOwner
{
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    sched::WaitTicket ticket{};
    u64 request{};
    uptr address{};
    usize count{}, committed{};
    i32 fd{}; // Diagnostic only after admission.
    u16 description{sched::invalid_description};
    sched::private_pty::Handle endpoint{};
    PipeVectors vectors{};
    bool writing{};
    u64 origin{};                          // Linux syscall origin capture that bound this wait (0: none).
    u64 deadline{};                        // VTIME expiry (monotonic ns), 0 when no timer runs.
    u64 received_mark{};                   // Slave bytes received when the interbyte timer was last armed.
    u8 timer{};                            // Armed VTIME length in deciseconds.
    sched::private_pty::ReadTimer vtime{}; // VTIME captured when the read first waited.
};

// A blocked PTY write would move a byte now or fail at once (signal readiness).
bool pty_write_ready(Kernel& kernel, const PtyWait& wait);
SyscallOrigins::PtyReadBinding pty_read_origin_binding(memory::ObjectHandle object, const PtyWait& wait);
SyscallOrigins::PtyWriteBinding pty_write_origin_binding(memory::ObjectHandle object, const PtyWait& wait);
constexpr usize pty_wait_capacity = sched::max_user_threads;
using PtyWaitObjectsLayout = memory::ObjectPool<PtyWait, NativePagePool, 1, true>;
constexpr usize pty_wait_object_pages =
    (pty_wait_capacity + PtyWaitObjectsLayout::slots_per_page - 1) / PtyWaitObjectsLayout::slots_per_page;
using PtyWaitObjects = memory::ObjectPool<PtyWait, NativePagePool, pty_wait_object_pages, true>;
extern PtyWaitObjects pty_wait_objects;
extern WaitTable<PollWaitIndex> pty_waits;

struct ChildWait
{
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    sched::WaitTicket ticket{};
    u64 request{};
    ChildWaitRequest operation{};
};

SyscallOrigins::ChildBinding child_origin_binding(memory::ObjectHandle object, const ChildWait& wait);
constexpr usize child_wait_capacity = sched::max_user_threads;
using ChildWaitObjectsLayout = memory::ObjectPool<ChildWait, NativePagePool, 1, true>;
constexpr usize child_wait_object_pages =
    (child_wait_capacity + ChildWaitObjectsLayout::slots_per_page - 1) / ChildWaitObjectsLayout::slots_per_page;
using ChildWaitObjects = memory::ObjectPool<ChildWait, NativePagePool, child_wait_object_pages, true>;
extern ChildWaitObjects child_wait_objects;
extern WaitTable<PollWaitIndex> child_waits;
enum class NativeUdpOwnerPhase : u8
{
    staged,
    published,
    taken
};

struct NativeUdpReceiveWait
{
    sched::ProcessId pid{};
    sched::ThreadId tid{};
    NativeUdpOwnerPhase phase{NativeUdpOwnerPhase::staged};
    SyscallOrigins::NativeUdpCapture capture;
    SyscallOrigins::NativeUdpReceiveRequest operation{};
    u32 endpoint{};
    u16 retained_description{sched::invalid_description};
    sched::WaitTicket ticket{};
    u64 request{}, observed_receive{}, observed_executor{};
    std::optional<SyscallOrigins::NativeUdpReceiveBinding> origin_binding;

    NativeUdpReceiveWait(
        sched::ProcessId owner,
        sched::ThreadId thread,
        SyscallOrigins::NativeUdpCapture captured,
        SyscallOrigins::NativeUdpReceiveRequest copied,
        u32 handle
    ) noexcept
        : pid(owner)
        , tid(thread)
        , capture(captured)
        , operation(copied)
        , endpoint(handle)
    {
    }
};

constexpr usize native_udp_receive_capacity = sched::max_user_threads;
using NativeUdpReceiveLayout = memory::ObjectPool<NativeUdpReceiveWait, NativePagePool, 1, true>;
constexpr usize native_udp_receive_pages =
    (native_udp_receive_capacity + NativeUdpReceiveLayout::slots_per_page - 1) / NativeUdpReceiveLayout::slots_per_page;
using NativeUdpReceiveObjects =
    memory::ObjectPool<NativeUdpReceiveWait, NativePagePool, native_udp_receive_pages, true>;
extern NativeUdpReceiveObjects native_udp_receive_objects;
extern WaitTable<PollWaitIndex> native_udp_receive_waits;
using LinuxUdpReceiveWait = LinuxUdpReceiveOwner<lu::configured_native_profile()>;
using LinuxUdpReceiveStore = LinuxUdpReceiveOwnerStore<lu::configured_native_profile(), NativePagePool>;
constexpr usize linux_udp_receive_pages = LinuxUdpReceiveStore::pages;
extern LinuxUdpReceiveStore linux_udp_receive_store;
inline constinit auto& linux_udp_receive_objects = linux_udp_receive_store.objects();
inline constinit auto& linux_udp_receive_waits = linux_udp_receive_store.members();
Status retire_linux_udp_receives(
    Kernel& kernel,
    sched::ProcessId pid,
    std::optional<sched::ThreadId> tid,
    LinuxUdpReceiveRetirement cause
);

[[maybe_unused]] memory::ObjectHandle futex_object(sched::ProcessId pid, sched::ThreadId tid);
Status cancel_futex(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view reason = "cancelled",
    i64 result = -4
);
Status cancel_futex(Kernel& kernel, sched::ProcessId pid);
// Exec's check, before it evicts siblings, that cancel_futex(pid) will succeed.
Status prepare_cancel_futex(sched::ProcessId pid);

[[maybe_unused]] memory::ObjectHandle poll_object(sched::ProcessId pid, sched::ThreadId tid);
u64 poll_syscall_number(const hw::UserFrame& frame, const PollWait& wait);
Status begin_tcp_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    i32 fd,
    const TcpOriginalDescription& original,
    net::tcp::Handle endpoint,
    u64 timeout,
    const TcpTransfer* transfer = nullptr
);
bool publish_tcp_restart(
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    const SyscallOrigins::TcpBinding& binding
);
void cancel_poll(Kernel& kernel, memory::ObjectHandle object, std::string_view reason = "cancelled", i64 result = -4);

void cancel_poll(Kernel& kernel, sched::ProcessId pid);
void prune_poll_waits(Kernel& kernel);

Result<usize> poll_ready(Kernel& kernel, PollWait& wait);
i64 begin_epoll(
    Kernel& kernel,
    sched::ProcessId pid,
    const PollRequest& request,
    bool& complete,
    sched::PinnedDescription& pin
);

bool poll_output(const hw::AddressSpace& space, const PollWait& wait);
extern "C" int ok_platform_console_poll() __attribute__((weak));
void emit(std::string_view text);
void emit_number(u64 value);
[[maybe_unused]] void emit_hex(u64 value);
bool emit_entry_stack_stats();
void emit_pool_stats();
void report_open_refusals();
void report_exit();
Status activate_pool(Kernel* kernel);
#ifdef OK_ENABLE_TEST_POINTS
Status check_runtime_objects();
Status check_mapped_dirty_queue();
// Driver-backed user mappings through the files fixture module (module_files.cpp).
Status check_module_user_mappings(Kernel& kernel);
// Debug kernels: signals ending a module call's waits (module-files.md).
Status check_module_call_signals(Kernel& kernel);
#endif
bool same_space(const hw::AddressSpace& a, const hw::AddressSpace& b);
// Counts translation_writer_asserts when a translation writer on a published
// space runs without its owner's mm.
void check_translation_writer(const sched::ProcessResources& resources, const char* site);
// Kept free below the main stack, as Linux does (stack_guard_gap).
inline constexpr usize stack_gap = 256 * hw::page_size;
[[nodiscard]] uptr stack_floor(const sched::ProcessResources& resources);
[[nodiscard]] Result<usize> grow_stack(sched::ProcessResources& resources, uptr address);

// Driver-backed user mappings (module_files.cpp; docs/modules/module-files.md,
// row 15). The table's owner is a process's resources (process slots never
// move); clear and insert reach its live space.
struct RuntimeMappingBackend
{
    void* allocate_page();
    void release_page(void* page);
    uptr clear(const void* owner, uptr address, usize pages);
    Status insert(const void* owner, const hw::PageMapping& page);
    void quiesce(uptr root);
    Status reference(ModuleFile* file);
    Status put(ModuleFile* file);
};

using ModuleMappings = user::ModuleMappingTable<RuntimeMappingBackend>;
extern ModuleMappings module_mappings;
enum class ModuleFaultResult : u8
{
    none,         // No module file mapping holds the address.
    resolved,     // The page is mapped (or was meanwhile): resume.
    bus_error,    // The module refused the page (SIGBUS).
    segmentation, // The access is not permitted (SIGSEGV).
};
// Ordinary faults resolve under one mm hold. File callbacks run outside it.
bool resolve_user_fault(
    sched::ProcessResources& resources,
    const hw::Trap& trap,
    u32 translations,
    ModuleFaultResult* file = nullptr
);
// A user fault in a module file mapping: asks the module for the frame with
// no lock held and installs it under mm, asking again after a zap or unmap
// that raced it. `translations` is the mm translation sequence the entry saw.
ModuleFaultResult resolve_module_fault(sched::ProcessResources& resources, uptr address, u32 translations);
ModuleFaultResult resolve_shm_fault(sched::ProcessResources& resources, uptr address);
// Whether the process may execute the page of `address`. A page that a shrink
// revoked keeps the access its mapping asked for.
bool executable_address(sched::ProcessResources& resources, uptr address);

struct UserRange
{
    uptr address;
    usize size;
};

// Takes the process's mm in `hold` with every revoked page that an access to
// the ranges meets restored, so that the access fails only for good. A shrink
// may revoke a page between the restore and the hold: that is found under mm,
// which is dropped and the restore repeated, a bounded number of times. Under
// an mm this CPU holds already nothing is restored. Returns how many pages
// came back.
usize hold_restored(
    std::optional<sched::AddressSpaceGate::Hold>& hold,
    sched::ProcessResources& resources,
    std::initializer_list<UserRange> ranges
);

inline ModuleFaultResult resolve_file_fault(sched::ProcessResources& resources, uptr address, u32 translations)
{
    const auto module = resolve_module_fault(resources, address, translations);
    return module == ModuleFaultResult::none ? resolve_shm_fault(resources, address) : module;
}

// A kernel copy's recovery: maps every untranslated page of module file
// mappings in [address, address + size). Returns how many it mapped.
usize populate_module_pages(sched::ProcessResources& resources, uptr address, usize size);
// munmap, MAP_FIXED, exec: module file mappings of the range are trimmed,
// split or closed (the caller holds mm; module calls run under it).
Status remove_module_range(sched::ProcessResources& resources, uptr begin, uptr end);
// mmap of a module file: places an area of `size` bytes (at `hint` for
// MAP_FIXED, replacing what is there) that owns `file`'s reference.
Result<uptr> native_mmap_module(
    sched::ProcessResources& resources,
    uptr hint,
    usize size,
    bool fixed,
    ModuleFile* file,
    void* object,
    u64 first_page,
    u8 flags,
    bool read_only = false,
    u32 uid = 0,
    bool service_picture = false,
    bool exclusive = false
);
// Process teardown under its mm: retires the space and every frame, then
// marks the address space dead.
void release_address_space(sched::ProcessResources& resources);
bool mapped_files_pending();
void drain_mapped_files();
// After userland retired: writes what is left once more, then reports and
// drops pages refused for lack of space or unsupported writes.
Status shutdown_mapped_files(bool& data_lost);

// An unlocked outer call can help retirement after dropping mm.
struct MappedRetirement
{
    sched::ProcessResources& owner;

    ~MappedRetirement()
    {
        if (!owner.mm.owned_by_current_cpu())
        {
            drain_mapped_files();
        }
    }
};

const memory::PhysicalFrame* owned_frame(const Pages& pages, const hw::PageMapping& page);
// The memory areas of a whole directory, ascending, neighbours of equal access
// joined. Every change of a live space keeps its areas in this form.
Status page_memory_map(const Pages& pages, sched::MemoryMap& map);
Status retire_validated_pages(QuarantinedSpace& saved);
Status discharge_quarantine(QuarantinedSpace& saved, bool all = false, uptr begin = 0, usize size = 0);
Status finish_quarantine(QuarantinedSpace& saved, bool retry_owners = true);
Status retry_quarantined_retirement();
void release(hw::AddressSpace& space, Pages& pages);
// Teardown of an exiting process's memory: release() plus its seat0 retirement.
void release_vfork(sched::ProcessControlBlock& process);
void release_process_memory(sched::ProcessControlBlock& process, bool frozen_exit = false);
Status allocate(Pages& pages, uptr address, u8 flags, bool shared = false, std::span<std::byte>* unpublished = nullptr);

// Linux image diagnostics collected during the frame validation pass.
struct ImageFrames
{
    uptr first{~uptr{0}}, last{};
};

Status validate_page_owners(const Pages& pages, bool creating = false, ImageFrames* range = nullptr);
Result<hw::AddressSpace> create_page_space(const Pages& pages, ImageFrames* range = nullptr);
bool shared_pool_page(const Pages& pages, const hw::PageMapping& page);

inline constinit std::span<const std::byte> linked_archive{};
Status prepare_image_range(Pages& pages, uptr address, usize bytes);
Status reserve_pages(
    Pages& pages,
    uptr address,
    usize count,
    u8 mode,
    std::span<const std::byte> image = {},
    usize start = 0
);

Status store(Pages& pages, uptr address, const void* data, usize count);

Result<uptr> native_mmap(
    sched::ProcessResources& resources,
    uptr hint,
    usize length,
    uptr protection,
    uptr flags,
    uptr fd,
    uptr offset,
    fs::Node* source = nullptr,
    usize file_size = 0,
    SharedFileHandle shared_file = {},
    bool writable = true,
    std::span<const std::byte> archive = {},
    bool privileged = false,
    ipc::sysv::Attachment* attachment = nullptr
);

Status resize_shm(SharedMemoryFiles& files, SharedFileHandle handle, usize size);

Status native_mprotect(sched::ProcessResources& resources, uptr address, usize length, uptr protection);

Status native_munmap(sched::ProcessResources& resources, uptr address, usize length);
// mremap with MREMAP_MAYMOVE semantics (`may_move`): docs/modules/desktop-abi.md.
Result<uptr> native_mremap(
    sched::ProcessResources& resources,
    uptr address,
    usize old_length,
    usize new_length,
    bool may_move,
    bool privileged = false
);

Result<uptr> native_brk(sched::ProcessResources& resources, uptr address, bool privileged = false);

Status store(Pages& pages, uptr address, const void* data, usize count);

inline Status string_from_user(const hw::AddressSpace& space, uptr address, FixedString<256>& result)
{
    return uaccess::copy_string(space, address, result);
}

inline Status pathname_from_user(const hw::AddressSpace& space, uptr address, PathString& path)
{
    return uaccess::copy_pathname(space, address, path);
}

inline i64 error(Status status)
{
    return -syscall::ErrnoMapper::errno_for(status);
}

Status encode_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result);
Status set_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result);
[[maybe_unused]] void emit_pipe_vectors(const PipeVectors& vectors);
bool pipe_ranges(const hw::AddressSpace& space, uptr address, usize count, const PipeVectors& vectors, bool output);
Status pipe_scatter(
    const hw::AddressSpace& space,
    uptr address,
    std::span<const std::byte> bytes,
    const PipeVectors& vectors,
    usize skip = 0
);
memory::ObjectHandle pipe_read_object(sched::ProcessId pid, sched::ThreadId tid);
void cancel_pipe_read(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome = "cancelled",
    i64 result = -125
);
void cancel_pipe_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid = 0);
void prune_pipe_reads(Kernel& kernel);
void prune_pipe_waits(Kernel& kernel);
i64 resume_pipe_read(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete);
i64 begin_pipe_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    i32 fd,
    u16 description_id,
    uptr output,
    usize count,
    bool& complete,
    const PipeVectors& vectors = {}
);

// Signal policy uses the ordinary serialized native signal service.
// The SIGPIPE a free call owes its own thread (queue_pipe_sigpipe), per CPU;
// the step takes it once the call returned and queues it under the signal gate.
inline constinit std::array<std::atomic<u32>, smp::max_cpus> free_sigpipes{};

inline void owe_free_sigpipe(sched::ThreadId tid)
{
    if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
    {
        free_sigpipes[cpu].store(static_cast<u32>(tid), std::memory_order_relaxed);
    }
}

[[nodiscard]] inline sched::ThreadId take_free_sigpipe()
{
    const auto cpu = smp::current_cpu();
    return cpu < smp::max_cpus ? free_sigpipes[cpu].exchange(0, std::memory_order_relaxed) : 0;
}

memory::ObjectHandle pipe_write_object(sched::ProcessId pid, sched::ThreadId tid);
void cancel_pipe_write(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome = "cancelled",
    i64 result = -125
);
usize pipe_write_needed(Kernel& kernel, const PipeWriteWait& wait);
void prune_pipe_writes(Kernel& kernel);
i64 pipe_write_terminal_result(const PipeWriteWait& wait, i64 failure);
i64 resume_pipe_write(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete);
i64 begin_pipe_write(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    i32 fd,
    u16 description_id,
    uptr input,
    usize count,
    bool& complete,
    const PipeVectors& vectors = {}
);
// PTY reads and writes of both personalities. A Linux wait binds its syscall
// origin when armed, so a caught signal can interrupt or restart it.
memory::ObjectHandle pty_wait_object(sched::ProcessId pid, sched::ThreadId tid);
void cancel_pty_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid = 0);
// Retires one PTY wait object (the signal family's interruption).
void cancel_pty_wait(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome = "cancelled",
    i64 result = -125
);
void prune_pty_waits(Kernel& kernel);
i64 resume_pty_io(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete);
i64 begin_pty_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    i32 fd,
    u16 description_id,
    uptr address,
    usize count,
    bool writing,
    bool& complete,
    const PipeVectors& vectors = {}
);
// Terminals (tty.cpp). Console ingress runs the line discipline and emits its
// echo; writes go through OPOST and return the full count (at most 64 KiB per
// call); reads copy out before they consume. Every path drains the terminal
// outbox, as do the top of step() and the exit commit.
void tty_console_input(Kernel& kernel, char value, sched::WakeSource source);
// Writes check TOSTOP first; `fd` and `complete` serve a job-control park.
// A description opened through /dev/console skips the job-control check of
// reads and writes (Linux redirected_tty_write).
i64 tty_console_write(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& caller,
    const sched::OpenFileDescription& description,
    std::span<const PipeVector> vectors,
    i32 fd,
    bool& complete
);
// `arguments`/`vectored`: the read or readv call a Linux wait binds.
i64 tty_console_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& caller,
    const sched::OpenFileDescription& description,
    std::span<const PipeVector> vectors,
    bool& complete,
    const std::array<uptr, 6>& arguments,
    bool vectored
);
// Display, input and seat descriptors (display.cpp, docs/modules/display-input.md).
// Each returns false when the descriptor is not a display, input or seat node.
bool display_ioctl(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& arguments,
    bool& complete,
    i64& result
);
bool display_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& arguments,
    bool& complete,
    i64& result
);
// The service pass (housekeeping, under the kernel lock): drains seat0's
// input devices, acts on the rescue chord and wakes the readers and polls of
// readable nodes on their device_read channel. Returns the sample for heap
// expiry. While a lease is held or retiring, display_service_due() keeps the pass going.
Result<u64> display_service(Kernel& kernel);
void display_poll_timeout(Kernel& kernel, u64 now);
[[nodiscard]] bool display_service_due();
// The device_read channel a poll of a display or input node watches; 0 for
// any other node.
[[nodiscard]] u64 display_node_wait_key(fs::DisplayNode node);
// Poll readiness of a display, input or seat description for `pid`; false when
// the description is none of them.
bool display_poll_events(Kernel& kernel, sched::ProcessId pid, u16 description, u16 requested, u16& events);
bool display_poll_events(sched::ProcessId pid, fs::DisplayNode node, u16 requested, u16& events);

// desktop.cpp: eventfd, timerfd, signalfd and epoll descriptors
// (docs/modules/desktop-abi.md). desktop_poll_events answers all but epoll
// instances, whose readiness wait.cpp evaluates from their registrations.
inline u16 reported_events(u16 events, u16 requested, u16 read_normal, u16 write_normal, bool epoll)
{
    // POLLNVAL alone must not end a scan before a later batch.
    u16 result = events & (OK_POLLERR | OK_POLLHUP | (epoll ? 0 : OK_POLLNVAL));
    result |= events & requested & static_cast<u16>(posix::ReadyEvents::read_hangup);
    if (events & OK_POLLIN)
    {
        result |= requested & (OK_POLLIN | read_normal);
    }
    if (events & OK_POLLOUT)
    {
        result |= requested & (OK_POLLOUT | write_normal);
    }
    return result;
}

inline u32 epoll_mask(u16 revents, u32 requested)
{
    // EPOLLRDHUP follows a hangup here.
    return (revents & ~u32{OK_POLLNVAL}) | ((revents & OK_POLLHUP) ? requested & 0x2000u : 0);
}

inline std::array<u8, 16> epoll_record(u32 events, u64 data, usize offset, bool swap)
{
    std::array<u8, 16> record{};
    const u32 mask = swap ? std::byteswap(events) : events;
    const u64 value = swap ? std::byteswap(data) : data;
    __builtin_memcpy(record.data(), &mask, sizeof(mask));
    __builtin_memcpy(record.data() + offset, &value, sizeof(value));
    return record;
}

Result<u64> sample_epoll_timers(sched::SchedulerState& scheduler, u16 instance, u32 generation);
// The readiness an epoll instance would see for this description now.
Result<posix::DescriptorReadiness> watched_description_readiness(
    Kernel& kernel,
    sched::ProcessId pid,
    u16 id,
    const sched::PollSource& source,
    posix::ReadyEvents requested
);
Result<sched::TimerfdTime> timerfd_sample(sched::SchedulerState& scheduler, u16 id, bool require_wall = false);
u16 desktop_events(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ThreadId tid,
    u16 description_id,
    sched::DesktopHandle handle,
    std::optional<sched::SchedulerState::TimerfdReadiness>& timer
);
bool desktop_poll_events(Kernel& kernel, PollWait& wait, usize index, sched::DesktopHandle handle, u16& events);
bool desktop_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& a,
    bool writing,
    bool& complete,
    i64& result
);
// readv and writev of a desktop descriptor: the vectors gathered into (or
// scattered from) one transfer, as Linux loops a file without read_iter.
i64 desktop_vector_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    i32 fd,
    std::span<const PipeVector> vectors,
    bool writing,
    bool& complete
);
// signals.cpp: signalfd's view of the calling thread's pending signals.
i64 signalfd_take(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::SignalMask mask,
    std::span<std::byte> output
);
bool signalfd_pending(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid, sched::SignalMask mask);
bool display_mmap(
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& target,
    const std::array<uptr, 6>& arguments,
    i64& result
);
// An exiting process's seat lease ends and its dumb buffers are destroyed.
Status retire_display_owner(sched::ProcessId pid);
// module_files.cpp: descriptors naming a native module's file
// (docs/modules/module-files.md). Transfers borrow the caller's pinned
// description. ioctl and mmap return false for a non-module file. A call
// whose module returned -ERESTARTSYS parks for its restart or EINTR
// (`complete` false; module-files.md "Signals").
// A module file call of `thread` sleeps on `ticket`. It is dispatched again when
// the wait ends, unless `fd` stopped naming the file; a caught signal ends it.
void bind_module_wait(
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::ModuleFileHandle file,
    i32 fd,
    sched::WaitTicket ticket,
    u64 key
);
bool module_file_ioctl(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& arguments,
    bool& complete,
    i64& result
);
// read/write, or pread64/pwrite64 (`positioned`: the offset is arguments[3]).
i64 module_file_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& arguments,
    bool writing,
    bool& complete,
    const sched::OpenFileDescription& target,
    bool positioned = false
);
// readv/writev (and the single-vector calls above): one module call per segment.
i64 module_file_vector_io(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    i32 fd,
    std::span<const PipeVector> vectors,
    bool writing,
    bool& complete,
    const sched::OpenFileDescription& target,
    std::optional<u64> offset
);
bool module_file_mmap(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::PinnedDescription& target,
    const std::array<uptr, 6>& arguments,
    bool& complete,
    i64& result
);
// The device_read channel a poll of a module file watches; 0 for another description.
[[nodiscard]] u64 module_file_wait_key(sched::ModuleFileHandle handle);
// The module's ready mask for a description; false when it names no module file.
bool module_file_poll_events(Kernel& kernel, sched::ProcessId pid, sched::ModuleFileHandle handle, u16& events);
// Native terminal ioctls (struct ok_termios); Linux uses TtyIoctlCodec in linux_bootstrap.hpp.
i64 tty_terminal_control(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const std::array<uptr, 6>& arguments,
    bool& complete
);
// The job-control gate (docs/modules/tty.md section 9.6, Linux
// __tty_check_change). It acts only when `ref` is the caller's controlling
// terminal, has a foreground group and the caller is not in it. A write is
// checked only under TOSTOP. `park`: the caller's group got SIGTTIN/SIGTTOU
// and the call waits in ThreadWaitReason::job_control until a continue, a
// foreground change or a signal ends the park; it then re-dispatches.
enum class TtyAccess : u8
{
    read,
    write,
    change
};
enum class TtyGate : u8
{
    go,
    io_error,
    park
};
TtyGate tty_check(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    TtyAccess access
);
// Parks the running `thread` (would_block with `parked` set).
Status tty_park(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    i32 fd,
    bool& parked
);
// tty_check then tty_park: {} to go on, io_error, or the park.
Status tty_gate(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::TerminalRef ref,
    TtyAccess access,
    i32 fd,
    bool& parked
);
// Sends queued terminal signals; true when any outbox held entries.
bool tty_drain_outbox(Kernel& kernel);

memory::ObjectHandle child_wait_object(sched::ProcessId pid, sched::ThreadId tid);
// Return a ready child PID, ECHILD, EFAULT, zero for WNOHANG, or EAGAIN
// exclusively for a matching live child. Never retain a canonical PCB pointer.
i64 child_wait_probe(
    Kernel& kernel,
    sched::ProcessId pid,
    const ChildWaitRequest& request,
    ChildWaitReport* report = nullptr
);
void cancel_child_wait(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome = "cancelled",
    i64 result = -125
);
void cancel_child_wait(Kernel& kernel, sched::ProcessId pid);
void prune_child_waits(Kernel& kernel);
i64 resume_child_wait(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete);
memory::ObjectHandle native_udp_receive_object(sched::ProcessId pid, sched::ThreadId tid);
memory::ObjectHandle native_udp_receive_object(const sched::ThreadControlBlock& thread);
void retire_native_udp_receives(Kernel& kernel, sched::ProcessId pid, std::optional<sched::ThreadId> tid = {});
Status retire_native_udp_receives_for_exec(Kernel& kernel, sched::ProcessId pid);
// Exec's check, before it evicts siblings, that the retirement above will succeed.
Status prepare_native_udp_receives_for_exec(sched::ProcessId pid);
i64 resume_native_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    memory::ObjectHandle object,
    bool& complete
);
Status service_udp_receives(Kernel& kernel, bool review = true);
Status scan_native_udp_receives(Kernel& kernel);
Status notify_udp_receives(Kernel& kernel);

// Socket receive waits enlisted in their socket's queue, readiness
// evaluations, and waits that found their queue full (forcing rescans).
struct UdpWaitCounters
{
    u64 queued{}, evaluated{}, unqueued{};
};

struct NetworkReport
{
    net::TcpWaitStats tcp{};
    UdpWaitCounters udp{};
    Kernel::TransmitStats tx{};
    bool waits_changed{}, tx_changed{};
};

extern Kernel* network_kernel;
NetworkReport network_report();
void report_network_waits(bool failures_only = false);

// Output watches also link this channel for shared device credit.
inline constexpr u64 udp_credit_channel = ~u64{0};

[[nodiscard]] constexpr u64 udp_poll_channel(u32 endpoint)
{
    return endpoint & 0xffu;
}

// The owned result of a thread's completed poll, futex WAIT or sleep,
// settled at its dispatch (spec 4.4); empty when it has none and dispatch
// goes on.
std::optional<i64> resume_owned_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
);
// The waits a syscall dispatched without the kernel lock arms (WP6): a futex
// WAIT or a sleep. free_owned_wait: the running thread's finished wait is
// one of them (only its own records are read); resume_free_wait settles it
// as resume_owned_wait does, without the kernel lock.
bool free_owned_wait(const sched::ThreadControlBlock& thread);
std::optional<i64> resume_free_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);
bool free_hotplug_result(const sched::ThreadControlBlock& thread);
// A completed futex WAIT's result (spec 4.4): ready 0, timeout -110, any
// other completion -4. The wait leaves its queue if it is still listed (a
// timeout or a cancel left it there) and its record is retired. Empty when
// the record is not this continuation's (it is retired) or the runtime
// stopped.
std::optional<i64> resume_futex(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    memory::ObjectHandle object
);
// The poll audit's probed waiter (spec 4.10): readiness no wake reported
// completes its wait and counts poll_audit_ready.
void audit_probed_poll(Kernel& kernel, sched::ThreadRef chosen);
// The poll audit checks credit only for output watches.
[[nodiscard]] bool udp_executor_wake_owed(Kernel& kernel, bool credit = false);
// Installs the lock-violation recorder and arms require_bkl; once,
// just before secondary CPUs are admitted (src/user/runtime/interrupts.cpp).
void arm_kernel_checks();
RobustWalkReport retire_robust(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadLocalState& tls,
    sched::ThreadId owner
);
void clear_child_tid(Kernel& kernel, sched::ProcessControlBlock& process, sched::ThreadLocalState& tls, bool peers);
void clear_group_tids(Kernel& kernel, sched::ProcessControlBlock& process);
void finish(Kernel& kernel, sched::ProcessId pid, i32 code, u8 signal = 0);
// The signal gate (WP7b): one class B gate (rank `signal`, above the kernel
// lock) over the runtime's signal state: the per-process actions, queues
// and records (private_signal_actions), the per-thread queues and
// altstacks, the threads' signal masks, the signal-wait and poll-mask
// records, owed kernel signals and the timer tables. Every path that reads
// or writes that state holds it: the signal calls (which then need no
// kernel lock), and under the kernel lock the delivery, the interrupted-wait
// resumes, the park's owner check, housekeeping, and the process and wait
// calls. Its holder may copy to and from user memory (class B) but never
// takes the kernel lock; a group quiesce releases it while it waits (rule
// W0). A hold is re-entrant on its CPU.
using smp::signal_gate;

class SignalHold final
{
public:
    SignalHold() noexcept
        : entered_(signal_gate.enter_scope())
    {
    }

    ~SignalHold()
    {
        if (entered_)
        {
            signal_gate.leave();
        }
    }

    SignalHold(const SignalHold&) = delete;
    SignalHold& operator=(const SignalHold&) = delete;

private:
    bool entered_;
};

// The task table for a signal call's lookups of other processes and their
// generation (spec 3.2 (c), 4.7), which a kill made without the kernel lock
// needs; re-entrant on its CPU. No user copy may run under it.
class TaskTableLookup final
{
public:
    explicit TaskTableLookup(sched::TaskTableLock& lock) noexcept
        : lock_(lock)
        , taken_(!lock.owned_by_current_cpu())
    {
        if (taken_)
        {
            lock_.lock();
        }
    }

    ~TaskTableLookup()
    {
        if (taken_)
        {
            lock_.unlock();
        }
    }

    TaskTableLookup(const TaskTableLookup&) = delete;
    TaskTableLookup& operator=(const TaskTableLookup&) = delete;

private:
    sched::TaskTableLock& lock_;
    bool taken_;
};

// Counts held_asserts when the runtime armed its checks and this CPU does not
// hold the signal gate.
void check_signal_held(const char* site);
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
// Ordinary bounded boot-CPU service; diagnostics have a separate Debug gate.
inline constexpr auto private_signal_profile = lu::configured_native_profile();
using PrivateSignalQueue = sched::PendingSignals<SignalActionCodec<private_signal_profile>::max_signal>;
using PrivateProcessQueue = ProcessPendingSignals<SignalActionCodec<private_signal_profile>::max_signal>;

struct PrivateSignalActions
{
    sched::ProcessId pid{};
    u64 epoch{};
    sched::SignalActionTable table{};
    PrivateProcessQueue shared{};
    bool group_kill{};
    // A fatal default decided at generation (native recipients, and Linux
    // recipients that cannot take it in a thread); applied at the next step.
    u8 deferred_fatal{};
    ChildExitLineage lineage{};
};

struct OwedKernelSignals
{
    sched::ProcessId pid{};
    u64 epoch{};
    u32 bits{};
};

extern ProcessTable<OwedKernelSignals> jobctl_owed;
extern sched::TaskBits<sched::max_processes> settle_slots;
extern sched::TaskBits<sched::max_processes> owed_slots;
void bind_timer_fields(sched::SchedulerState::ProcessRows& rows);
void construct_timer_fields(uptr address);
extern ProcessTable<PrivateSignalActions> private_signal_actions;
extern memory::LeaseTable<PrivateSignalQueue> private_signal_queues;
extern memory::LeaseTable<sched::SignalAltstack> private_signal_altstacks;

using PrivateChildExit = ChildExitLifecycle<private_signal_profile>;
PrivateSignalActions* private_signal_find(sched::ProcessId pid);

PrivateSignalActions* private_signal_process(Kernel& kernel, sched::ProcessId pid);
void private_signal_retire(sched::ProcessId pid);
PrivateSignalQueue* private_signal_queue(const sched::ThreadControlBlock& thread);
void private_signal_thread_retire(sched::ProcessId pid, sched::ThreadId tid, memory::KernelEntryStackHandle lease);
sched::SignalAltstack* private_signal_altstack(const sched::ThreadControlBlock& thread);
Status private_signal_fork(
    Kernel& kernel,
    sched::ProcessId parent,
    sched::ThreadId caller,
    sched::ProcessId child,
    bool clear_handlers = false
);
void private_signal_exec_pending(sched::ProcessControlBlock&, PrivateSignalQueue*, sched::SignalAltstack);
void private_signal_exec_commit(Kernel&, sched::ProcessControlBlock&);

inline void private_signal_exec(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    PrivateSignalQueue* previous,
    sched::SignalAltstack old_stack
)
{
    private_signal_exec_pending(process, previous, old_stack);
    if (runtime_failure)
    {
        private_signal_exec_commit(kernel, process);
    }
}

bool private_signal_deliver(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool defer_exit = false,
    const sched::PendingSignalInfo* fault = nullptr,
    hw::UserFrame* backend = nullptr
);
bool private_sleep_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const sched::SchedulerState::WaitSnapshot& wait
);
bool private_sleep_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    std::optional<u64> reviewed = {}
);

bool private_pipe_wait_admitted(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    bool writing
);
enum class PipeSignalResume : u8
{
    proceed,
    stay,
    locked
};
PipeSignalResume private_resume_pipe_signal(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool writing,
    bool probed
);

bool private_pipe_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_pipe_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);

bool private_pipe_write_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_pipe_write_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);

bool private_child_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_child_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);

bool private_futex_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_futex_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);

bool private_poll_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_poll_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);
bool private_signal_wait_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    u64 now
);
bool private_signal_wait_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    u64 now
);
bool private_signal_wait_pending(Kernel& kernel);
i64 native_process_kill(Kernel& kernel, const sched::ProcessControlBlock& sender, u64 raw_pid, u64 raw_signal);
bool private_signal_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete,
    i64& result,
    bool* frame_ready = nullptr
);
// Interval timers (timers.cpp). An expiry signal is sent, dropped as ignored
// or by a departed target, or stays owed to the timer until a later step.
enum class PrivateTimerSend : u8
{
    sent,
    ignored,
    departed,
    retry
};
// `replay`: a retry whose CONT/stop side effects already ran.
PrivateTimerSend private_timer_signal(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    sched::PendingSignalInfo info,
    bool replay = false
);
bool private_timer_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    i64& result
);
// Every process's timers (models, and any pass that must see all of them).
bool private_timer_service(Kernel& kernel, u64 now);
void private_timer_selected(Kernel& kernel, sched::ProcessControlBlock& process, u64 now);
bool private_timer_review_pending(bool entering_user = true);
bool private_timer_armed(usize slot);
void private_timer_accounted(usize slot, sched::ProcessId pid);
u64 private_timer_cpu_deadline(Kernel& kernel);
void private_timer_unignore(sched::ProcessId pid, u32 signal);
void private_timer_preview(sched::ProcessId pid, sched::PendingSignalInfo& info);
void private_timer_dequeued(sched::ProcessId pid, const sched::PendingSignalInfo& info, bool shared);

// Keep the original ticket for validation even when the reported overrun changed.
template <typename Queue>
bool consume_signal(
    sched::ProcessId pid,
    Queue& queue,
    const typename Queue::Delivery& ticket,
    bool shared,
    const sched::PendingSignalInfo* prepared = nullptr
)
{
    auto info = prepared ? *prepared : ticket.info;
    if (!prepared)
    {
        private_timer_preview(pid, info);
    }
    if (!queue.consume(ticket))
    {
        return false;
    }
    private_timer_dequeued(pid, info, shared);
    return true;
}

// Cancelling the POSIX timer leaves only a coalesced ITIMER_REAL to settle.
template <typename Queue>
void cancel_timer_records(sched::ProcessId pid, Queue& queue, bool shared, u32 signal = 0, i32 timer = -1)
{
    typename Queue::Delivery ticket;
    while (queue.peek_timer(ticket, signal, timer))
    {
        const sched::PendingSignalInfo occurrence{ticket.info.signal};
        if (!consume_signal(pid, queue, ticket, shared, &occurrence))
        {
            fail_runtime(Status::fault("timer cancellation lost its queue ticket"));
            return;
        }
    }
}

enum class SignalDiscard : u8
{
    ignored,
    job_control
};
void discard_signals(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    PrivateProcessQueue& shared,
    u32 signal,
    SignalDiscard reason
);

// The timers of the process slots whose deadline key expired (spec 4.6);
// each one's key is set to its next expiry again.
void private_timer_service_due(Kernel& kernel, u64 now, std::span<const u16> slots);
Status private_timer_service_wait(Kernel& kernel, const sched::ProcessControlBlock& owner, bool timed, u64& now);
void private_timer_exec(sched::ProcessId pid);
void private_timer_discard(Kernel& kernel, sched::ProcessId pid, u32 signal);
// A CONT or stop discarded `signal`: an expiry still owed to its timer goes
// with the queued records (Linux flushed the record it queued at expiry).
void private_timer_discard_owed(sched::ProcessId pid, u32 signal);
void private_timer_thread_exit(sched::ProcessId pid, sched::ThreadId tid, const PrivateSignalQueue& queue);
// The signal's action is ignored now (SIG_IGN, or a default that ignores it).
bool private_signal_ignored(Kernel& kernel, sched::ProcessId pid, u32 signal);
void private_timer_retire(sched::ProcessId pid);

struct PrivateTimerCounters
{
    u64 armed{}, expired{}, signalled{}, dequeued{}, retried{};
};

PrivateTimerCounters private_timer_counters();
Status private_child_exit_prepare(
    Kernel& kernel,
    const sched::ProcessControlBlock& parent,
    sched::ChildExitStatus cause,
    PrivateChildExit::Completion& completion,
    PrivateChildExit::Adoption& adoption,
    bool notify
);
Status private_child_exit_commit(Kernel& kernel, PrivateChildExit::Completion& completion);

bool private_child_reap(Kernel& kernel);
// Job control (jobctl.cpp). Delivery consumed a default stop: an orphaned
// group (or init) discards TSTP/TTIN/TTOU, otherwise the process stops and its
// parent is notified. The settle pass applies a pending default stop that only
// threads parked in waits can take, then ends each job-control park of a
// running Linux process whose interrupting signal is gone.
bool private_jobctl_discard_stop(Kernel& kernel, const sched::ProcessControlBlock& process, u32 signal);

// One group send under the signal gate and the task table: no member's
// parent, group or session changes, so its stops ask once whether the group
// is orphaned.
class GroupStopScope final : private NonCopyable
{
public:
    GroupStopScope();
    ~GroupStopScope();

    bool orphaned(Kernel& kernel, sched::ProcessId group);

private:
    GroupStopScope* outer_;
    sched::ProcessId group_{};
    bool orphaned_{};
};

void private_jobctl_stop(Kernel& kernel, sched::ProcessControlBlock& process, u32 signal);
bool private_jobctl_stop_wait(Kernel& kernel, sched::ProcessControlBlock& process, sched::ThreadControlBlock& thread);
void private_jobctl_settle(Kernel& kernel);
void private_park_condemn(Kernel& kernel, sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread);
void private_terminal_park_settle(Kernel& kernel);
i64 private_signal_wait_enqueue(
    Kernel& kernel,
    sched::ProcessControlBlock& recipient,
    sched::ThreadControlBlock& target,
    sched::PendingSignalInfo info
);
bool private_signal_admit_blocked(
    Kernel& kernel,
    const sched::ProcessControlBlock& recipient,
    const sched::ThreadControlBlock& target,
    const sched::SchedulerState::WaitSnapshot& wait
);
bool private_signal_admit_blocked(
    Kernel& kernel,
    const sched::ProcessControlBlock& recipient,
    const sched::ThreadControlBlock& target
);
// Queue hint for lock admission. Concurrent generation also probes the
// registered ticket and vetoes an active owner's return.
bool private_signal_maybe_pending(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
// private_signal_admit_blocked for the running thread's own futex, sleep or
// cpuN/online wait, the waits a syscall dispatched without the kernel lock
// arms: it reads only that thread's records. nullopt for any other wait.
std::optional<bool> private_free_wait_admitted(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const sched::SchedulerState::WaitSnapshot& wait
);
// Generators use the same observation for placement and admission.
bool private_wait_interruptible(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const sched::SchedulerState::WaitSnapshot& wait
);
// Generation's probe (spec 4.7): after a signal was queued for `process`,
// every waiting thread whose wait it may interrupt is probed; a parked one
// is queued so that its resume re-evaluates the wait.
void private_signal_probe(Kernel& kernel, sched::ProcessControlBlock& process);
// Whether a pending signal settles `thread`'s wait at its next dispatch: the
// readiness of the per-family signal completions the resume runs (a signal
// that interrupts the wait, or an ignored one a signal wait discards).
bool private_wait_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    const sched::SchedulerState::WaitSnapshot& wait,
    u64 now
);
// The first pending signal `thread` would take that interrupts a wait (not
// ignored, not a default stop), when its action is supported.
bool private_signal_interrupting(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    u32& signal,
    sched::SignalAction& action
);
// Terminal waits of Linux processes (jobctl.cpp): console reads and PTY reads
// and writes whose syscall origin is bound. Data, EOF or room wins over a
// signal; otherwise a caught signal gives EINTR (a partial write its count) or
// a restart under SA_RESTART, and a terminating default ends the process.
// The same family serves module file calls parked on their file (a blocking
// read, or a module's -ERESTARTSYS; module-files.md "Signals").
bool private_terminal_signal_owned(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
bool private_terminal_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
bool private_terminal_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);
// The generation core (Linux prepare_signal/complete_signal order) shared by
// kill, tkill/tgkill, group kill, process timers and kernel senders. The
// signal in `info` is in the recipient's numbering; callers have done lookup,
// range, permission and the zero probe.
enum class JobSignalOutcome : u8
{
    accepted,
    ignored,
    departed,
    retry,
    refused,
    exhausted,
    full,
    invalid,
    unavailable
};

struct JobSignalRequest
{
    sched::PendingSignalInfo info{};
    sched::ThreadId named{}; // Its mask decides ignored generation; 0 names the leader.
    bool directed{};         // Only `named` may take the signal (tkill, tgkill, SIGEV_THREAD_ID).
    bool kernel{};           // A caught signal no thread can take now is retried, not refused.
    bool replay{};           // Owed retry: the CONT/stop side effects already ran.
    PrivateChildExit::JobLinks* links{};
    bool broadcast{}; // An accepted job signal can wait in the shared queue.
};

JobSignalOutcome private_generate_signal(
    Kernel& kernel,
    sched::ProcessControlBlock& recipient,
    const JobSignalRequest& request
);

// Permission comes from kill's credential check or the job controller.
JobSignalOutcome generate_native_process_signal(
    Kernel& kernel,
    sched::ProcessControlBlock& recipient,
    u32 signal,
    u32 sender_pid,
    u32 sender_uid,
    bool broadcast = false
);

// kill/tkill/tgkill errno of an outcome.
[[nodiscard]] constexpr i64 private_job_signal_result(JobSignalOutcome outcome)
{
    switch (outcome)
    {
        case JobSignalOutcome::accepted:
        case JobSignalOutcome::ignored:
        case JobSignalOutcome::departed:
            return 0;
        case JobSignalOutcome::full:
            return -11;
        case JobSignalOutcome::invalid:
            return -22;
        case JobSignalOutcome::exhausted:
        case JobSignalOutcome::unavailable:
            return -12;
        default:
            return -95;
    }
}

// Decide pending fatal defaults before fork publication or the next file slice.
void private_condemn_pending(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
bool private_fork_stop(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
);
void notify_parent_death(Kernel& kernel, const sched::ProcessControlBlock& parent, sched::ThreadId tid = 0);
// Generation can queue a signal without completing the receiving wait.
bool private_jobctl_admit_blocked(
    Kernel& kernel,
    const sched::ProcessControlBlock& recipient,
    const sched::ThreadControlBlock& target,
    i32 signal,
    const sched::SchedulerState::WaitSnapshot& wait
);
// Kernel-originated signals (Linux SEND_SIG_PRIV): SI_KERNEL, no permission
// check, `signal` in native numbering and translated per recipient. A caught
// signal that only threads in uninterruptible waits could take is owed and
// retried by private_jobctl_service at every step until a wait completes.
// Exit, pid-slot reuse (epoch change), an exec into another personality,
// SIG_IGN or the opposite CONT/stop drops it; a same-personality exec keeps it.
enum class KernelSignalSend : u8
{
    sent,
    ignored,
    departed,
    owed
};
KernelSignalSend send_kernel_process_signal(
    Kernel& kernel,
    sched::ProcessId pid,
    u32 signal,
    PrivateChildExit::JobLinks* links = nullptr
);

struct KernelGroupSignal
{
    u32 matched{}, sent{}, ignored{}, departed{}, owed{};
};

KernelGroupSignal send_kernel_group_signal(Kernel& kernel, sched::ProcessId group, u32 signal);
bool private_jobctl_service(Kernel& kernel);
bool private_jobctl_owed(usize slot);
void private_jobctl_retry(Kernel& kernel, sched::ProcessControlBlock& process);
void private_jobctl_retire(sched::ProcessId pid);
void private_jobctl_discard_owed(sched::ProcessId pid, u32 signal);
// Linux is_ignored(): SIG_IGN or blocked by `thread`; native processes have
// SIG_IGN only. `signal` is in native numbering.
bool private_signal_ignored_or_blocked(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread,
    u32 signal
);
bool private_group_orphaned(Kernel& kernel, sched::ProcessId group);
// Linux __tty_check_change for a background member of the terminal's session
// (`signal` is native SIGTTIN or SIGTTOU). `restart` means the caller's group
// got the signal and the caller stopped or has a signal that interrupts a
// park; otherwise the result is io_error (init drops its stop).
enum class BackgroundAccess : u8
{
    allowed,
    io_error,
    restart
};
BackgroundAccess private_terminal_background(
    Kernel& kernel,
    sched::ProcessControlBlock& caller,
    sched::ThreadControlBlock& thread,
    u32 signal
);
// Parks the running `thread` in ThreadWaitReason::job_control under `key` and,
// for Linux, binds the park to its syscall origin; -11 with `complete` false.
i64 private_job_control_park(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    u64 key,
    i32 fd,
    bool& complete
);
// Native rt_sigaction: SIG_DFL and SIG_IGN only (ok/uapi/job_control.h).
i64 native_signal_action(Kernel& kernel, sched::ProcessControlBlock& process, const std::array<uptr, 6>& arguments);
// Exec: SIG_IGN kept under the new numbering (MIPS), except SIGCHLD in a
// native image; owed kernel signals dropped on a personality change.
void private_jobctl_exec(Kernel& kernel, sched::ProcessControlBlock& process, Personality previous);
// The exit commit: init adoption, then the terminal outbox, then the
// orphaned-group pass sending SIGHUP and SIGCONT (Linux kill_orphaned_pgrp).
Status private_exit_commit(
    Kernel& kernel,
    sched::ProcessId pid,
    const PrivateChildExit::Completion& completion,
    const PrivateChildExit::Adoption& adoption
);
#endif
// Completes one queued futex wait as a WAKE would (the peer fixture's
// control completion); its owner produces the result when it resumes.
bool wake_futex_object(Kernel& kernel, memory::ObjectHandle object);
enum class FutexInterrupt : u8
{
    interrupted, // Published and interrupted.
    completed,   // A waker, the timeout or a cancel completed it first.
    failed,      // The publication or the interrupt failed.
};

// The signal side of spec 4.5, at the owner's probed dispatch. Under the
// bucket that lists the wait, it leaves the queue, and while it is still
// pending `publish` writes the interrupted call's outcome into the owner's
// frame and the ticket is interrupted. A wait some other completion reached
// first is left to the resume, which produces that result; the signal stays
// pending. `failed` means a lost publication (the runtime stops).
//
// Every completion of an untimed wait other than this one holds its bucket
// (WAKE, WAKE_OP, REQUEUE) or runs while the owner is off its CPU (the
// quiescer's cancel), so the pending check, the publication and the
// interrupt cannot be split; only an untimed wait restarts, and its restart
// permit validates only while the wait is pending. The expiry of a timed
// wait holds `task` alone, so a timed wait is interrupted first and its
// EINTR published after: an expiry that lands in between finds it complete.
template <typename Publish>
FutexInterrupt interrupt_futex_wait(Kernel& kernel, FutexWait& wait, Publish&& publish)
{
    const auto index = futex_buckets.lock_linked(wait);
    if (index == FutexBucketTable::none)
    {
        return FutexInterrupt::completed;
    }
    futex_buckets.unlink(index, wait);
    auto outcome = FutexInterrupt::completed;
    if (wait.timeout.armed())
    {
        if (kernel.scheduler().signal_wait(wait.ticket) == sched::SchedulerState::WaitClaim::won)
        {
            outcome = std::forward<Publish>(publish)() ? FutexInterrupt::interrupted : FutexInterrupt::failed;
        }
    }
    else if (kernel.scheduler().wait_pending(wait.ticket))
    {
        outcome = std::forward<Publish>(publish)()
                          && kernel.scheduler().signal_wait(wait.ticket) != sched::SchedulerState::WaitClaim::stale
                      ? FutexInterrupt::interrupted
                      : FutexInterrupt::failed;
    }
    futex_buckets[index].lock.unlock();
    return outcome;
}

void finish(Kernel& kernel, sched::ProcessId pid, i32 code, u8 signal);

Status set_linux_udp_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result);

template <lu::Profile Target>
bool linux_udp_delay_slot_excluded(const hw::Trap& trap)
{
    if constexpr (Target == lu::Profile::mips || Target == lu::Profile::mips64)
    {
        return trap.kind == hw::TrapKind::syscall && trap.vector == 8 && ((trap.error_code >> 2) & 0x1f) == 8
               && (trap.error_code & 0x80000000U);
    }
    else
    {
        return false;
    }
}

bool linux_udp_frame(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

i64 dispatch_batch(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
);
std::optional<Status> direct_socket(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& published
);
Status dispatch_linux_udp(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool* local = nullptr
);

class TcpImmediateRuntime final
{
    using IpOptions = lu::UdpIpOptions<lu::configured_native_profile()>;
    using Timeout = TcpTimeout<lu::configured_native_profile()>;
    using Access = TcpImmediateAccess<lu::configured_native_profile()>;
    using Call = lu::TcpCall;
    using Constants = lu::UdpConstants<lu::configured_native_profile()>;
    using AcceptCall = lu::TcpAcceptCall<lu::configured_native_profile()>;
    static constexpr usize profile = static_cast<usize>(lu::configured_native_profile());

    using Request = TcpRequest;

public:
    Status dispatch(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        bool* local = nullptr
    )
    {
        // One instance for every CPU: the network service gate serializes it.
        net::ServiceScope net_service{net::ServiceScope::Access::update};
        if (busy_)
        {
            return Status::busy("TCP immediate runtime is not reentrant");
        }

        struct Scope
        {
            bool& busy;

            explicit Scope(bool& value)
                : busy(value)
            {
                busy = true;
            }

            ~Scope()
            {
                busy = false;
            }
        } scope{busy_};

        auto admitted = Access::acquire(syscall_origins, process, thread);
        if (!admitted)
        {
            return admitted.status();
        }
        auto& access = admitted.value();
        const auto call = access.operation();
        const bool data = tcp_can_wait(call) && call != Call::connect && call != Call::accept && call != Call::accept4;
        const SyscallOrigins::ImmediateScope proof{access.capture_, data};
        const auto previous_deadline = kernel.native_tcp().endpoints().next_deadline();
        local_transfer_ = false;
        // Only owned frame values and captured IDs survive copied callbacks.
        const auto saved_frame = thread.native_frame;
        const u64 pid = access.pid();
        // The effective call: a legacy socketcall selector (TcpSocketcall), the
        // copied accept route, or the direct call.
        const auto route = [&]() -> lu::TcpCallRoute
        {
            if (!access.linux_personality())
            {
                return {access.operation(), false, 0, 0};
            }
            const auto snapshot = lu::NativeBridge<lu::configured_native_profile()>::snapshot(saved_frame);
            if (const auto socketcall = Socketcall::route(snapshot); socketcall.call != Call::none)
            {
                return {socketcall.call, true, socketcall.array, socketcall.bytes()};
            }
            return AcceptCall::route(snapshot);
        }();
        NetworkFailure failure;
        TcpOriginalDescription original{kernel.scheduler(), kernel.native_tcp(), failure.status};
        const auto operation = [&]() -> Status
        {
            if (!access.live())
            {
                return Status::denied("TCP dispatch lost captured image");
            }
            if (route.operation != access.operation())
            {
                return Status::denied("TCP effective route differs from original capture");
            }
            if (access.linux_personality())
            {
                using Codec = lu::Codec<lu::configured_native_profile()>;
                const auto registers = lu::NativeBridge<lu::configured_native_profile()>::snapshot(saved_frame);
                if (registers.integer[Codec::profile.number_register] != access.raw_syscall())
                {
                    return Status::denied("TCP outer raw syscall differs from captured frame");
                }
            }
            if (access.operation() == Call::accept || access.operation() == Call::accept4)
            {
                auto captured = TcpCapturedAccept<lu::configured_native_profile()>::capture(
                    kernel.scheduler(),
                    saved_frame,
                    access,
                    original
                );
                if (!captured)
                {
                    return publish(kernel, access, {0, mapped_error(access, captured.status())});
                }
                if (captured.value().original != TcpDescriptionKind::retained_tcp)
                {
                    if (access.linux_personality() && original.udp_socket())
                    {
                        const auto flags = static_cast<u32>(captured.value().arguments[3]);
                        const bool invalid = access.operation() == Call::accept4
                                             && (flags & ~(Constants::sock_cloexec | Constants::sock_nonblock));
                        return publish(
                            kernel,
                            access,
                            {0, *Constants::errno_number(invalid ? lu::UdpErrno::e_inval : lu::UdpErrno::e_opnotsupp)}
                        );
                    }
                    const bool bad_fd = captured.value().original == TcpDescriptionKind::bad_fd;
                    const auto number =
                        access.linux_personality()
                            ? *Constants::errno_number(bad_fd ? lu::UdpErrno::e_badf : lu::UdpErrno::e_notsock)
                        : bad_fd ? 9u
                                 : 88u;
                    return publish(kernel, access, {0, number});
                }
                const Request request{captured.value().operation, captured.value().linux, captured.value().arguments};
                return start_transfer(kernel, process, thread, access, original, request);
            }
            i32 original_fd{};
            if (access.operation() != Call::socket)
            {
                // Direct signatures own fd in a saved register, including
                // O32. Accept socketcall selection belongs to the shared path.
                const auto first = first_argument(saved_frame, access);
                if (!first)
                {
                    return publish(kernel, access, {0, mapped_error(access, first.status())});
                }
                original_fd = static_cast<i32>(static_cast<u32>(first.value()));
                if (!access.live())
                {
                    return Status::denied("TCP original capture lost image after fd head copy");
                }
                const auto* current = kernel.scheduler().find(pid);
                if (!current)
                {
                    return Status::denied("TCP captured process disappeared before original selection");
                }
                auto selected = original.acquire(*current, original_fd);
                if (!selected)
                {
                    return publish(kernel, access, {0, mapped_error(access, selected.status())});
                }
                if (selected.value() != TcpDescriptionKind::retained_tcp)
                {
                    if (access.linux_personality() && original.udp_socket()
                        && (access.operation() == Call::shutdown || access.operation() == Call::listen))
                    {
                        auto request = decode(saved_frame, access);
                        if (!request)
                        {
                            return publish(kernel, access, {0, mapped_error(access, request.status())});
                        }
                        if (access.operation() == Call::listen)
                        {
                            return publish(kernel, access, {0, *Constants::errno_number(lu::UdpErrno::e_opnotsupp)});
                        }
                        const auto connected = kernel.native_udp().shutdown(
                            original.udp_socket(),
                            static_cast<u32>(request.value().arguments[1])
                        );
                        if (!connected)
                        {
                            return publish(kernel, access, {0, mapped_error(access, connected.status())});
                        }
                        if (auto status = notify_udp_receives(kernel); !status)
                        {
                            return status;
                        }
                        return publish(
                            kernel,
                            access,
                            {0, connected.value() ? 0u : Constants::not_connected_errno_number()}
                        );
                    }
                    if (selected.value() == TcpDescriptionKind::not_socket
                        && (access.operation() == Call::getsockopt || access.operation() == Call::setsockopt))
                    {
                        if (const u32 udp = original.udp_socket())
                        {
                            auto request = decode(saved_frame, access);
                            if (!request)
                            {
                                return publish(kernel, access, {0, mapped_error(access, request.status())});
                            }
                            auto result = access.operation() == Call::getsockopt
                                              ? udp_option(kernel, access, request.value(), udp)
                                              : udp_set_option(
                                                    kernel,
                                                    access,
                                                    request.value(),
                                                    udp,
                                                    current->credentials().euid == 0
                                                );
                            return result ? publish(kernel, access, result.value()) : result.status();
                        }
                    }
                    const auto number = access.linux_personality()                       ? *Constants::errno_number(
                                                                                               selected.value() == TcpDescriptionKind::bad_fd
                                                                                                   ? lu::UdpErrno::e_badf
                                                                                                   : lu::UdpErrno::e_notsock
                                                                                           )
                                        : selected.value() == TcpDescriptionKind::bad_fd ? 9u
                                                                                         : 88u;
                    return publish(kernel, access, {0, number});
                }
                if (auto status = access.bind_original(original, original_fd); !status)
                {
                    return status;
                }
            }
            auto request = decode(saved_frame, access);
            if (!request)
            {
                return publish(kernel, access, {0, mapped_error(access, request.status())});
            }
            // A legacy argument array can change after the descriptor was pinned.
            if (route.socketcall && access.operation() != Call::socket)
            {
                request.value().arguments[0] = static_cast<u32>(original_fd);
            }
            if (tcp_can_wait(request.value().operation) && request.value().operation != Call::connect)
            {
                return start_transfer(kernel, process, thread, access, original, request.value());
            }
            auto result = execute(kernel, pid, access, original, request.value());
            if (result && request.value().operation == Call::connect
                && !(original.flags() & net::TcpStreamOperations::nonblock)
                && result.value().error == tcp_error(request.value(), lu::tcp_errno_einprogress, 115))
            {
                auto stream = kernel.native_tcp().snapshot(original.handle());
                if (!stream || !stream.value().endpoint || !access.live())
                {
                    return Status::denied("TCP connect lost its stream");
                }
                if (stream.value().options.send_timeout_us == Timeout::immediate)
                {
                    return publish(kernel, access, result.value());
                }
                syscall_origins.defer_tcp(thread);
                access.reset();
                return begin_tcp_wait(
                    kernel,
                    process,
                    thread,
                    original_fd,
                    original,
                    *stream.value().endpoint,
                    stream.value().options.send_timeout_us
                );
            }
            return result ? publish(kernel, access, result.value()) : result.status();
        }();
        // Publication happens above while the original OFD is still held.
        // Consume capture authority before the only fallible final release.
        access.reset();
        const auto accept_retired = prepared_accept_ ? prepared_accept_->retire() : Status{};
        prepared_accept_.reset();
        const auto released = original.release();
        if (!accept_retired)
        {
            started = false;
            return accept_retired;
        }
        if (!released)
        {
            started = false;
            return released;
        }
        if (operation && local_transfer_ && !thread.syscall_pending && !kernel.native_tcp().pending_closes())
        {
            const auto next = kernel.native_tcp().endpoints().next_deadline();
            if (next == ~u64{0} || (previous_deadline && next >= previous_deadline && next > kernel.native_tcp().now()))
            {
                net_service.settled();
                if (local)
                {
                    *local = true;
                }
            }
        }
        return operation;
    }

private:
    using Socketcall = TcpSocketcall<lu::configured_native_profile()>;

    // The descriptor argument: a register, or the first word of a legacy
    // socketcall's argument array.
    static Result<u64> first_argument(const hw::UserFrame& frame, Access& access)
    {
        if (!access.linux_personality())
        {
            return hw::syscall(frame).arguments[0];
        }
        using Codec = lu::Codec<lu::configured_native_profile()>;
        const auto snapshot = lu::NativeBridge<lu::configured_native_profile()>::snapshot(frame);
        if (const auto route = Socketcall::route(snapshot); route.call != Call::none)
        {
            if (auto status = Socketcall::interval(route); !status)
            {
                return status;
            }
            std::array<std::byte, 4> head{};
            if (auto status = access.read(route.array, head); !status)
            {
                return status;
            }
            return Socketcall::word(head);
        }
        return snapshot.integer[Codec::profile.argument_registers[0]] & Codec::word_mask;
    }

    static usize argument_count(Call call)
    {
        if (call == Call::getsockopt || call == Call::setsockopt)
        {
            return 5;
        }
        if (call == Call::sendto || call == Call::recvfrom)
        {
            return 6;
        }
        if (call == Call::accept4)
        {
            return 4;
        }
        if (call == Call::listen || call == Call::shutdown)
        {
            return 2;
        }
        return 3;
    }

    static Result<Request> decode(const hw::UserFrame& frame, Access& access)
    {
        if (!access.live())
        {
            return Status::denied("TCP decode lost captured image");
        }
        Request request{access.operation(), access.linux_personality(), {}};
        if (!request.linux)
        {
            const auto copied = hw::syscall(frame);
            if (copied.number != access.raw_syscall())
            {
                return Status::denied("native TCP syscall changed after capture");
            }
            for (usize at = 0; at < request.arguments.size(); ++at)
            {
                request.arguments[at] = copied.arguments[at];
            }
            if (request.operation == Call::accept)
            {
                request.arguments[3] = 0;
            }
            return request;
        }
        using Codec = lu::Codec<lu::configured_native_profile()>;
        const auto snapshot = lu::NativeBridge<lu::configured_native_profile()>::snapshot(frame);
        const u64 sp = static_cast<u64>(frame.sp) & Codec::word_mask;
        const u64 number = snapshot.integer[Codec::profile.number_register];
        // A legacy socketcall: every argument comes from the copied array.
        if (const auto socketcall = Socketcall::route(snapshot); socketcall.call != Call::none)
        {
            if (number != access.raw_syscall() || socketcall.call != request.operation)
            {
                return Status::denied("Linux TCP socketcall changed after capture");
            }
            if (auto status = Socketcall::interval(socketcall); !status)
            {
                return status;
            }
            std::array<std::byte, 24> words{};
            const auto copied = std::span{words}.first(socketcall.bytes());
            if (auto status = access.read(socketcall.array, copied); !status)
            {
                return status;
            }
            auto arguments = Socketcall::arguments(socketcall, copied);
            if (!arguments || !access.live())
            {
                return arguments ? Status::denied("TCP copied argument authority expired") : arguments.status();
            }
            request.arguments = arguments.value();
            return request;
        }
        const auto route = AcceptCall::route(snapshot);
        if (number != access.raw_syscall() || route.socketcall || route.operation != request.operation)
        {
            return Status::denied("Linux TCP operation changed after capture");
        }
        const usize count = argument_count(request.operation);
        std::array<u8, 24> stack{};
        if constexpr (lu::configured_native_profile() == lu::Profile::mips)
        {
            if (count > 4)
            {
                const usize size = (count - 4) * 4;
                if (sp > Codec::word_mask - 16 || size - 1 > Codec::word_mask - (sp + 16))
                {
                    return Status::fault("TCP O32 stack argument interval wraps");
                }
                if (auto status = access.read(sp + 16, {reinterpret_cast<std::byte*>(stack.data() + 16), size});
                    !status)
                {
                    return status;
                }
            }
        }
        auto decoded = Codec::decode_call(snapshot, count, stack);
        if (!decoded || !access.live())
        {
            return decoded ? Status::denied("TCP copied argument authority expired") : decoded.status();
        }
        request.arguments = decoded.value().arguments;
        return request;
    }

    static u32 mapped_error(const Access& access, Status status)
    {
        if (access.linux_personality())
        {
            return net::LinuxTcpStreamAdapter<lu::configured_native_profile()>::error_number(status.code());
        }
        if (status.code() == StatusCode::unsupported)
        {
            return 95;
        }
        return static_cast<u32>(syscall::ErrnoMapper::errno_for(status));
    }

    static u32 error(const Request& request, lu::UdpErrno code, u32 native)
    {
        return request.linux ? *Constants::errno_number(code) : native;
    }

    static u32 tcp_error(
        const Request& request,
        const std::array<u32, static_cast<usize>(lu::Profile::count)>& values,
        u32 native
    )
    {
        return request.linux ? values[profile] : native;
    }

    static Result<lu::Return> translated(Access& access, Result<usize> result)
    {
        if (result)
        {
            return lu::Return{result.value(), 0};
        }
        return lu::Return{0, mapped_error(access, result.status())};
    }

    // The record a TCP name call reports: the profile's sockaddr_in or
    // sockaddr_in6, or the native ok_sockaddr_in or ok_sockaddr_in6.
    static Result<lu::SocketName> socket_name(const Request& request, const net::tcp::Endpoint& endpoint)
    {
        if (request.linux)
        {
            return lu::encode_socket_name<lu::configured_native_profile()>(endpoint.address, endpoint.port);
        }
        lu::SocketName name{};
        const std::array<u8, 2> port{static_cast<u8>(endpoint.port >> 8), static_cast<u8>(endpoint.port)};
        if (endpoint.address.v4())
        {
            ok_sockaddr_in record{};
            record.family = OK_AF_INET;
            record.port_be[0] = port[0];
            record.port_be[1] = port[1];
            for (usize i = 0; i < 4; ++i)
            {
                record.address[i] = endpoint.address[i];
            }
            const auto bytes = std::bit_cast<std::array<u8, sizeof(record)>>(record);
            for (usize i = 0; i < bytes.size(); ++i)
            {
                name.bytes[i] = bytes[i];
            }
            name.size = bytes.size();
            return name;
        }
        ok_sockaddr_in6 record{};
        record.family = OK_AF_INET6;
        record.port_be[0] = port[0];
        record.port_be[1] = port[1];
        for (usize i = 0; i < 16; ++i)
        {
            record.address[i] = endpoint.address[i];
        }
        record.scope_id = net::wire::link_local(endpoint.address.ipv6()) ? 1 : 0;
        const auto bytes = std::bit_cast<std::array<u8, sizeof(record)>>(record);
        for (usize i = 0; i < bytes.size(); ++i)
        {
            name.bytes[i] = bytes[i];
        }
        name.size = bytes.size();
        return name;
    }

    // The source address the interface selects for a peer.
    static Result<net::IpAddress> connect_source(Kernel& kernel, const net::IpAddress& peer)
    {
        if (peer.loopback())
        {
            return peer.v6() ? peer : net::IpAddress{127, 0, 0, 1};
        }
        if (peer.v4())
        {
            auto source = kernel.network_interface().source(peer.ipv4());
            if (!source)
            {
                return source.status();
            }
            return net::IpAddress{source.value()};
        }
        auto source = kernel.network_interface().source(peer.ipv6());
        if (!source)
        {
            return source.status();
        }
        return net::IpAddress{source.value()};
    }

    // Once an endpoint owns the port, release_autobind leaves it in place.
    struct PendingBind
    {
        net::NativeTcpStreamService& service;
        net::TcpStreamHandle handle;

        ~PendingBind()
        {
            service.release_autobind(handle);
        }
    };

    // Binds the next free port of the ephemeral range 49152-65535.
    static Result<net::tcp::Endpoint> autobind(
        net::NativeTcpStreamService& service,
        net::TcpStreamHandle handle,
        net::IpAddress address,
        bool automatic = true,
        u16 avoid = 0
    )
    {
        for (u32 attempt = 0; attempt < 16384; ++attempt)
        {
            const u16 port = next_ephemeral_;
            next_ephemeral_ = port == 65535 ? u16{49152} : static_cast<u16>(port + 1);
            if (port == avoid)
            {
                continue;
            }
            const net::tcp::Endpoint local{address, port};
            const auto status = service.bind(handle, local, automatic, true);
            if (status)
            {
                return local;
            }
            if (status.code() != StatusCode::already_exists)
            {
                return status;
            }
        }
        return Status::no_space("no free ephemeral TCP port");
    }

    static inline constinit u16 next_ephemeral_ = 49152;

public:
    static i64 complete_connect(Kernel& kernel, const PollWait& wait, bool ready, bool linux)
    {
        const net::ServiceScope net;
        auto& service = kernel.native_tcp();
        const auto* description = kernel.scheduler().open_description(wait.descriptions[0]);
        if (!description)
        {
            return -9;
        }
        const auto handle = description->native_tcp_handle;
        auto stream = service.snapshot(handle);
        const Request request{Call::connect, linux};
        if (!stream || stream.value().endpoint != wait.tcp_endpoint)
        {
            return -static_cast<i64>(tcp_error(request, lu::tcp_errno_econnaborted, 103));
        }
        if (!ready)
        {
            return -static_cast<i64>(tcp_error(request, lu::tcp_errno_einprogress, 115));
        }
        auto protocol = service.endpoints().state(wait.tcp_endpoint);
        if (!protocol || protocol.value().terminal)
        {
            return -5;
        }
        const auto state = protocol.value().transport.state;
        if (state != net::tcp::State::closed && state != net::tcp::State::time_wait)
        {
            if (stream.value().state == net::TcpSocketState::connecting && !service.mark_connected(handle))
            {
                return -5;
            }
            return 0;
        }
        auto taken = service.take_error(handle);
        if (!taken || !service.disconnect(handle))
        {
            return -5;
        }
        const auto failure = tcp_failure_errno(request, taken.value());
        return -static_cast<i64>(failure ? failure : tcp_error(request, lu::tcp_errno_econnaborted, 103));
    }

private:
    // The errno a failed connection reports (Linux tcp_v4_err, tcp_reset,
    // tcp_write_err); `none` is 0.
    static u32 tcp_failure_errno(const Request& request, net::tcp::Failure failure)
    {
        using F = net::tcp::Failure;
        switch (failure)
        {
            case F::none:
                return 0;
            case F::refused:
                return tcp_error(request, lu::tcp_errno_econnrefused, 111);
            case F::host_unreachable:
                return tcp_error(request, lu::tcp_errno_ehostunreach, 113);
            case F::network_unreachable:
                return tcp_error(request, lu::tcp_errno_enetunreach, 101);
            case F::prohibited:
                return tcp_error(request, lu::tcp_errno_eacces, 13);
            case F::protocol:
                return tcp_error(request, lu::tcp_errno_eproto, 71);
            case F::timed_out:
                return tcp_error(request, lu::tcp_errno_etimedout, 110);
            case F::reset:
                return tcp_error(request, lu::tcp_errno_econnreset, 104);
            case F::aborted:
                break;
        }
        return tcp_error(request, lu::tcp_errno_econnaborted, 103);
    }

    // Linux order (__sys_getsockname, move_addr_to_user): the name is taken
    // first, then the length is read; a negative length is EINVAL, at most
    // the length is copied and the full size is reported.
    static Result<usize> copy_socket_name(
        Access& access,
        const Request& request,
        const lu::SocketName& name,
        u32& semantic
    )
    {
        std::array<std::byte, 4> length_bytes{};
        if (auto status = access.read(request.arguments[2], length_bytes); !status)
        {
            return status;
        }
        std::array<u8, 4> raw{};
        for (usize i = 0; i < raw.size(); ++i)
        {
            raw[i] = std::to_integer<u8>(length_bytes[i]);
        }
        i32 length{};
        if (request.linux)
        {
            auto decoded = lu::UdpWire<lu::configured_native_profile()>::decode_socklen(raw);
            if (!decoded)
            {
                return decoded.status();
            }
            length = decoded.value();
        }
        else
        {
            length = std::bit_cast<i32>(std::bit_cast<u32>(raw));
        }
        if (length < 0)
        {
            semantic = error(request, lu::UdpErrno::e_inval, 22);
            return Status::fault();
        }
        const usize copied = static_cast<usize>(length) < name.size ? static_cast<usize>(length) : name.size;
        std::array<std::byte, 28> record{};
        for (usize i = 0; i < copied; ++i)
        {
            record[i] = std::byte{name.bytes[i]};
        }
        if (copied)
        {
            if (auto status = access.write(request.arguments[1], std::span{record}.first(copied)); !status)
            {
                return status;
            }
        }
        if (request.linux)
        {
            if (auto status =
                    lu::UdpWire<lu::configured_native_profile()>::encode_socklen(raw, static_cast<u32>(name.size));
                !status)
            {
                return status;
            }
        }
        else
        {
            raw = std::bit_cast<std::array<u8, 4>>(static_cast<u32>(name.size));
        }
        for (usize i = 0; i < raw.size(); ++i)
        {
            length_bytes[i] = std::byte{raw[i]};
        }
        if (auto status = access.write(request.arguments[2], length_bytes); !status)
        {
            return status;
        }
        return usize{0};
    }

    // An integer socket option (sk_getsockopt): the length is read first and a
    // negative one is EINVAL, before the value is taken (SO_ERROR consumes
    // the pending error only once the length is known to be valid).
    static Result<i32> socket_option_length(Access& access, const Request& request, u32& semantic)
    {
        std::array<std::byte, 4> length_bytes{};
        if (auto status = access.read(request.arguments[4], length_bytes); !status)
        {
            return status;
        }
        std::array<u8, 4> raw{};
        for (usize i = 0; i < raw.size(); ++i)
        {
            raw[i] = std::to_integer<u8>(length_bytes[i]);
        }
        i32 length{};
        if (request.linux)
        {
            auto decoded = lu::UdpWire<lu::configured_native_profile()>::decode_socklen(raw);
            if (!decoded)
            {
                return decoded.status();
            }
            length = decoded.value();
        }
        else
        {
            length = std::bit_cast<i32>(std::bit_cast<u32>(raw));
        }
        if (length < 0)
        {
            semantic = error(request, lu::UdpErrno::e_inval, 22);
            return Status::fault();
        }
        return length;
    }

    // Then at most four bytes of the value are copied in the profile's byte
    // order and the copied size is written back.
    static Result<usize> copy_socket_option(Access& access, const Request& request, i32 length, u32 value)
    {
        const usize copied = static_cast<usize>(length) < 4 ? static_cast<usize>(length) : 4;
        std::array<u8, 4> encoded{}, raw{};
        if (request.linux)
        {
            if (auto status = lu::UdpWire<lu::configured_native_profile()>::encode_socklen(encoded, value); !status)
            {
                return status;
            }
        }
        else
        {
            encoded = std::bit_cast<std::array<u8, 4>>(value);
        }
        std::array<std::byte, 4> bytes{};
        for (usize i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = std::byte{encoded[i]};
        }
        if (copied)
        {
            if (auto status = access.write(request.arguments[3], std::span{bytes}.first(copied)); !status)
            {
                return status;
            }
        }
        if (request.linux)
        {
            if (auto status =
                    lu::UdpWire<lu::configured_native_profile()>::encode_socklen(raw, static_cast<u32>(copied));
                !status)
            {
                return status;
            }
        }
        else
        {
            raw = std::bit_cast<std::array<u8, 4>>(static_cast<u32>(copied));
        }
        std::array<std::byte, 4> length_bytes{};
        for (usize i = 0; i < raw.size(); ++i)
        {
            length_bytes[i] = std::byte{raw[i]};
        }
        if (auto status = access.write(request.arguments[4], length_bytes); !status)
        {
            return status;
        }
        return usize{0};
    }
    // Socket option names. SOL_SOCKET and the protocol's own level read the
    // length first (sk_getsockopt, do_tcp_getsockopt, udp_lib_getsockopt), as
    // does SOL_IP (do_ip_getsockopt) and SOL_IPV6 on an IPv6 socket; there an
    // unknown option is ENOPROTOOPT. Any other level is EOPNOTSUPP on IPv4
    // (do_ip_getsockopt) and ENOPROTOOPT on IPv6 (ipv6_getsockopt).
    // SO_BROADCAST and SO_BINDTODEVICE are Linux options.
    enum class SocketOption : u8
    {
        none,
        type,
        error,
        reuse_address,
        reuse_port,
        oob_inline,
        packet_info,
        v6_only,
        keep_alive,
        send_buffer,
        receive_buffer,
        accept_connection,
        protocol,
        domain,
        no_delay,
        cork,
        keep_idle,
        keep_interval,
        keep_count,
        quick_ack,
        user_timeout,
        tcp_info,
        broadcast,
        bind_device
    };
    enum class OptionLevel : u8
    {
        known,
        foreign
    };

    struct OptionName
    {
        OptionLevel level{OptionLevel::foreign};
        SocketOption option{SocketOption::none};
    };

    static constexpr u32 sol_ip = 0, sol_ipv6 = 41;

    template <lu::Profile Selected = lu::configured_native_profile()>
    static OptionName option_name(const Request& request, u32 protocol, net::Family family)
    {
        constexpr usize profile = static_cast<usize>(Selected);
        const u32 level = static_cast<u32>(request.arguments[1]), option = static_cast<u32>(request.arguments[2]);
        const auto value = [&](const std::array<u32, static_cast<usize>(lu::Profile::count)>& linux_values, u32 native)
        { return request.linux ? linux_values[profile] : native; };
        if (level == value(lu::tcp_sol_socket, OK_SOL_SOCKET))
        {
            if (request.linux && option == (lu::tcp_sol_socket[profile] == 65535 ? 0x200u : 15u))
            {
                return {OptionLevel::known, SocketOption::reuse_port};
            }
            const std::array<std::pair<u32, SocketOption>, 9> names{
                {{value(lu::tcp_so_type, OK_SO_TYPE), SocketOption::type},
                 {value(lu::tcp_so_error, OK_SO_ERROR), SocketOption::error},
                 {value(lu::tcp_so_reuseaddr, OK_SO_REUSEADDR), SocketOption::reuse_address},
                 {value(lu::tcp_so_keepalive, OK_SO_KEEPALIVE), SocketOption::keep_alive},
                 {value(lu::tcp_so_sndbuf, OK_SO_SNDBUF), SocketOption::send_buffer},
                 {value(lu::tcp_so_rcvbuf, OK_SO_RCVBUF), SocketOption::receive_buffer},
                 {value(lu::tcp_so_acceptconn, OK_SO_ACCEPTCONN), SocketOption::accept_connection},
                 {value(lu::tcp_so_protocol, OK_SO_PROTOCOL), SocketOption::protocol},
                 {value(lu::tcp_so_domain, OK_SO_DOMAIN), SocketOption::domain}}
            };
            for (const auto& [number, name] : names)
            {
                if (option == number)
                {
                    return {OptionLevel::known, name};
                }
            }
            if (request.linux)
            {
                if (protocol == OK_IPPROTO_TCP && option == lu::UdpConstants<Selected>::so_oobinline)
                {
                    return {OptionLevel::known, SocketOption::oob_inline};
                }
                if (protocol == OK_IPPROTO_UDP && option == lu::tcp_so_broadcast[profile])
                {
                    return {OptionLevel::known, SocketOption::broadcast};
                }
                if (option == lu::tcp_so_bindtodevice[profile])
                {
                    return {OptionLevel::known, SocketOption::bind_device};
                }
            }
            return {OptionLevel::known, SocketOption::none};
        }
        if (request.linux && level == sol_ipv6 && family == net::Family::ipv6 && option == 26)
        {
            return {OptionLevel::known, SocketOption::v6_only};
        }
        if (request.linux && level == sol_ip && protocol == OK_IPPROTO_UDP && option == 8
            && family == net::Family::ipv4)
        {
            return {OptionLevel::known, SocketOption::packet_info};
        }
        if (level == protocol)
        {
            if (request.linux && protocol == OK_IPPROTO_TCP)
            {
                switch (option)
                {
                    case 3:
                        return {OptionLevel::known, SocketOption::cork};
                    case 4:
                        return {OptionLevel::known, SocketOption::keep_idle};
                    case 5:
                        return {OptionLevel::known, SocketOption::keep_interval};
                    case 6:
                        return {OptionLevel::known, SocketOption::keep_count};
                    case 11:
                        return {OptionLevel::known, SocketOption::tcp_info};
                    case 12:
                        return {OptionLevel::known, SocketOption::quick_ack};
                    case 18:
                        return {OptionLevel::known, SocketOption::user_timeout};
                }
            }
            return {
                OptionLevel::known,
                protocol == OK_IPPROTO_TCP && option == (request.linux ? lu::tcp_nodelay : OK_TCP_NODELAY)
                    ? SocketOption::no_delay
                    : SocketOption::none
            };
        }
        if (level == sol_ip || (family == net::Family::ipv6 && level == sol_ipv6))
        {
            return {OptionLevel::known, SocketOption::none};
        }
        return {};
    }

#ifdef OK_SYSCALL_ORIGIN_MODEL
public:
    template <lu::Profile Selected>
    static bool supports(u32 protocol, u32 level, u32 option)
    {
        return option_name<Selected>({.linux = true, .arguments = {0, level, option}}, protocol, net::Family::ipv4)
                   .option
               != SocketOption::none;
    }

private:
#endif
    static u32 enoprotoopt(const Request& request)
    {
        return tcp_error(request, lu::tcp_errno_enoprotoopt, OK_ENOPROTOOPT);
    }

    // getsockopt of an integer option; `value` yields the option's value.
    template <class Value>
    static Result<usize> get_option(
        Access& access,
        const Request& request,
        u32 protocol,
        net::Family family,
        u32& semantic,
        Value&& value
    )
    {
        const auto name = option_name(request, protocol, family);
        if (name.level == OptionLevel::foreign)
        {
            semantic =
                family == net::Family::ipv6 ? enoprotoopt(request) : error(request, lu::UdpErrno::e_opnotsupp, 95);
            return Status::fault();
        }
        auto length = socket_option_length(access, request, semantic);
        if (!length)
        {
            return length.status();
        }
        if (name.option == SocketOption::none)
        {
            semantic = enoprotoopt(request);
            return Status::fault();
        }
        auto selected = value(name.option);
        if (!selected)
        {
            return selected.status();
        }
        return copy_socket_option(access, request, length.value(), selected.value());
    }

    static Result<usize> get_timeout(
        Access& access,
        const Request& request,
        usize size,
        u64 micros,
        u32& semantic_error
    )
    {
        std::array<std::byte, 16> bytes{};
        Timeout::encode(std::span{bytes}.first(size), micros);
        return option_bytes(access, request, std::span{bytes}.first(size), semantic_error);
    }

    static Result<usize> option_bytes(
        Access& access,
        const Request& request,
        std::span<const std::byte> bytes,
        u32& semantic_error
    )
    {
        const auto& a = request.arguments;
        const usize size = bytes.size();
        auto length = socket_option_length(access, request, semantic_error);
        if (!length)
        {
            return length.status();
        }
        const auto copied = static_cast<usize>(length.value()) < size ? static_cast<usize>(length.value()) : size;
        if (copied)
        {
            if (auto status = access.write(a[3], std::span{bytes}.first(copied)); !status)
            {
                return status;
            }
        }
        std::array<u8, 4> raw{};
        if (auto status = lu::UdpWire<lu::configured_native_profile()>::encode_socklen(raw, static_cast<u32>(copied));
            !status)
        {
            return status;
        }
        if (auto status = access.write(a[4], std::as_bytes(std::span{raw})); !status)
        {
            return status;
        }
        return usize{0};
    }

    static Result<u64> read_timeout(Access& access, const Request& request, usize size, u32& semantic_error)
    {
        const auto& a = request.arguments;
        if (static_cast<i32>(a[4]) < static_cast<i32>(size))
        {
            return Status::invalid_argument("TCP timeout length");
        }
        std::array<std::byte, 16> bytes{};
        auto view = std::span{bytes}.first(size);
        if (auto status = access.read(a[3], view); !status)
        {
            return status;
        }
        auto micros = Timeout::decode(view);
        if (!micros)
        {
            semantic_error = 33; // EDOM
            return micros.status();
        }

        return micros;
    }

    // getsockopt on a UDP socket: SO_ERROR takes a pending ICMP refusal
    // (reported once, like a receive or send would), SO_TYPE is SOCK_DGRAM.
    // The buffers are the fixed receive queue and one datagram; the flags
    // read what setsockopt stored. SO_BINDTODEVICE is sock_getbindtodevice:
    // an unbound socket reports length 0, a bound one needs IFNAMSIZ bytes.
    static Result<lu::Return> udp_option(Kernel& kernel, Access& access, const Request& request, u32 udp)
    {
        u32 semantic{};
        auto result = [&]() -> Result<usize>
        {
            auto family = kernel.native_udp().family(udp);
            if (!family)
            {
                return family.status();
            }
            auto stored = kernel.native_udp().options(udp);
            if (!stored)
            {
                return stored.status();
            }
            const auto& a = request.arguments;
            if (const auto size = request.linux && Timeout::receive(a[2]) ? Timeout::size(a[1], a[2]) : 0)
            {
                return get_timeout(access, request, size, stored.value().receive_timeout_us, semantic);
            }
            if (request.linux && IpOptions::known(a[1], a[2], family.value(), false))
            {
                auto length = socket_option_length(access, request, semantic);
                if (!length)
                {
                    return length.status();
                }
                usize size = std::min<usize>(length.value(), 4);
                std::array<u8, 4> bytes{};
                semantic =
                    IpOptions::get(kernel.native_udp(), udp, stored.value(), a[1] == sol_ipv6, a[2], bytes, size);
                if (semantic)
                {
                    return Status::fault();
                }
                if (size)
                {
                    if (auto status = access.write(a[3], std::as_bytes(std::span{bytes}.first(size))); !status)
                    {
                        return status;
                    }
                }
                IpOptions::L::store(bytes, 0, 4, size);
                if (auto status = access.write(a[4], std::as_bytes(std::span{bytes})); !status)
                {
                    return status;
                }
                return usize{0};
            }
            const auto name = option_name(request, OK_IPPROTO_UDP, family.value());
            if (name.level == OptionLevel::known && name.option == SocketOption::bind_device)
            {
                auto length = socket_option_length(access, request, semantic);
                if (!length)
                {
                    return length.status();
                }
                return copy_bound_device(
                    access,
                    request,
                    length.value(),
                    stored.value().bound_device,
                    stored.value().loop_device,
                    semantic
                );
            }
            return get_option(
                access,
                request,
                OK_IPPROTO_UDP,
                family.value(),
                semantic,
                [&](SocketOption option) -> Result<u32>
                {
                    using Udp = std::remove_cvref_t<decltype(kernel.native_udp())>;
                    switch (option)
                    {
                        case SocketOption::v6_only:
                            return u32{stored.value().v6_only};
                        case SocketOption::packet_info:
                            return u32{stored.value().packet_info};
                        case SocketOption::reuse_port:
                            return u32{stored.value().reuse_port};
                        case SocketOption::broadcast:
                            return u32{stored.value().broadcast};
                        case SocketOption::reuse_address:
                            return u32{stored.value().reuse_address};
                        case SocketOption::keep_alive:
                            return u32{stored.value().keep_alive};
                        case SocketOption::type:
                            return request.linux ? Constants::sock_dgram : OK_SOCK_DGRAM;
                        case SocketOption::error:
                        {
                            const auto taken = kernel.native_udp().take_error(udp);
                            if (taken.code() == StatusCode::connection_refused)
                            {
                                return tcp_error(request, lu::tcp_errno_econnrefused, 111);
                            }
                            if (!taken)
                            {
                                return taken;
                            }
                            return u32{0};
                        }
                        case SocketOption::send_buffer:
                            return static_cast<u32>(Udp::datagram_capacity);
                        case SocketOption::receive_buffer:
                            return static_cast<u32>(Udp::burst_capacity * Udp::datagram_capacity);
                        case SocketOption::protocol:
                            return OK_IPPROTO_UDP;
                        case SocketOption::domain:
                            return family.value() == net::Family::ipv6 ? OK_AF_INET6 : OK_AF_INET;
                        default:
                            return u32{0};
                    }
                }
            );
        }();
        if (!access.live())
        {
            return Status::denied("UDP option lost captured image before publication");
        }
        return semantic ? Result<lu::Return>{lu::Return{0, semantic}} : translated(access, result);
    }

    template <class Options>
    static Status read_device(Access& access, const Request& request, Options& stored, bool privileged, u32& semantic)
    {
        const auto length = static_cast<i32>(static_cast<u32>(request.arguments[4]));
        if (length < 0)
        {
            return Status::invalid_argument("negative interface name length");
        }
        constexpr auto device = net::EthernetInterface::name;
        std::array<std::byte, 16> bytes{};
        const usize count = length > 15 ? 15 : static_cast<usize>(length);
        if (count)
        {
            if (auto status = access.read(request.arguments[3], std::span{bytes}.first(count)); !status)
            {
                return status;
            }
        }
        bool bind = bytes[0] != std::byte{};
        stored.loop_device = bytes[0] == std::byte{'l'} && bytes[1] == std::byte{'o'} && bytes[2] == std::byte{};
        if (bind)
        {
            usize size = 0;
            while (size < count && bytes[size] != std::byte{})
            {
                ++size;
            }
            bool same = size == device.size();
            for (usize i = 0; same && i < size; ++i)
            {
                same = static_cast<char>(bytes[i]) == device[i];
            }
            // ENODEV and EPERM are 19 and 1 on every profile, MIPS included.
            if (!same && !stored.loop_device)
            {
                semantic = 19;
                return Status::fault();
            }
        }
        if (stored.bound_device && !privileged)
        {
            semantic = 1;
            return Status::fault();
        }
        stored.bound_device = bind;
        return {};
    }

    static Result<usize> copy_bound_device(
        Access& access,
        const Request& request,
        i32 length,
        bool bound,
        bool loop,
        u32& semantic
    )
    {
        constexpr auto name = net::EthernetInterface::name;
        std::array<std::byte, name.size() + 1> bytes{};
        for (usize i = 0; i < name.size(); ++i)
        {
            bytes[i] = static_cast<std::byte>(name[i]);
        }
        usize size = 0;
        if (bound)
        {
            if (length < 16)
            {
                semantic = error(request, lu::UdpErrno::e_inval, 22);
                return Status::fault();
            }
            if (loop)
            {
                bytes[0] = std::byte{'l'};
                bytes[1] = std::byte{'o'};
                bytes[2] = {};
            }
            size = loop ? 3 : bytes.size();
            if (auto status = access.write(request.arguments[3], std::span{bytes}.first(size)); !status)
            {
                return status;
            }
        }
        std::array<u8, 4> raw{};
        if (request.linux)
        {
            if (auto status = lu::UdpWire<lu::configured_native_profile()>::encode_socklen(raw, static_cast<u32>(size));
                !status)
            {
                return status;
            }
        }
        else
        {
            raw = std::bit_cast<std::array<u8, 4>>(static_cast<u32>(size));
        }
        std::array<std::byte, 4> length_bytes{};
        for (usize i = 0; i < raw.size(); ++i)
        {
            length_bytes[i] = std::byte{raw[i]};
        }
        if (auto status = access.write(request.arguments[4], length_bytes); !status)
        {
            return status;
        }
        return usize{0};
    }

    // setsockopt on a UDP socket. A negative length is EINVAL first
    // (__sys_setsockopt). SOL_SOCKET is sk_setsockopt: SO_BINDTODEVICE copies
    // at most IFNAMSIZ - 1 name bytes ("" or a zero length unbinds, another
    // name than the interface's is ENODEV, rebinding without euid 0 is
    // EPERM). SO_RCVTIMEO takes a timeval. Other options need an int, then
    // SO_BROADCAST, SO_REUSEADDR and SO_KEEPALIVE are stored, SO_SNDBUF and
    // SO_RCVBUF accepted for the fixed queue, and the rest ENOPROTOOPT.
    // SOL_UDP reads the int too (udp_lib_setsockopt) and names nothing;
    // other levels are ENOPROTOOPT without reading (ip_setsockopt,
    // ipv6_setsockopt).
    static Result<lu::Return> udp_set_option(
        Kernel& kernel,
        Access& access,
        const Request& request,
        u32 udp,
        bool privileged
    )
    {
        u32 semantic{};
        auto result = [&]() -> Result<usize>
        {
            auto family = kernel.native_udp().family(udp);
            if (!family)
            {
                return family.status();
            }
            auto options = kernel.native_udp().options(udp);
            if (!options)
            {
                return options.status();
            }
            const i32 length = static_cast<i32>(static_cast<u32>(request.arguments[4]));
            if (length < 0)
            {
                semantic = error(request, lu::UdpErrno::e_inval, 22);
                return Status::fault();
            }
            const u32 level = static_cast<u32>(request.arguments[1]);
            const auto option = static_cast<u32>(request.arguments[2]);
            if (const auto size = request.linux && Timeout::receive(option) ? Timeout::size(level, option) : 0)
            {
                auto micros = read_timeout(access, request, size, semantic);
                if (!micros)
                {
                    return micros.status();
                }
                options.value().receive_timeout_us = micros.value();
                if (auto status = kernel.native_udp().set_options(udp, options.value()); !status)
                {
                    return status;
                }
                return usize{0};
            }
            if (request.linux && IpOptions::known(level, option, family.value(), true))
            {
                const auto count = IpOptions::input_size(level == sol_ipv6, option, length);
                if (count > static_cast<usize>(length))
                {
                    return Status::invalid_argument("short IP option");
                }
                std::array<u8, 264> bytes{};
                auto input = std::span{bytes}.first(count);
                if (auto status = access.read(request.arguments[3], std::as_writable_bytes(input)); !status)
                {
                    return status;
                }
                semantic = IpOptions::set(kernel.native_udp(), udp, options.value(), level == sol_ipv6, option, input);
                return usize{0};
            }
            const auto name = option_name(request, OK_IPPROTO_UDP, family.value());
            const bool socket_level = level == (request.linux ? lu::tcp_sol_socket[profile] : OK_SOL_SOCKET);
            if (!socket_level && name.option != SocketOption::packet_info && name.option != SocketOption::v6_only
                && level != (request.linux ? lu::tcp_sol_udp : OK_IPPROTO_UDP))
            {
                semantic = enoprotoopt(request);
                return Status::fault();
            }
            auto stored = options.value();
            if (socket_level && name.option == SocketOption::bind_device)
            {
                if (auto status = read_device(access, request, stored, privileged, semantic); !status)
                {
                    return status;
                }
                if (auto status = kernel.native_udp().set_options(udp, stored); !status)
                {
                    return status;
                }
                return usize{0};
            }
            if (length < 4)
            {
                semantic = error(request, lu::UdpErrno::e_inval, 22);
                return Status::fault();
            }
            std::array<std::byte, 4> bytes{};
            if (auto status = access.read(request.arguments[3], bytes); !status)
            {
                return status;
            }
            std::array<u8, 4> raw{};
            for (usize i = 0; i < raw.size(); ++i)
            {
                raw[i] = std::to_integer<u8>(bytes[i]);
            }
            i32 value{};
            if (request.linux)
            {
                auto decoded = lu::UdpWire<lu::configured_native_profile()>::decode_socklen(raw);
                if (!decoded)
                {
                    return decoded.status();
                }
                value = decoded.value();
            }
            else
            {
                value = std::bit_cast<i32>(raw);
            }
            if (!socket_level && name.option != SocketOption::packet_info && name.option != SocketOption::v6_only)
            {
                semantic = enoprotoopt(request);
                return Status::fault();
            }
            switch (name.option)
            {
                case SocketOption::v6_only:
                    stored.v6_only = value != 0;
                    break;
                case SocketOption::packet_info:
                    stored.packet_info = value != 0;
                    break;
                case SocketOption::reuse_port:
                    stored.reuse_port = value != 0;
                    break;
                case SocketOption::broadcast:
                    stored.broadcast = value != 0;
                    break;
                case SocketOption::reuse_address:
                    stored.reuse_address = value != 0;
                    break;
                case SocketOption::keep_alive:
                    stored.keep_alive = value != 0;
                    break;
                case SocketOption::send_buffer:
                case SocketOption::receive_buffer:
                    return usize{0};
                default:
                    semantic = enoprotoopt(request);
                    return Status::fault();
            }
            if (auto status = kernel.native_udp().set_options(udp, stored); !status)
            {
                return status;
            }
            return usize{0};
        }();
        if (!access.live())
        {
            return Status::denied("UDP option lost captured image before publication");
        }
        return semantic ? Result<lu::Return>{lu::Return{0, semantic}} : translated(access, result);
    }

    // V6-only rejects a mapped address with a call-specific errno.
    static Result<net::tcp::Endpoint> address(
        Access& access,
        const Request& request,
        net::Family family,
        u32 mapped,
        u32& semantic,
        bool v6_only
    )
    {
        const i32 length = static_cast<i32>(static_cast<u32>(request.arguments[2]));
        if (family == net::Family::ipv6)
        {
            if (length < 24 || length > 128 || (!request.linux && length != 28))
            {
                return Status::invalid_argument("TCP sockaddr_in6 length is outside this profile");
            }
            std::array<std::byte, 128> bytes{};
            if (auto status = access.read(request.arguments[1], std::span{bytes}.first(static_cast<usize>(length)));
                !status)
            {
                return status;
            }
            std::array<u8, 128> copied{};
            for (usize at = 0; at < static_cast<usize>(length); ++at)
            {
                copied[at] = std::to_integer<u8>(bytes[at]);
            }
            auto endpoint = lu::UdpWire<lu::configured_native_profile()>::decode_ipv6_address(
                std::span{copied}.first(static_cast<usize>(length))
            );
            if (!endpoint)
            {
                return endpoint.status();
            }
            if (endpoint.value().family != Constants::af_inet6)
            {
                semantic = error(request, lu::UdpErrno::e_afnosupport, 97);
            }
            else if (v6_only && net::wire::ipv4_mapped(endpoint.value().address))
            {
                semantic = mapped;
            }
            if (semantic)
            {
                return Status::fault();
            }
            return net::tcp::Endpoint{net::IpAddress{endpoint.value().address}.unmapped(), endpoint.value().port};
        }
        if (length < 16 || length > 128 || (!request.linux && length != 16))
        {
            return Status::invalid_argument("TCP sockaddr length is outside this profile");
        }
        std::array<std::byte, 128> bytes{};
        if (auto status = access.read(request.arguments[1], std::span{bytes}.first(static_cast<usize>(length)));
            !status)
        {
            return status;
        }
        std::array<u8, 128> copied{};
        for (usize at = 0; at < static_cast<usize>(length); ++at)
        {
            copied[at] = std::to_integer<u8>(bytes[at]);
        }
        auto endpoint = lu::UdpWire<lu::configured_native_profile()>::decode_address(
            std::span{copied}.first(static_cast<usize>(length))
        );
        if (!endpoint)
        {
            return endpoint.status();
        }
        if (endpoint.value().family != 2)
        {
            return Status::unsupported("TCP sockaddr family is not IPv4");
        }
        return net::tcp::Endpoint{endpoint.value().address, endpoint.value().port};
    }

    using Message = lu::UnixMessageCodec<lu::configured_native_profile()>;

    static Status receive_output(Access& access, const Request& request, u32& semantic)
    {
        const auto& a = request.arguments;
        std::array<std::byte, 8> zero{};
        const auto four = std::span{zero}.first(4);
        if (request.operation == Call::recvmsg)
        {
            if (auto status = access.write(a[1] + Message::name_length_offset, four); !status)
            {
                return status;
            }
            if (auto status =
                    access.write(a[1] + Message::control_length_offset, std::span{zero}.first(Message::word_bytes));
                !status)
            {
                return status;
            }
            return access.write(a[1] + Message::flags_offset, four);
        }
        if (request.operation == Call::recvfrom && a[4])
        {
            // TCP reports no source. Linux checks the length after the data.
            auto copy = request;
            copy.arguments[4] = a[5];
            auto length = socket_option_length(access, copy, semantic);
            if (!length)
            {
                return length.status();
            }
            return access.write(a[5], four);
        }
        return {};
    }

public:
    struct TransferProgress
    {
        bool send{};
        usize done{}, skipped{};
        bool wait_all{}, prior_message{};
    };

    // False ends the current message. Only consume errors the caller will see.
    static Result<bool> transfer_ready(
        net::NativeTcpStreamService& service,
        net::TcpStreamHandle handle,
        const auto& t,
        const Request& request,
        TransferProgress io,
        u32& semantic
    )
    {
        if (t.error_pending && (io.send || t.receive_buffered <= io.skipped))
        {
            if (io.done)
            {
                return false;
            }
            if (io.prior_message)
            {
                return Status::would_block("TCP batch returns its completed prefix");
            }
            auto failure = service.take_error(handle);
            if (!failure)
            {
                return failure.status();
            }
            semantic = tcp_failure_errno(request, failure.value());
            return Status::fault();
        }
        using State = net::tcp::State;
        if (t.state == State::syn_sent || t.state == State::syn_received)
        {
            return Status::would_block("TCP handshake pending");
        }
        if (io.send)
        {
            if (t.write_shutdown || (t.state != State::established && t.state != State::close_wait))
            {
                semantic = tcp_error(request, lu::tcp_errno_epipe, 32);
                return Status::fault();
            }
            const auto room = t.send_capacity - t.send_buffered;
            if (!room)
            {
                return Status::would_block("TCP send buffer full");
            }
        }
        else if (t.receive_buffered <= io.skipped)
        {
            if (t.eof || t.state == State::closed || t.state == State::time_wait || (io.done && !io.wait_all)
                || (io.skipped && !t.receive_window))
            {
                return false;
            }
            return Status::would_block("TCP receive needs more bytes");
        }
        return true;
    }

private:
    Result<lu::Return> transfer(Kernel& kernel, Access& access, TcpOriginalDescription& original, TcpTransfer& io)
    {
        const auto& request = io.request;
        if (io.accepting())
        {
            return execute(kernel, access.pid(), access, original, request);
        }
        auto& service = kernel.native_tcp();
        const auto handle = original.handle();
        auto stream = service.transfer_endpoint(handle);
        if (!stream)
        {
            return translated(access, stream.status());
        }
        if (!stream.value() || stream.value()->kind != net::tcp::HandleKind::connection)
        {
            return lu::Return{
                0,
                io.send ? tcp_error(request, lu::tcp_errno_epipe, 32) : tcp_error(request, lu::tcp_errno_enotconn, 107)
            };
        }
        if (io.urgent)
        {
            // Never turn an urgent send into ordinary stream bytes.
            return lu::Return{
                0,
                io.send ? error(request, lu::UdpErrno::e_opnotsupp, 95) : error(request, lu::UdpErrno::e_inval, 22)
            };
        }
        const auto endpoint = *stream.value();
        auto pump = [&]() -> Status
        {
            auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer)
            { return kernel.native_tcp_iss(local, peer); };
            return service.endpoints().loopback(service.now(), iss);
        };
        if (auto status = pump(); !status)
        {
            return translated(access, status);
        }
        u32 semantic{};
        auto move = [&]() -> Result<usize>
        {
            while (io.index < io.count)
            {
                const auto vector = io.vectors[io.index];
                if (io.offset == vector.length)
                {
                    ++io.index;
                    io.offset = 0;
                    continue;
                }
                const auto protocol = service.endpoints().transfer_state(endpoint);
                if (!protocol)
                {
                    return protocol.status();
                }
                if (protocol.value().terminal)
                {
                    return Status::io_error("TCP endpoint retired");
                }
                const auto& t = protocol.value();
                if (io.peek_displaced(t.receive_consumed))
                {
                    break; // The copied prefix belongs to the old head.
                }
                if (io.peek && !io.done)
                {
                    io.peek_head = t.receive_consumed;
                }
                const usize skipped = io.peek ? io.done : 0;
                const auto ready =
                    transfer_ready(service, handle, t, request, {io.send, io.done, skipped, io.wait_all}, semantic);
                if (!ready)
                {
                    return ready.status();
                }
                if (!ready.value())
                {
                    break;
                }
                const auto remaining = vector.length - io.offset;
                const auto address = vector.base + io.offset;
                if (address < vector.base)
                {
                    return Status::fault("TCP payload wraps");
                }
                usize moved{};
                if (io.send)
                {
                    const auto queued = service.endpoints().transfer<true>(
                        endpoint,
                        remaining,
                        0,
                        false,
                        [&](std::span<std::byte> first, std::span<std::byte> tail) -> Status
                        {
                            if (auto status = access.read(address, first); !status)
                            {
                                return status;
                            }
                            return tail.empty() ? Status{} : access.read(address + first.size(), tail);
                        }
                    );
                    if (!queued)
                    {
                        return queued.status();
                    }
                    moved = queued.value();
                }
                else
                {
                    const auto copied = service.endpoints().transfer<false>(
                        endpoint,
                        remaining,
                        skipped,
                        io.peek,
                        [&](net::wire::Bytes first, net::wire::Bytes tail) -> Status
                        {
                            // Linux TCP MSG_TRUNC counts bytes without copying the payload.
                            if (!io.discard)
                            {
                                if (auto status = access.write(address, first); !status)
                                {
                                    return status;
                                }
                                if (!tail.empty())
                                {
                                    if (auto status = access.write(address + first.size(), tail); !status)
                                    {
                                        return status;
                                    }
                                }
                            }
                            // A fault publishing the source length must not consume data.
                            if (io.done)
                            {
                                return {};
                            }
                            const auto status = receive_output(access, request, semantic);
                            // Negative socklen is a late semantic error, not a copy fault.
                            return semantic ? Status{} : status;
                        }
                    );
                    if (!copied)
                    {
                        return copied.status();
                    }
                    moved = copied.value();
                }
                if (!moved)
                {
                    break;
                }
                io.offset += moved;
                io.done += moved;
                local_transfer_ = t.local;
                if (t.local && !io.peek)
                {
                    if (auto status = pump(); !status)
                    {
                        return status;
                    }
                }
            }
            return io.done;
        };
        auto result = move();
        // Coalesce all copy chunks and their loopback ACKs into one wake per slot.
        if (auto status = kernel.native_tcp_waits().notify_changed(); !status)
        {
            return status;
        }
        if (!access.live())
        {
            return Status::denied("TCP transfer lost its captured image");
        }
        if (!io.send && semantic && io.done)
        {
            return lu::Return{0, semantic};
        }
        if (!io.send && result && !io.done)
        {
            if (auto status = receive_output(access, request, semantic); !status)
            {
                return lu::Return{0, semantic ? semantic : mapped_error(access, status)};
            }
        }
        if (!result && result.status().code() == StatusCode::would_block)
        {
            return translated(access, result);
        }
        if (io.done)
        {
            return lu::Return{io.done, 0};
        }
        return semantic ? Result<lu::Return>{lu::Return{0, semantic}} : translated(access, result);
    }

    static Status signal_pipe(Kernel& kernel, Access& access, const TcpTransfer& io, lu::Return result)
    {
        if (io.send && io.request.linux && !io.no_signal && result.error == lu::tcp_errno_epipe[profile])
        {
            auto* process = kernel.scheduler().find(access.pid());
            if (!process || !access.live())
            {
                return Status::denied("TCP SIGPIPE lost its owner");
            }
            queue_pipe_sigpipe(kernel, *process, access.tid());
            if (!runtime_failure)
            {
                return runtime_failure;
            }
        }
        return {};
    }

    Status start_transfer(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        Access& access,
        TcpOriginalDescription& original,
        const Request& request
    )
    {
        auto& io = transfer_;
        // Only the imported prefix of the vector array belongs to this call.
        io.request = request;
        io.count = io.total = io.index = io.offset = io.done = io.peek_head = 0;
        io.send = io.peek = io.wait_all = io.dont_wait = io.no_signal = false;
        if (auto status = import_tcp_transfer<lu::configured_native_profile()>(access, io); !status)
        {
            return publish(kernel, access, {0, mapped_error(access, status)});
        }
        auto result = transfer(kernel, access, original, io);
        if (!result)
        {
            return result.status();
        }
        if (auto status = signal_pipe(kernel, access, io, result.value()); !status)
        {
            return status;
        }
        if (result.value().error == error(request, lu::UdpErrno::e_again, 11))
        {
            auto stream = kernel.native_tcp().snapshot(original.handle());
            if (!stream || !stream.value().endpoint || !access.live())
            {
                return Status::denied("TCP transfer lost its stream");
            }
            const auto& options = stream.value().options;
            const auto timeout = io.send ? options.send_timeout_us : options.receive_timeout_us;
            if (request.linux && !io.dont_wait && !(original.flags() & net::TcpStreamOperations::nonblock)
                && timeout != Timeout::immediate)
            {
                if (!access.revalidate())
                {
                    return Status::denied("TCP wait lost its captured transfer");
                }
                syscall_origins.defer_tcp(thread);
                access.reset();
                return begin_tcp_wait(
                    kernel,
                    process,
                    thread,
                    static_cast<i32>(request.arguments[0]),
                    original,
                    *stream.value().endpoint,
                    timeout,
                    &io
                );
            }
            if (io.done)
            {
                return publish(kernel, access, {io.done, 0});
            }
        }
        return publish(kernel, access, result.value());
    }

public:
    // Called with the network gate held. No child reservation survives a retry.
    std::optional<i64> resume_transfer(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        memory::ObjectHandle object,
        PollWait& wait
    )
    {
        auto& io = wait.transfer;
        if (busy_ || !syscall_origins.resume_tcp(process, thread, {object, wait.ticket, wait.tcp_endpoint}))
        {
            return -5;
        }
        auto admitted = Access::acquire(syscall_origins, process, thread);
        if (!admitted || admitted.value().operation() != io.request.operation)
        {
            return -5;
        }
        auto& access = admitted.value();
        NetworkFailure failure;
        TcpOriginalDescription original{kernel.scheduler(), kernel.native_tcp(), failure.status};
        const auto fd = wait.fds[0].fd;
        const auto selected = original.acquire(process, fd);
        if (!selected || selected.value() != TcpDescriptionKind::retained_tcp || !access.bind_original(original, fd))
        {
            return -9;
        }
        const auto stream = kernel.native_tcp().snapshot(original.handle());
        if (!stream || stream.value().endpoint != wait.tcp_endpoint)
        {
            return -static_cast<i64>(tcp_error(io.request, lu::tcp_errno_econnaborted, 103));
        }
        busy_ = true;
        auto result = transfer(kernel, access, original, io);
        busy_ = false;
        const bool valid = result && signal_pipe(kernel, access, io, result.value());
        const bool retry = valid && result.value().error == *Constants::errno_number(lu::UdpErrno::e_again);
        if (retry)
        {
            syscall_origins.defer_tcp(thread);
        }
        else if (valid)
        {
            // Keep the copied accept transaction and its original pin until publication.
            if (auto status = publish(kernel, access, result.value()); !status)
            {
                runtime_failure = status;
            }
        }
        access.reset();
        if (prepared_accept_)
        {
            const auto retired = prepared_accept_->retire();
            prepared_accept_.reset();
            if (!retired)
            {
                runtime_failure = retired;
                return -5;
            }
        }
        if (!original.release() || !valid)
        {
            return -5;
        }
        if (retry)
        {
            return std::nullopt;
        }
        return result.value().error ? -static_cast<i64>(result.value().error) : static_cast<i64>(result.value().value);
    }

private:
    Result<lu::Return> execute(
        Kernel& kernel,
        u64 pid,
        Access& access,
        TcpOriginalDescription& original,
        const Request& request
    )
    {
        const auto& a = request.arguments;
        if (request.operation == Call::socket)
        {
            const u32 type = static_cast<u32>(a[1]);
            const u32 stream = request.linux ? Constants::sock_stream : OK_SOCK_STREAM;
            const u32 nonblock = request.linux ? Constants::sock_nonblock : OK_SOCK_NONBLOCK;
            const u32 cloexec = request.linux ? Constants::sock_cloexec : OK_SOCK_CLOEXEC;
            const u32 mask = request.linux ? Constants::sock_type_mask : 0xf;
            const i32 domain = static_cast<i32>(static_cast<u32>(a[0]));
            if (domain != 2 && domain != 10)
            {
                return lu::Return{0, error(request, lu::UdpErrno::e_afnosupport, 97)};
            }
            if ((type & mask) != stream || (type & ~(mask | nonblock | cloexec))
                || (static_cast<i32>(static_cast<u32>(a[2])) != 0 && static_cast<i32>(static_cast<u32>(a[2])) != 6))
            {
                return lu::Return{0, error(request, lu::UdpErrno::e_opnotsupp, 95)};
            }
            if (auto status = kernel.activate_native_tcp(); !status)
            {
                return translated(access, status);
            }
            if (request.linux && domain == 10 && kernel.network_interface().configured()
                && !kernel.network_interface().config().ipv6)
            {
                return lu::Return{0, error(request, lu::UdpErrno::e_afnosupport, 97)};
            }
            if (!access.live())
            {
                return Status::denied("TCP socket lost image during link activation");
            }
            auto opened =
                kernel.native_tcp_operations()
                    .open(pid, type & nonblock, type & cloexec, domain == 10 ? net::Family::ipv6 : net::Family::ipv4);
            return translated(
                access,
                opened ? Result<usize>{static_cast<usize>(opened.value())} : Result<usize>{opened.status()}
            );
        }
        const i32 fd = static_cast<i32>(static_cast<u32>(a[0]));
        if (!access.live() || !original.matches(pid, fd))
        {
            return Status::denied("TCP decoded operation lost its original descriptor");
        }
        const bool nonblocking = original.flags() & net::TcpStreamOperations::nonblock;
        u32 semantic_error{};
        const auto result = [&]() -> Result<usize>
        {
            const auto handle = original.handle();
            auto& service = kernel.native_tcp();
            auto local_pass = [&]() -> Status
            {
                auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer)
                { return kernel.native_tcp_iss(local, peer); };
                return service.endpoints().loopback(service.now(), iss);
            };
            // A descriptor close may have queued the peer's FIN between calls.
            if (auto status = local_pass(); !status)
            {
                return status;
            }
            if (request.operation == Call::accept || request.operation == Call::accept4)
            {
                if (prepared_accept_)
                {
                    return Status::busy("TCP runtime already owns a prepared accept");
                }
                net::TcpAcceptCopied<lu::configured_native_profile()> copied{kernel.native_tcp_operations()};
                auto prepared = copied.prepare(
                    pid,
                    fd,
                    a[1],
                    a[2],
                    static_cast<u32>(a[3]),
                    request.operation == Call::accept4,
                    request.linux,
                    access,
                    original
                );
                if (!prepared)
                {
                    return prepared.status();
                }
                if (!access.live())
                {
                    return Status::denied("TCP accept lost captured authority before commit");
                }
                prepared_accept_.emplace(std::move(prepared.value()));
                auto accepted = prepared_accept_->commit();
                return accepted ? Result<usize>{static_cast<usize>(accepted.value())}
                                : Result<usize>{accepted.status()};
            }
            if (request.operation == Call::bind)
            {
                const auto stream = service.snapshot(handle);
                const auto family = stream ? stream.value().family : net::Family::ipv4;
                auto local = address(
                    access,
                    request,
                    family,
                    error(request, lu::UdpErrno::e_inval, 22),
                    semantic_error,
                    !stream || stream.value().options.v6_only
                );
                if (!local)
                {
                    return local.status();
                }
                if (!kernel.native_udp().local_address(local.value().address) && !local.value().address.unspecified())
                {
                    semantic_error = error(request, lu::UdpErrno::e_addrnotavail, 99);
                    return Status::fault();
                }
                if (!local.value().port)
                {
                    auto bound = autobind(service, handle, local.value().address, false);
                    return bound ? Result<usize>{0} : Result<usize>{bound.status()};
                }
                if (local.value().port < 1024 && kernel.scheduler().find(pid)->credentials().euid)
                {
                    return Status::denied("TCP privileged port");
                }
                const auto status = service.bind(handle, local.value(), false, true);
                return status ? Result<usize>{0} : Result<usize>{status};
            }
            if (request.operation == Call::listen)
            {
                const i32 requested = static_cast<i32>(static_cast<u32>(a[1]));
                const usize backlog = requested <= 0 ? 1 : static_cast<usize>(requested);
                auto current = service.snapshot(handle);
                if (!current)
                {
                    return current.status();
                }
                const PendingBind pending{service, handle};
                if (!current.value().local.port)
                {
                    auto bound = autobind(service, handle, current.value().local.address);
                    if (!bound)
                    {
                        return bound.status();
                    }
                }
                constexpr auto maximum = net::NativeTcpStreamService::Table::backlog_limit;
                const auto status = service.listen(handle, backlog > maximum ? maximum : backlog);
                return status ? Result<usize>{0} : Result<usize>{status};
            }
            if (request.operation == Call::connect)
            {
                auto state = service.snapshot(handle);
                if (!state)
                {
                    return state.status();
                }
                // __inet_stream_connect on a started stream: a listener or a
                // connected socket is EISCONN. A connecting one is EALREADY
                // during the handshake; once established the call connects it
                // (0); once closed it reports the error, or ECONNABORTED when
                // that was already reported, and disconnects so that the next
                // connect starts a new attempt.
                if (state.value().endpoint)
                {
                    if (state.value().endpoint->kind != net::tcp::HandleKind::connection
                        || state.value().state != net::TcpSocketState::connecting)
                    {
                        semantic_error = tcp_error(request, lu::tcp_errno_eisconn, 106);
                        return Status::fault();
                    }
                    auto protocol = service.endpoints().state(*state.value().endpoint);
                    if (!protocol)
                    {
                        return protocol.status();
                    }
                    const auto current = protocol.value().transport.state;
                    if (current == net::tcp::State::syn_sent || current == net::tcp::State::syn_received)
                    {
                        semantic_error = nonblocking ? tcp_error(request, lu::tcp_errno_ealready, 114)
                                                     : tcp_error(request, lu::tcp_errno_einprogress, 115);
                        return Status::fault();
                    }
                    if (current != net::tcp::State::closed && current != net::tcp::State::time_wait)
                    {
                        if (auto status = service.mark_connected(handle); !status)
                        {
                            return status;
                        }
                        return usize{0};
                    }
                    auto taken = service.take_error(handle);
                    if (!taken)
                    {
                        return taken.status();
                    }
                    const u32 failure = tcp_failure_errno(request, taken.value());
                    if (auto status = service.disconnect(handle); !status)
                    {
                        return status;
                    }
                    semantic_error = failure ? failure : tcp_error(request, lu::tcp_errno_econnaborted, 103);
                    return Status::fault();
                }
                auto peer = address(
                    access,
                    request,
                    state.value().family,
                    error(request, lu::UdpErrno::e_netunreach, 101),
                    semantic_error,
                    state.value().options.v6_only
                );
                if (!peer)
                {
                    return peer.status();
                }
                if (request.linux)
                {
                    peer.value().address = peer.value().address.destination();
                }
                if (!kernel.native_udp().reachable(peer.value().address) || peer.value().address.multicast()
                    || (state.value().options.bound_device
                        && state.value().options.loop_device != peer.value().address.loopback()))
                {
                    semantic_error = error(request, lu::UdpErrno::e_netunreach, 101);
                    return Status::fault();
                }
                // An unbound stream binds first (inet_autobind, inet_hash_connect):
                // the source address the route selects and a free ephemeral port.
                net::tcp::Endpoint local = state.value().local;
                if (local.address.unspecified())
                {
                    auto source = connect_source(kernel, peer.value().address);
                    if (!source)
                    {
                        semantic_error = error(request, lu::UdpErrno::e_netunreach, 101);
                        return Status::fault();
                    }
                    local.address = source.value();
                }
                if (local.address.loopback() != peer.value().address.loopback())
                {
                    semantic_error = error(request, lu::UdpErrno::e_netunreach, 101);
                    return Status::fault();
                }
                const PendingBind pending{service, handle};
                if (!local.port)
                {
                    auto bound = autobind(service, handle, local.address, true, peer.value().port);
                    if (!bound && bound.status().code() == StatusCode::no_space)
                    {
                        semantic_error = error(request, lu::UdpErrno::e_addrnotavail, 99);
                        return Status::fault();
                    }
                    if (!bound)
                    {
                        return bound.status();
                    }
                    local = bound.value();
                }
                auto now = kernel.native_tcp_now();
                if (!now)
                {
                    return now.status();
                }
                if (!access.live())
                {
                    return Status::denied("TCP connect lost image during clock acquisition");
                }
                auto iss = kernel.native_tcp_iss(local, peer.value());
                if (!iss)
                {
                    return iss.status();
                }
                if (!access.live())
                {
                    return Status::denied("TCP connect lost image during entropy acquisition");
                }
                const auto status = service.connect(handle, peer.value(), iss.value(), now.value(), local.address);
                if (status)
                {
                    if (peer.value().address.loopback())
                    {
                        if (auto pumped = local_pass(); !pumped)
                        {
                            return pumped;
                        }
                    }
                    semantic_error = tcp_error(request, lu::tcp_errno_einprogress, 115);
                }
                return status ? Result<usize>{0} : Result<usize>{status};
            }
            if (request.operation == Call::getsockname || request.operation == Call::getpeername)
            {
                auto stream = service.snapshot(handle);
                if (!stream)
                {
                    return stream.status();
                }
                // Unbound: the unspecified address and port 0 of the socket's family.
                net::tcp::Endpoint name = stream.value().local;
                if (!name.port && name.address.unspecified())
                {
                    name.address = stream.value().family == net::Family::ipv6 ? net::IpAddress{net::wire::Ipv6{}}
                                                                              : net::IpAddress{};
                }
                const bool connection =
                    stream.value().endpoint && stream.value().endpoint->kind == net::tcp::HandleKind::connection;
                if (connection)
                {
                    auto protocol = service.endpoints().state(*stream.value().endpoint);
                    if (!protocol)
                    {
                        return protocol.status();
                    }
                    const auto state = protocol.value().transport.state;
                    if (request.operation == Call::getsockname)
                    {
                        name = protocol.value().local;
                    }
                    // inet_getname: no peer before the handshake or after close.
                    else if (
                        state == net::tcp::State::closed || state == net::tcp::State::syn_sent
                        || state == net::tcp::State::listen
                    )
                    {
                        semantic_error = tcp_error(request, lu::tcp_errno_enotconn, 107);
                        return Status::fault();
                    }
                    else
                    {
                        name = protocol.value().peer;
                    }
                }
                else if (request.operation == Call::getpeername)
                {
                    semantic_error = tcp_error(request, lu::tcp_errno_enotconn, 107);
                    return Status::fault();
                }
                name.address = name.address.named(stream.value().family);
                auto record = socket_name(request, name);
                if (!record)
                {
                    return record.status();
                }
                return copy_socket_name(access, request, record.value(), semantic_error);
            }
            if (request.operation == Call::getsockopt)
            {
                // SO_ERROR takes the pending error, else a remembered soft
                // ICMP error.
                auto stream = service.snapshot(handle);
                if (!stream)
                {
                    return stream.status();
                }
                const auto& current = stream.value();
                if (option_name(request, OK_IPPROTO_TCP, current.family).option == SocketOption::tcp_info)
                {
                    // Return the common prefix ending at tcpi_total_retrans.
                    std::array<u8, 104> bytes{};
                    bytes[0] = 7;
                    if (current.endpoint && current.endpoint->kind == net::tcp::HandleKind::listener)
                    {
                        bytes[0] = 10;
                    }
                    else if (current.endpoint)
                    {
                        const auto protocol = service.endpoints().state(*current.endpoint);
                        if (!protocol)
                        {
                            return protocol.status();
                        }
                        const auto& s = protocol.value().transport;
                        constexpr u8 states[] = {7, 10, 2, 3, 1, 4, 5, 8, 11, 9, 6};
                        bytes[0] = states[static_cast<usize>(s.state)];
                        bytes[2] = s.retransmissions;
                        bytes[3] = s.probes;
                        auto store = [&](usize index, u32 value)
                        {
                            lu::UnixPathCodec<lu::configured_native_profile()>::store(
                                std::span{bytes}.subspan(index, 4),
                                value
                            );
                        };
                        store(8, s.rto_ms * 1000);
                        store(16, s.send_mss);
                        store(20, s.local_mss);
                        if (s.send_mss)
                        {
                            store(24, (s.in_flight + s.send_mss - 1) / s.send_mss);
                            store(76, s.slow_start_threshold / s.send_mss);
                            store(80, s.congestion_window / s.send_mss);
                        }
                        store(68, s.rtt_us);
                        store(72, s.variance_us);
                        store(84, s.local_mss);
                        store(96, s.receive_window);
                        store(100, s.total_retransmissions);
                    }
                    return option_bytes(access, request, std::as_bytes(std::span{bytes}), semantic_error);
                }
                if (const auto size = request.linux ? Timeout::size(a[1], a[2]) : 0)
                {
                    return get_timeout(
                        access,
                        request,
                        size,
                        Timeout::receive(a[2]) ? current.options.receive_timeout_us : current.options.send_timeout_us,
                        semantic_error
                    );
                }
                if (option_name(request, OK_IPPROTO_TCP, current.family).option == SocketOption::bind_device)
                {
                    auto length = socket_option_length(access, request, semantic_error);
                    if (!length)
                    {
                        return length.status();
                    }
                    return copy_bound_device(
                        access,
                        request,
                        length.value(),
                        current.options.bound_device,
                        current.options.loop_device,
                        semantic_error
                    );
                }
                return get_option(
                    access,
                    request,
                    OK_IPPROTO_TCP,
                    current.family,
                    semantic_error,
                    [&](SocketOption option) -> Result<u32>
                    {
                        switch (option)
                        {
                            case SocketOption::type:
                                return request.linux ? Constants::sock_stream : OK_SOCK_STREAM;
                            case SocketOption::error:
                            {
                                auto taken = service.take_error(handle, true);
                                if (!taken)
                                {
                                    return taken.status();
                                }
                                return tcp_failure_errno(request, taken.value());
                            }
                            case SocketOption::reuse_port:
                                return u32{current.options.reuse_port};
                            case SocketOption::reuse_address:
                                return u32{current.options.reuse_address};
                            case SocketOption::keep_alive:
                                return u32{current.options.keep_alive};
                            case SocketOption::oob_inline:
                                return u32{current.options.oob_inline};
                            case SocketOption::no_delay:
                                return u32{current.options.no_delay};
                            case SocketOption::cork:
                                return u32{current.options.cork};
                            case SocketOption::keep_idle:
                                return u32{current.options.keep.idle};
                            case SocketOption::keep_interval:
                                return u32{current.options.keep.interval};
                            case SocketOption::keep_count:
                                return u32{current.options.keep.count};
                            case SocketOption::quick_ack:
                                return u32{current.options.quick_ack};
                            case SocketOption::user_timeout:
                                return current.options.user_timeout_ms;
                            case SocketOption::tcp_info:
                                break;
                            case SocketOption::send_buffer:
                                return service.buffer_size(handle, true);
                            case SocketOption::receive_buffer:
                                return service.buffer_size(handle, false);
                            case SocketOption::accept_connection:
                                return u32{
                                    current.endpoint && current.endpoint->kind == net::tcp::HandleKind::listener
                                };
                            case SocketOption::protocol:
                                return OK_IPPROTO_TCP;
                            case SocketOption::domain:
                                return current.family == net::Family::ipv6 ? OK_AF_INET6 : OK_AF_INET;
                            case SocketOption::v6_only:
                                return u32{current.options.v6_only};
                            case SocketOption::none:
                            case SocketOption::packet_info:
                            case SocketOption::broadcast:
                            case SocketOption::bind_device:
                                break;
                        }
                        return Status::invalid_argument("unnamed TCP socket option");
                    }
                );
            }
            if (request.operation == Call::setsockopt)
            {
                // sk_setsockopt and do_tcp_setsockopt check the length and copy
                // an int before naming the option; other levels are
                // ENOPROTOOPT without reading (ip_setsockopt, ipv6_setsockopt).
                auto stream = service.snapshot(handle);
                if (!stream)
                {
                    return stream.status();
                }
                const u32 level = static_cast<u32>(a[1]);
                if (const auto size = request.linux ? Timeout::size(level, a[2]) : 0)
                {
                    auto micros = read_timeout(access, request, size, semantic_error);
                    if (!micros)
                    {
                        return micros.status();
                    }
                    auto options = stream.value().options;
                    (Timeout::receive(a[2]) ? options.receive_timeout_us : options.send_timeout_us) = micros.value();
                    if (auto status = service.set_options(handle, options); !status)
                    {
                        return status;
                    }
                    return usize{0};
                }
                const auto name = option_name(request, OK_IPPROTO_TCP, stream.value().family);
                if (name.option == SocketOption::bind_device)
                {
                    auto options = stream.value().options;
                    if (auto status = read_device(
                            access,
                            request,
                            options,
                            !kernel.scheduler().find(pid)->credentials().euid,
                            semantic_error
                        );
                        !status)
                    {
                        return status;
                    }
                    if (auto status = service.set_options(handle, options); !status)
                    {
                        return status;
                    }
                    return usize{0};
                }
                if (name.level == OptionLevel::foreign || level == sol_ip
                    || (level == sol_ipv6 && name.option != SocketOption::v6_only))
                {
                    semantic_error = enoprotoopt(request);
                    return Status::fault();
                }
                if (static_cast<i32>(static_cast<u32>(a[4])) < 4)
                {
                    semantic_error = error(request, lu::UdpErrno::e_inval, 22);
                    return Status::fault();
                }
                std::array<std::byte, 4> bytes{};
                if (auto status = access.read(a[3], bytes); !status)
                {
                    return status;
                }
                std::array<u8, 4> raw{};
                for (usize i = 0; i < raw.size(); ++i)
                {
                    raw[i] = std::to_integer<u8>(bytes[i]);
                }
                i32 value{};
                if (request.linux)
                {
                    auto decoded = lu::UdpWire<lu::configured_native_profile()>::decode_socklen(raw);
                    if (!decoded)
                    {
                        return decoded.status();
                    }
                    value = decoded.value();
                }
                else
                {
                    value = std::bit_cast<i32>(raw);
                }
                auto options = stream.value().options;
                switch (name.option)
                {
                    case SocketOption::v6_only:
                        options.v6_only = value != 0;
                        break;
                    case SocketOption::reuse_port:
                        options.reuse_port = value != 0;
                        break;
                    case SocketOption::reuse_address:
                        options.reuse_address = value != 0;
                        break;
                    case SocketOption::keep_alive:
                        options.keep_alive = value != 0;
                        break;
                    case SocketOption::oob_inline:
                        options.oob_inline = value != 0;
                        break;
                    case SocketOption::no_delay:
                        options.no_delay = value != 0;
                        break;
                    case SocketOption::cork:
                        options.cork = value != 0;
                        break;
                    case SocketOption::keep_idle:
                    case SocketOption::keep_interval:
                    case SocketOption::keep_count:
                        if (value <= 0 || value > (name.option == SocketOption::keep_count ? 127 : 32767))
                        {
                            semantic_error = 22;
                            return Status::fault();
                        }
                        if (name.option == SocketOption::keep_idle)
                        {
                            options.keep.idle = value;
                        }
                        else if (name.option == SocketOption::keep_interval)
                        {
                            options.keep.interval = value;
                        }
                        else
                        {
                            options.keep.count = value;
                        }
                        break;
                    case SocketOption::quick_ack:
                        options.quick_ack = value != 0;
                        break;
                    case SocketOption::user_timeout:
                        if (value < 0)
                        {
                            semantic_error = 22;
                            return Status::fault();
                        }
                        options.user_timeout_ms = static_cast<u32>(value);
                        break;
                    case SocketOption::send_buffer:
                    case SocketOption::receive_buffer:
                    {
                        const auto size = value > 0 ? static_cast<u32>(value) : 0u;
                        if (auto status = service.set_buffer(handle, name.option == SocketOption::send_buffer, size);
                            !status)
                        {
                            return status;
                        }
                        return usize{0};
                    }
                    default:
                        semantic_error = enoprotoopt(request);
                        return Status::fault();
                }
                if (auto status = service.set_options(handle, options); !status)
                {
                    return status;
                }
                return usize{0};
            }
            if (request.operation != Call::shutdown)
            {
                return Status::unsupported("unknown TCP operation");
            }
            auto stream = service.snapshot(handle);
            if (!stream)
            {
                return stream.status();
            }
            if (request.operation == Call::shutdown && static_cast<u32>(a[1]) > 2)
            {
                return Status::invalid_argument("invalid TCP shutdown direction");
            }
            if (!stream.value().endpoint || stream.value().endpoint->kind != net::tcp::HandleKind::connection)
            {
                semantic_error = tcp_error(request, lu::tcp_errno_enotconn, 107);
                return Status::fault();
            }
            auto protocol = service.endpoints().state(*stream.value().endpoint);
            if (!protocol)
            {
                return protocol.status();
            }
            const auto& state = protocol.value().transport;
            // The failure is reported once (Linux sock_error); afterwards the
            // closed connection reads EOF and writes EPIPE.
            if (state.error_pending && request.operation != Call::shutdown)
            {
                auto taken = service.take_error(handle);
                if (!taken)
                {
                    return taken.status();
                }
                semantic_error = tcp_failure_errno(request, taken.value());
                return Status::fault();
            }
            const u32 how = static_cast<u32>(a[1]);
            if (auto status = service.endpoints().shutdown(*stream.value().endpoint, how != OK_SHUT_WR, how != 0);
                !status)
            {
                if (status.code() == StatusCode::not_initialized)
                {
                    semantic_error = tcp_error(request, lu::tcp_errno_enotconn, 107);
                }
                return status;
            }
            if (protocol.value().local.address.loopback())
            {
                if (auto status = local_pass(); !status)
                {
                    return status;
                }
            }
            return usize{0};
        }();
        if (auto status = kernel.native_tcp_waits().notify_changed(); !status)
        {
            return status;
        }
        if (!access.live())
        {
            return Status::denied("TCP operation lost captured image/original descriptor before publication");
        }
        return semantic_error ? Result<lu::Return>{lu::Return{0, semantic_error}} : translated(access, result);
    }

    static Status publish(Kernel& kernel, Access& access, lu::Return value)
    {
        if (!access.live() || (access.original_ && !access.original_->live()))
        {
            return Status::denied("TCP result lost captured image authority");
        }
        auto* process = kernel.scheduler().find(access.pid());
        auto* thread = kernel.scheduler().find_thread(access.pid(), access.tid());
        if (!process || !thread || kernel.scheduler().current_thread() != thread)
        {
            return Status::denied("TCP result lost its original captured process/thread/frame");
        }
        if (value.error > 4095)
        {
            return Status::invalid_argument("TCP result error exceeds target range");
        }
        thread->syscall_pending = false;
        const i64 result = value.error ? -static_cast<i64>(value.error) : static_cast<i64>(value.value);
        switch (access.operation())
        {
            case lu::TcpCall::read:
            case lu::TcpCall::readv:
                thread->io.complete(false, result);
                break;
            case lu::TcpCall::write:
            case lu::TcpCall::writev:
                thread->io.complete(true, result);
                break;
            default:
                break;
        }
        return access.linux_personality() ? set_linux_udp_result(*process, thread->native_frame, result)
                                          : set_result(*process, thread->native_frame, result);
    }

    std::optional<net::PreparedTcpAccept> prepared_accept_{};
    TcpTransfer transfer_{};
    bool busy_{}, local_transfer_{};
};

extern TcpImmediateRuntime tcp_immediate_runtime;

bool tcp_immediate_frame(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);
// Private captured receive ownership, integrated by the serialized runtime.
[[maybe_unused]] Status linux_udp_receive_invariant(Status status);
[[maybe_unused]] memory::ObjectHandle linux_udp_receive_object(sched::ProcessId pid, sched::ThreadId tid);
memory::ObjectHandle linux_udp_receive_object(const sched::ThreadControlBlock& thread);
LinuxUdpReceiveStore::Member* linux_udp_receive_member(memory::ObjectHandle object);
SyscallOrigins::LinuxUdpReceiveBinding linux_udp_receive_binding(
    memory::ObjectHandle object,
    const LinuxUdpReceiveWait& wait
);

[[maybe_unused]] Status retire_linux_udp_receive(
    Kernel& kernel,
    memory::ObjectHandle object,
    LinuxUdpReceiveRetirement cause
);
[[maybe_unused]] Status retire_linux_udp_receives(
    Kernel& kernel,
    sched::ProcessId pid,
    std::optional<sched::ThreadId> tid,
    LinuxUdpReceiveRetirement cause
);
[[maybe_unused]] Status retire_linux_udp_receives_for_exec(Kernel& kernel, sched::ProcessId pid);
[[maybe_unused]] Status prepare_linux_udp_receives_for_exec(sched::ProcessId pid);

Status linux_udp_receive_start_status();

// Orphan erasure must follow checked receive retirement while the canonical PCB
// still exists. Missing owners indicate a violated lifecycle boundary; preserve
// their evidence and contain instead of treating disappearance as completion.
Status prune_departed_linux_udp_receives(Kernel& kernel);
[[maybe_unused]] Status resume_linux_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    memory::ObjectHandle object
);
[[maybe_unused]] Status scan_linux_udp_receives(Kernel& kernel);
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))

bool private_linux_udp_signal_ready(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
);

bool private_linux_udp_signal_complete(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
);
#endif

i64 native_udp_call(
    Kernel& kernel,
    sched::ProcessControlBlock* process,
    sched::ThreadControlBlock* caller,
    hw::AddressSpace& space,
    syscall::Number number,
    const std::array<uptr, 6>& a,
    bool& complete
);
bool jobctl_stop_decided(const sched::ProcessControlBlock& process);
i64 fork_process(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessControlBlock* process,
    sched::ThreadId calling_tid,
    bool& complete,
    const sched::PinnedDescription* control = nullptr
);
i64 exec_image(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ProcessControlBlock* process,
    sched::ThreadId calling_tid,
    hw::AddressSpace& space,
    const std::array<uptr, 6>& a,
    bool& complete
);
// Admit /init under its initial identity and install it as the first user process.
Result<sched::ProcessId> install_init(Kernel& kernel, const fs::BootArchive& archive);
} // namespace runtime_detail
} // namespace ok::user::native
