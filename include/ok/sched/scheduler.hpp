#pragma once

#include "ok/arch/arch.hpp"
#include "ok/core/fixed.hpp"
#include "ok/core/types.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/memory/kernel_entry_stack_pool.hpp"
#include "ok/memory/task_runs.hpp"
#include "ok/sched/children.hpp"
#include "ok/sched/console_control.hpp"
#include "ok/sched/console_input.hpp"
#include "ok/sched/deadline.hpp"
#include "ok/sched/description_store.hpp"
#include "ok/sched/descriptor_reservation.hpp"
#include "ok/sched/io_accounting.hpp"
#include "ok/sched/job_control.hpp"
#include "ok/sched/owed_wakes.hpp"
#include "ok/sched/process_charges.hpp"
#include "ok/sched/process_jobs.hpp"
#include "ok/sched/pty_pair.hpp"
#include "ok/sched/record_locks.hpp"
#include "ok/sched/resources.hpp"
#include "ok/sched/run_queue.hpp"
#include "ok/sched/signal_mask.hpp"
#include "ok/sched/task_table.hpp"
#include "ok/sched/terminal.hpp"
#include "ok/sched/terminal_open.hpp"
#include "ok/sched/unix_pathname_sdk_profile.hpp"
#include "ok/sched/unix_rights.hpp"
#include "ok/sched/wait_hash.hpp"
#include "ok/sched/wait_registration.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/smp.hpp"
#include "ok/user/user.hpp"

#include <array>
#include <concepts>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace ok::net
{
class NativeUdpService;
class NativeTcpStreamService;
} // namespace ok::net

namespace ok::user::native
{
class SharedMemoryFiles;
} // namespace ok::user::native

namespace ok::sched
{

inline constexpr ProcessId user_init_pid = 1;
// Common Linux-visible task namespace; zero is reserved for boot/service context.
// Linux robust futex owner words reserve the upper two bits for state flags.
inline constexpr u64 max_task_id = 0x3fffffffU;
inline constexpr usize max_process_name = 32;
// What procfs shows of the last exec (docs/modules/procfs.md): Linux's comm
// (TASK_COMM_LEN, with its NUL) and the start of the argument strings.
inline constexpr usize max_command_name = 16;
inline constexpr usize max_command_line = 128;
inline constexpr u8 scheduler_min_priority = 0;
inline constexpr u8 scheduler_default_priority = 16;
inline constexpr u8 scheduler_max_priority = 31;
inline constexpr u16 cpu_affinity_any = 0xffffu;
// Marks a thread that is neither on a CPU nor placed on a run queue.
inline constexpr smp::CpuId no_cpu = 0xffff;
static_assert(no_cpu == no_cpu_word);

struct PipeReadiness
{
    usize buffered{0};
    usize available{0};
    bool readers{false};
    bool writers{false};
    u64 reader_generation{}, writer_generation{};
    u64 inode{};
    u32 uid{}, gid{};
};

struct OrphanReapProgress
{
    // Counts erased records, including an erase followed by a failing hook.
    usize reaped{};
    ProcessId failed_pid{};
    bool failed_after_erase{};
    usize examined{};
};

enum class ProcessState : u8
{
    created,
    runnable,
    running,
    blocked,
    zombie,
    exited,
};

enum class SchedulingMode : u8
{
    cooperative,
    round_robin,
    per_cpu_round_robin,
};

enum class ProcessExecution : u8
{
    kernel_thread,
    user_process,
};

enum class ProcessCpuAccounting : u8
{
    accounted,
    passive,
};

// The interruptible class of a wait (spec 4.7).
enum class WaitClass : u8
{
    unknown,
    none,
    interruptible,
    deferred, // Queue signals without interrupting the wait.
};

struct CpuUsage
{
    u64 user{}, system{};

    CpuUsage& operator+=(CpuUsage other)
    {
        user += other.user;
        system += other.system;
        return *this;
    }
};

// Two channels cover a read/write pair. Larger polls borrow spare
// entries and grow a private list of pages if those are busy.
struct WaitLinkPage
{
    WaitLinkPage* next{};
    usize used{};
    std::array<WaitHashEntry, (4096 - 2 * sizeof(usize)) / sizeof(WaitHashEntry)> entries{};
};

static_assert(sizeof(WaitLinkPage) <= 4096);

struct WaitLinks
{
    WaitLinkPage* pages{};
    u16 head{0xffff};
    u32 count{};
};

// Deadlines (spec 4.6): one active tree over a key per thread slot (its
// active wait's deadline) and one per process slot (its earliest timer).
inline constexpr usize deadline_thread_keys = max_thread_slots;
inline constexpr usize deadline_keys = max_thread_slots + max_processes;
static_assert(deadline_keys < ~u32{});
using DeadlineLock = smp::RankedSpinLock<smp::LockRank::deadline>;
// What a thread key does when it expires: complete the wait as timed out,
// complete it as ready so that its owner re-evaluates (a wait without a
// channel entry), or probe it so that its owner re-checks (a signal wait).
enum class DeadlineAction : u8
{
    timeout,
    retry,
    probe,
};

struct DeadlineEntry
{
    u32 key{}, owner{}, thread{};
    u64 generation{};
    DeadlineAction action{};
};

using DeadlineTree = ActiveTree<DeadlineEntry, u64>;

struct ThreadControlBlock
{
    RunTree::Node queue_node{};
    WaitLinks wait_links{};
    std::array<WaitHashEntry, 2> channels{};
    DeadlineTree::Node wait_deadline{};

    ThreadId tid{0};
    ProcessId owner{0};
    ProcessState state{ProcessState::created};
    // Linux comm. The leader's is the process's (ProcessControlBlock::command_name).
    FixedString<max_command_name> name{};
    bool named{false};
    bool no_new_privs{};
    u8 parent_death_signal{};
    arch::CpuContext context{};
    arch::execution::UserFrame native_frame{};
    bool native_active{false};
    bool syscall_pending{false};
    // A syscall trapped while its group was frozen and kept pending without
    // dispatch (spec 4.8); its dispatch after the thaw is that trap's, with
    // the trap's MIPS branch-delay-slot exclusion.
    bool syscall_deferred{false};
    bool syscall_delay_slot{false};
    DeadlineWait native_deadline{};
    WaitRegistration wait_registration{};

    // The first transfer in a batch may sleep before making progress.
    u64 batch_deadline{}, batch_socket_deadline{}, batch_installation{};

    // A parked module read borrows no reference across a wait.
    ModuleFileHandle module_read{};
    i32 module_fd{-1};
    // A copied vfork parks only this caller until the matching child releases it.
    u32 vfork_child{};

    // A parked connect can outlive the descriptor installation.
    struct UnixConnect
    {
        i32 fd{-1};
        u16 description{invalid_description};
        u64 installation{};
    } unix_connect{};

    u32 console_wait_epoch{}; // Original input generation survives readiness wakes.
    // The process's continue generation when a console or PTY data wait was
    // armed; a continue since then re-runs the job-control check.
    u32 terminal_gate_mark{};
    ThreadLocalState tls{};
    SignalMask native_signal_mask{};
    memory::KernelEntryStackHandle entry_stack{};
    uptr kernel_stack_top{0};
    ThreadWaitReason wait_reason{ThreadWaitReason::none};
    u64 wait_key{0};
    u8 priority{scheduler_default_priority};
    i8 nice{};
    SharingPolicy sharing{};
    bool reset_on_fork{};
    u64 dispatch_count{0};
    u64 cpu_time_ticks{0};
    u64 cpu_ns{}, user_ns{}, user_since_ns{}, start_ns{};
    ThreadIo io{};
    smp::CpuId last_cpu{0};
    // The CPU executing this thread, mirrored by that CPU's current slot.
    smp::CpuId on_cpu{no_cpu};
    // The run queue holding this thread's single entry. Dispatch and exit drop
    // the entry; one whose thread blocked meanwhile is discarded when popped.
    smp::CpuId queued_cpu{no_cpu};
    // The number of this thread's current run-queue entry (its handle's
    // `sequence`). An entry a CPU popped before a forget, validated only
    // after the thread was queued again on the same queue, carries an older
    // number and is discarded, so the newer entry stays the only one.
    // Written under the task lock.
    u16 queue_sequence{};
    // The thread's lag from its run queue's virtual clock (run_queue.hpp) and
    // when it left its CPU blocked (0: it did not sleep since). Written under
    // the task lock.
    i64 fair_lag_ns{};
    u64 fair_slept_ns{};
    // Whether this fixed slot holds a thread (task_table.hpp). A live slot's
    // state is never exited; an exited record keeps the slot until reused.
    // The per-thread affinity mask is a slot word: ProcessSlot::thread_affinity.
    ThreadSlotState slot_state{ThreadSlotState::free};
    // A blocked thread whose wait a pending signal may interrupt: the queue
    // admits it so that its resume re-evaluates the wait (spec 4.7). Written
    // under the task lock and consumed when the owner starts its check.
    bool probe{false};
    // Task lock. Expiry can leave this set until completion or teardown.
    bool deadline_armed{};
    // Whether a signal can interrupt the active wait (spec 4.7), recorded by
    // the owner when it parks, so that generation decides from it without
    // reading the wait's objects; unknown from the arm until then.
    WaitClass wait_class{WaitClass::unknown};
    // A descriptor call can bind its channel after a readiness wake.
    ThreadWaitReason completed_reason{};
    u64 completed_key{};
};

// A thread whose allowed CPUs all went offline (docs/modules/sysfs.md): its
// mask was reset to every CPU, as Linux does when it breaks affinity.
struct AffinityBroken
{
    ProcessId pid{};
    ThreadId tid{};
    smp::CpuId cpu{}; // The lowest CPU it was confined to.
};

struct CpuSchedulingStats
{
    u64 dispatches{0};
    u64 busy_dispatches{0};
    ProcessId current_pid{0};
    ThreadId current_tid{0};
};

struct ScheduleRequest
{
    std::string_view name{};
    arch::CpuContext initial_context{};
    u8 priority{scheduler_default_priority};
    u16 cpu_affinity_mask{cpu_affinity_any};
    user::Credentials credentials{user::kernel_credentials()};
    bool background{true};
    ProcessCpuAccounting cpu_accounting{ProcessCpuAccounting::accounted};
};

using IdentityRetirement = void (*)(ProcessId);

class ProcessControlBlock
{
public:
    ProcessControlBlock() = default;
    ProcessControlBlock(ProcessId pid, std::string_view name, bool background = false);
    Status configure(ProcessId pid, ProcessId parent, std::string_view name);
    Status add_thread(ThreadId tid, arch::CpuContext context, ProcessState state);
    Status add_child(ProcessId child);
    Status remove_child(ProcessId child);

    [[nodiscard]] ProcessId parent_pid() const
    {
        return parent_pid_;
    }

    [[nodiscard]] ProcessId process_group_id() const
    {
        return group_.id;
    }

    [[nodiscard]] ProcessId session_id() const
    {
        return session_.id;
    }

    [[nodiscard]] bool has_execed() const
    {
        return has_execed_;
    }

    void set_parent(ProcessId parent, ThreadId creator = 0)
    {
        parent_pid_ = parent;
        parent_thread_ = creator;
    }

    [[nodiscard]] ThreadId parent_thread() const
    {
        return parent_thread_;
    }

    void set_exit_code(i32 code)
    {
        exit_code_ = code;
        termination_signal_ = 0;
    }

    [[nodiscard]] i32 exit_code() const
    {
        return exit_code_;
    }

    void set_termination_signal(u8 signal)
    {
        termination_signal_ = signal;
    }

    [[nodiscard]] const JobControlState& job_control() const
    {
        return job_;
    }

    [[nodiscard]] i32 wait_status() const
    {
        return termination_signal_ != 0 ? static_cast<i32>(termination_signal_)
                                        : static_cast<i32>((static_cast<u32>(exit_code_) & 0xffu) << 8);
    }

    [[nodiscard]] auto& children()
    {
        return children_;
    }

    [[nodiscard]] const auto& children() const
    {
        return children_;
    }

    [[nodiscard]] FileDescriptorTable& fd_table()
    {
        return resources_.files;
    }

    [[nodiscard]] const FileDescriptorTable& fd_table() const
    {
        return resources_.files;
    }

    [[nodiscard]] MemoryMap& memory_map()
    {
        return resources_.memory;
    }

    [[nodiscard]] const MemoryMap& memory_map() const
    {
        return resources_.memory;
    }

    [[nodiscard]] ProcessResources& resources()
    {
        return resources_;
    }

    [[nodiscard]] const ProcessResources& resources() const
    {
        return resources_;
    }

    [[nodiscard]] SignalState& signals()
    {
        return signals_;
    }

    [[nodiscard]] ProcessId pid() const
    {
        return pid_;
    }

    [[nodiscard]] u32 console_epoch() const
    {
        return console_epoch_;
    }

    [[nodiscard]] bool ctty_detached() const
    {
        return ctty_detached_;
    }

    [[nodiscard]] std::string_view name() const
    {
        return name_.view();
    }

    // The last exec's file and arguments, NUL after each, cut at
    // max_command_line; empty before the first exec. Fork inherits. The command
    // name is the last component of `name`, which differs from the file for a
    // script: that runs its interpreter under its own name.
    void set_command(std::string_view path, std::string_view arguments, std::string_view name = {});

    [[nodiscard]] std::string_view executable() const
    {
        return executable_.view();
    }

    [[nodiscard]] std::string_view command_name() const
    {
        return command_name_.view();
    }

    // The leader's name, which may be empty once it was given one; before that
    // and before the first exec the process's name.
    [[nodiscard]] std::string_view shown_name() const
    {
        const auto shown = command_named_ || !command_name_.empty() ? command_name_.view() : name_.view();
        return shown.substr(0, max_command_name - 1);
    }

    // The name a thread was given, which may be empty; the leader's without one.
    [[nodiscard]] std::string_view thread_name(const ThreadControlBlock& thread) const
    {
        return &thread != &leader() && thread.named ? thread.name.view() : shown_name();
    }

    void name_thread(ThreadControlBlock& thread, std::string_view name)
    {
        const bool first = &thread == &leader();
        static_cast<void>((first ? command_name_ : thread.name).assign(name.substr(0, max_command_name - 1)));
        (first ? command_named_ : thread.named) = true;
    }

    [[nodiscard]] std::string_view command_line() const
    {
        return {command_line_.data(), command_line_size_};
    }

    // Accounting-clock times: creation, and CPU time up to the last switch
    // (SchedulerState::process_cpu_ns adds the running part).
    [[nodiscard]] u64 start_ns() const
    {
        return start_ns_;
    }

    // Under task, including retired slots and waited-for children.
    [[nodiscard]] IoTotals io_totals() const
    {
        auto total = folded_io_;
        for (const auto& thread : thread_records())
        {
            total.add(thread.io.read());
        }
        return total;
    }

    [[nodiscard]] u64 cpu_ns() const
    {
        return cpu_ns_;
    }

    // Only the lifecycle is stored: created, live (stored as runnable),
    // zombie or exited. A live process is running, runnable or blocked as
    // its live threads are (spec 4.1), so no thread transition rewrites it.
    [[nodiscard]] ProcessState state() const
    {
        return derived_state();
    }

    [[nodiscard]] ProcessState derived_state() const;

    [[nodiscard]] bool created() const
    {
        return state_ == ProcessState::created;
    }

    [[nodiscard]] bool departed() const
    {
        return state_ == ProcessState::zombie || state_ == ProcessState::exited;
    }

    // Stores a lifecycle value; running and blocked are derived, never stored.
    void set_state(ProcessState state)
    {
        state_ = state;
    }

    [[nodiscard]] bool background() const
    {
        return background_;
    }

    void set_background(bool background)
    {
        background_ = background;
    }

    [[nodiscard]] ProcessExecution execution() const
    {
        return execution_;
    }

    void set_execution(ProcessExecution execution)
    {
        execution_ = execution;
    }

    [[nodiscard]] u64 address_space_id() const
    {
        return address_space_id_;
    }

    void set_address_space_id(u64 address_space_id)
    {
        address_space_id_ = address_space_id;
    }

    [[nodiscard]] const user::Credentials& credentials() const
    {
        return credentials_;
    }

    // Read by the process's own calls; replaced while siblings are quiescent.
    [[nodiscard]] const user::GroupList& groups() const
    {
        return groups_;
    }

    void set_groups(const user::GroupList& groups)
    {
        groups_ = groups;
    }

    // A procfs check needs one set of IDs, including both saved IDs.
    [[nodiscard]] user::Credentials proc_credentials(bool& dumpable) const
    {
        for (;;)
        {
            const auto start = __atomic_load_n(&credentials_sequence_, __ATOMIC_ACQUIRE);
            const user::Credentials ids{
                __atomic_load_n(&credentials_.uid, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.gid, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.euid, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.egid, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.kernel_space, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.suid, __ATOMIC_RELAXED),
                __atomic_load_n(&credentials_.sgid, __ATOMIC_RELAXED)
            };
            dumpable = __atomic_load_n(&dumpable_, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (!(start & 1) && start == __atomic_load_n(&credentials_sequence_, __ATOMIC_RELAXED))
            {
                return ids;
            }
        }
    }

    // Word stores: the process's own threads read single ids without the
    // kernel lock (credential_word, WP7b) while a sibling's setuid, under the
    // lock, replaces them.
    void set_credentials(user::Credentials credentials)
    {
        if (credentials.euid != credentials_.euid && !credentials_.kernel_space)
        {
            retire_identity();
        }
        if (charges_ && credentials_.uid != credentials.uid)
        {
            charges_->transfer(credentials_.uid, credentials.uid);
        }
        const auto start = __atomic_load_n(&credentials_sequence_, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_sequence_, start + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (!credentials_.kernel_space
            && (credentials.euid != credentials_.euid || credentials.egid != credentials_.egid))
        {
            __atomic_store_n(&dumpable_, false, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&credentials_.uid, credentials.uid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.gid, credentials.gid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.euid, credentials.euid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.egid, credentials.egid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.kernel_space, credentials.kernel_space, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.suid, credentials.suid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_.sgid, credentials.sgid, __ATOMIC_RELAXED);
        __atomic_store_n(&credentials_sequence_, start + 2, __ATOMIC_RELEASE);
    }
    enum class CredentialWord : u8
    {
        uid,
        gid,
        euid,
        egid
    };

    [[nodiscard]] u32 credential_word(CredentialWord word) const
    {
        switch (word)
        {
            case CredentialWord::uid:
                return __atomic_load_n(&credentials_.uid, __ATOMIC_RELAXED);
            case CredentialWord::gid:
                return __atomic_load_n(&credentials_.gid, __ATOMIC_RELAXED);
            case CredentialWord::euid:
                return __atomic_load_n(&credentials_.euid, __ATOMIC_RELAXED);
            case CredentialWord::egid:
                break;
        }
        return __atomic_load_n(&credentials_.egid, __ATOMIC_RELAXED);
    }

    [[nodiscard]] u8 priority() const
    {
        return priority_;
    }

    void set_priority(u8 priority)
    {
        priority_ = priority;
    }

    [[nodiscard]] u16 cpu_affinity_mask() const
    {
        return cpu_affinity_mask_;
    }

    void set_cpu_affinity_mask(u16 mask)
    {
        cpu_affinity_mask_ = mask;
    }

    [[nodiscard]] bool can_run_on(smp::CpuId cpu) const
    {
        if (cpu >= smp::max_cpus)
        {
            return false;
        }
        return (cpu_affinity_mask_ & static_cast<u16>(1u << cpu)) != 0;
    }

    [[nodiscard]] u64 dispatch_count() const
    {
        return dispatch_count_;
    }

    [[nodiscard]] u64 cpu_time_ticks() const
    {
        return cpu_time_ticks_;
    }

    [[nodiscard]] u64 accounted_cpu_time_ticks() const
    {
        return accounted_cpu_time_ticks_;
    }

    [[nodiscard]] smp::CpuId last_cpu() const
    {
        return last_cpu_;
    }

    [[nodiscard]] ProcessCpuAccounting cpu_accounting() const
    {
        return cpu_accounting_;
    }

    void set_cpu_accounting(ProcessCpuAccounting accounting)
    {
        cpu_accounting_ = accounting;
    }

    void record_dispatch(smp::CpuId cpu, bool account_cpu)
    {
        ++dispatch_count_;
        ++cpu_time_ticks_;
        if (account_cpu)
        {
            ++accounted_cpu_time_ticks_;
        }
        last_cpu_ = cpu;
    }

    // Fixed TCB slots (task_table.hpp): slot 0 is the group leader (tid ==
    // pid) for every process; a TCB never moves while its slot is in use.
    using LiveThreads = ThreadSlotRange<ThreadControlBlock, LiveThreadSlot>;
    using ConstLiveThreads = ThreadSlotRange<const ThreadControlBlock, LiveThreadSlot>;
    using ThreadRecords = ThreadSlotRange<ThreadControlBlock, RecordedThreadSlot>;
    using ConstThreadRecords = ThreadSlotRange<const ThreadControlBlock, RecordedThreadSlot>;

    // Threads that have not exited, in slot order.
    [[nodiscard]] LiveThreads live_threads()
    {
        return {threads_.data(), banks_.data(), live_mask_, live_count_};
    }

    [[nodiscard]] ConstLiveThreads live_threads() const
    {
        return {threads_.data(), banks_.data(), live_mask_, live_count_};
    }

    // Live threads and exited records, in slot order: what still holds a slot.
    [[nodiscard]] ThreadRecords thread_records()
    {
        return {threads_.data(), banks_.data(), record_mask_, record_count_};
    }

    [[nodiscard]] ConstThreadRecords thread_records() const
    {
        return {threads_.data(), banks_.data(), record_mask_, record_count_};
    }

    // Only the running caller can create the next sibling once it is alone.
    [[nodiscard]] bool sole_caller() const
    {
        return std::has_single_bit(live_mask_.load(std::memory_order_acquire));
    }

    [[nodiscard]] usize live_count() const
    {
        const auto hold = observe_threads();
        return live_threads().size();
    }

    [[nodiscard]] usize record_count() const
    {
        return thread_records().size();
    }

    // The leader's slot, whatever its state; the process-wide records hang
    // off it (signal queue, shutdown owner, the thread exec keeps).
    [[nodiscard]] ThreadControlBlock& leader()
    {
        return threads_[0];
    }

    [[nodiscard]] const ThreadControlBlock& leader() const
    {
        return threads_[0];
    }

    // The leader while it lives, else the lowest live slot; null without one.
    [[nodiscard]] ThreadControlBlock* main_thread();
    [[nodiscard]] const ThreadControlBlock* main_thread() const;

    // The slots that have storage now: a multiple of thread_bank_slots.
    [[nodiscard]] usize thread_slots() const
    {
        usize count = thread_bank_slots;
        for (const auto* bank : banks_)
        {
            count += bank ? thread_bank_slots : 0;
        }
        return count;
    }

    // A slot below thread_slots() by position, whatever its state.
    [[nodiscard]] ThreadControlBlock& thread_slot(usize slot)
    {
        return slot < thread_bank_slots ? threads_[slot]
                                        : banks_[slot / thread_bank_slots - 1][slot % thread_bank_slots];
    }

    // The slot a queue entry names, null without storage: the entry of an
    // exited process may outlive it, and a new process there has one bank.
    [[nodiscard]] ThreadControlBlock* stored_slot(usize slot)
    {
        return slot < thread_slots() ? &thread_slot(slot) : nullptr;
    }

    [[nodiscard]] const ThreadControlBlock& thread_slot(usize slot) const
    {
        return const_cast<ProcessControlBlock*>(this)->thread_slot(slot);
    }

    // The position of a TCB of this process; max_threads_per_process otherwise.
    [[nodiscard]] usize slot_of(const ThreadControlBlock& thread) const
    {
        const auto* bank = threads_.data();
        for (usize first = 0; bank; bank = banks_[first / thread_bank_slots - 1])
        {
            const auto bytes = reinterpret_cast<uptr>(&thread) - reinterpret_cast<uptr>(bank);
            if (bytes < sizeof(threads_) && bytes % sizeof(thread) == 0)
            {
                return first + bytes / sizeof(thread);
            }
            first += thread_bank_slots;
            if (first == max_threads_per_process)
            {
                break;
            }
        }
        return max_threads_per_process;
    }

    // The process slot the scheduler placed this PCB in; 0xffff outside one.
    [[nodiscard]] u16 process_slot() const
    {
        return process_slot_;
    }

    // A thread's ThreadHandle index (process slot * 32 + thread slot).
    [[nodiscard]] u32 thread_index(const ThreadControlBlock& thread) const
    {
        const auto slot = slot_of(thread);
        return process_slot_ == invalid_process_slot || slot == max_threads_per_process
                   ? invalid_thread_index
                   : sched::thread_index(process_slot_, slot);
    }

    // The first free slot, or null when all that have storage hold a record.
    [[nodiscard]] ThreadControlBlock* free_thread_slot()
    {
        const SlotIndices free{u64{~record_mask_} & ((u64{1} << thread_slots()) - 1)};
        return free == free.end() ? nullptr : &thread_slot(*free);
    }

private:
    static_assert(max_threads_per_process <= 32);
    std::atomic<u32> live_mask_{};
    u32 record_mask_{};
    usize live_count_{}, record_count_{};

    void update_slot(const ThreadControlBlock& thread)
    {
        const auto bit = u32{1} << slot_of(thread);
        const auto update = [&](u32& mask, usize& count, bool present)
        {
            if (bool(mask & bit) == present)
            {
                return;
            }
            mask ^= bit;
            if (present)
            {
                ++count;
            }
            else
            {
                --count;
            }
        };
        auto live = live_mask_.load(std::memory_order_relaxed);
        update(live, live_count_, LiveThreadSlot{}(thread.slot_state));
        live_mask_.store(live, std::memory_order_release);
        update(record_mask_, record_count_, RecordedThreadSlot{}(thread.slot_state));
    }
    friend class SchedulerState;
    friend struct ProcessTestAccess; // Tests only.
    IdentityRetirement retirement_{};

    void retire_identity() const
    {
        if (retirement_)
        {
            retirement_(pid_);
        }
    }

    ProcessId pid_{0};
    u32 console_epoch_{}; // Only the scheduler may issue or inherit membership.
    ProcessId parent_pid_{0};
    ThreadId parent_thread_{};
    ProcessGroup group_{};
    Session session_{};
    bool ctty_detached_{}; // TIOCNOTTY by a non-leader (S8); fork inherits, setsid clears.
    // Linux tty_old_pgrp (S8): a session leader whose terminal was hung up
    // keeps that terminal's foreground group (and the terminal's storage index,
    // whose outbox carries the signals) for its exit. Not inherited by fork.
    ProcessId hangup_old_foreground_{};
    u16 hangup_terminal_{};
    bool has_execed_{}; // Successful image replacement since this process was forked.
    SignalState signals_{};
    ProcessResources resources_{};
    Status append_child(ProcessId child);
    ChildLinks<max_process_children>::List children_{};
    i32 exit_code_{0};
    u8 termination_signal_{0};
    JobControlState job_{}; // Only the scheduler stops or continues a process.
    FixedString<max_process_name> name_{};
    FixedString<max_command_name> command_name_{};
    FixedString<path_capacity> executable_{};
    bool command_named_{false};
    std::array<char, max_command_line> command_line_{};
    u8 command_line_size_{};
    u64 start_ns_{};
    u64 cpu_ns_{};
    IoTotals folded_io_{};
    ProcessState state_{ProcessState::created};
    bool background_{false};
    ProcessExecution execution_{ProcessExecution::kernel_thread};
    u64 address_space_id_{0};
    ProcessCharges* charges_{};
    user::Credentials credentials_{user::kernel_credentials()};
    u32 credentials_sequence_{};
    bool dumpable_{true};
    user::GroupList groups_{};
    u8 priority_{scheduler_default_priority};
    u16 cpu_affinity_mask_{cpu_affinity_any};
    u64 dispatch_count_{0};
    u64 cpu_time_ticks_{0};
    u64 user_ns_{};
    CpuUsage children_usage_{};
    u64 accounted_cpu_time_ticks_{0};
    smp::CpuId last_cpu_{0};
    ProcessCpuAccounting cpu_accounting_{ProcessCpuAccounting::accounted};
    // Table PCBs keep their slot for life. Standalone models have no slot.
    TaskLock* task_lock_{};

    [[nodiscard]] std::optional<TaskLock::Guard> observe_threads() const
    {
        if (task_lock_ && !task_lock_->owned_by_current_cpu())
        {
            return std::optional<TaskLock::Guard>{std::in_place, *task_lock_};
        }
        return std::nullopt;
    }

    u16 process_slot_{invalid_process_slot};
    JobId process_job_{};
    std::array<ThreadControlBlock, thread_bank_slots> threads_{};
    std::array<ThreadControlBlock*, max_threads_per_process / thread_bank_slots - 1> banks_{};
};

using ProcessSlot = BasicProcessSlot<ProcessControlBlock, true>;
using ProcessPin = BasicProcessPin<ProcessSlot>;

// A step may collect several children. Keep their last pins until its
// outer locks are gone. Overflow uses the synchronous final unpin.
class ReapBatch final
{
public:
    ReapBatch()
    {
        if (smp::concurrent_locks && !current_[smp::current_cpu()].batch)
        {
            current_[smp::current_cpu()].batch = this;
        }
    }

    ~ReapBatch()
    {
        auto& active = current_[smp::current_cpu()].batch;
        if (active == this)
        {
            active = nullptr;
        }
    }

    ReapBatch(const ReapBatch&) = delete;
    ReapBatch& operator=(const ReapBatch&) = delete;

    static void retain(ProcessSlot& slot, ProcessId pid)
    {
        auto* batch = current_[smp::current_cpu()].batch;
        if (batch && batch->count_ < batch->pins_.size())
        {
            batch->pins_[batch->count_++] = ProcessPin::acquire(slot, pid);
        }
    }

private:
    struct alignas(64) Holder
    {
        ReapBatch* batch;
    };

    static inline constinit std::array<Holder, smp::max_cpus> current_{};
    std::array<ProcessPin, 4> pins_{};
    usize count_{};
};

using ProcessRange = BasicProcessRange<ProcessSlot, ProcessControlBlock>;
using ConstProcessRange = BasicProcessRange<const ProcessSlot, const ProcessControlBlock>;
using CpuSlot = BasicCpuSlot<ProcessControlBlock, ThreadControlBlock>;

// Policies are kernel build-time choices. The scheduler stores its policy by
// value so copies cannot retain a pointer into a different scheduler instance.
template <typename T>
concept SchedulerPolicy = requires(T& policy, ConstProcessRange processes, ProcessId current, smp::CpuId cpu) {
    { policy.pick_next(processes, current, cpu) } -> std::same_as<Result<ProcessId>>;
};

class RoundRobinPolicy final
{
public:
    [[nodiscard]] constexpr std::string_view name() const
    {
        return "round-robin";
    }

    Result<ProcessId> pick_next(ConstProcessRange processes, ProcessId current, smp::CpuId cpu);
};

// A queue can hold every thread a process table admits. Lock types are a
// build-time choice made here, not a runtime queue interface.
// The queue lock is a spin lock on every profile, as the task locks are
// (task_table.hpp): one exported layout.
using SchedulerQueueLock = smp::RankedSpinLock<smp::LockRank::run_queue>;
using SchedulerRunQueue = ActiveRunQueue<max_thread_slots, SchedulerQueueLock>;
static_assert(RunQueue<SchedulerRunQueue>);

// The shared slots are a cache for additional poll channels.
using WaitHashLock = smp::RankedSpinLock<smp::LockRank::wait_hash>;
inline constexpr usize wait_hash_buckets = 64;
inline constexpr usize wait_hash_entries = 256;
using WaitChannels = WaitHash<wait_hash_buckets, wait_hash_entries, WaitHashLock>;
inline constexpr usize max_wait_links = 2 * max_process_fds;
// The tree's earliest deadline, read without the lock: an atomic word on the
// 64-bit profiles; a plain one on the 32-bit ones, which run one CPU and have
// no 64-bit atomics.
#if defined(__LP64__) || defined(_LP64)
using DeadlineWord = std::atomic<u64>;
#else
struct DeadlineWord
{
    u64 value{~u64{0}};

    [[nodiscard]] u64 load(std::memory_order) const
    {
        return value;
    }

    void store(u64 next, std::memory_order)
    {
        value = next;
    }
};
#endif

// One open description's offset and flags across one offset-dependent I/O,
// with the provider call that depends on them (ok/smp/lock.hpp rank
// ofd_position). Taken with and without the kernel lock (a free syscall,
// ok/smp/kernel_work.hpp). No path holds two of them.

// Holds a description's position lock for a scope; a null lock holds nothing.
class DescriptionPositionGuard final
{
public:
    explicit DescriptionPositionGuard(DescriptionPositionLock* lock) noexcept
        : lock_(lock)
    {
        if (lock_)
        {
            lock_->lock();
        }
    }

    ~DescriptionPositionGuard()
    {
        release();
    }

    DescriptionPositionGuard(const DescriptionPositionGuard&) = delete;
    DescriptionPositionGuard& operator=(const DescriptionPositionGuard&) = delete;

    // Gives the lock up before the scope ends.
    void release() noexcept
    {
        if (lock_)
        {
            lock_->unlock();
        }
        lock_ = nullptr;
    }

private:
    DescriptionPositionLock* lock_;
};

// The table of open file descriptions (rank ofd_table): allocation,
// references, AF_UNIX endpoints, rights records and the rights collection.
// The per-pipe buffers (rank pipe) nest inside it. Spin locks on every
// profile, like the task locks (task_table.hpp).
using OfdTableLock = smp::RankedSpinLock<smp::LockRank::ofd_table>;
using PipeLock = smp::RankedSpinLock<smp::LockRank::pipe>;
// The terminals (rank tty): the PTY table, the console terminal and its line
// discipline. A read is prepared and previewed under it, copied out without
// it and committed under it against the preview's revision.
using TtyLock = smp::RankedSpinLock<smp::LockRank::tty>;

class SchedulerState;

// One pin of an open description (spec 3.6; SchedulerState::pin_descriptor).
// Holding a reference, it releases it when it goes, which may be the
// description's last release (a sibling closed the slot meanwhile).
class PinnedDescription final
{
public:
    PinnedDescription() = default;

    PinnedDescription(SchedulerState& owner, u16 id, OpenFileDescription* open, bool referenced) noexcept
        : owner_(&owner)
        , open_(open)
        , id_(id)
        , referenced_(referenced)
    {
    }

    PinnedDescription(PinnedDescription&& other) noexcept
        : owner_(std::exchange(other.owner_, nullptr))
        , open_(std::exchange(other.open_, nullptr))
        , id_(std::exchange(other.id_, invalid_description))
        , referenced_(std::exchange(other.referenced_, false))
    {
    }

    PinnedDescription(const PinnedDescription&) = delete;
    PinnedDescription& operator=(const PinnedDescription&) = delete;
    PinnedDescription& operator=(PinnedDescription&&) = delete;
    ~PinnedDescription();

    [[nodiscard]] OpenFileDescription* get() const noexcept
    {
        return open_;
    }

    [[nodiscard]] OpenFileDescription* operator->() const noexcept
    {
        return open_;
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return open_ != nullptr;
    }

    [[nodiscard]] u16 id() const noexcept
    {
        return id_;
    }

    [[nodiscard]] bool referenced() const noexcept
    {
        return referenced_;
    }

    // Transfer a counted reference to a blocking continuation.
    [[nodiscard]] u16 take_reference()
    {
        if (!referenced_)
        {
            return invalid_description;
        }
        referenced_ = false;
        owner_ = nullptr;
        open_ = nullptr;
        return std::exchange(id_, invalid_description);
    }

    // Drops the pin now; its release status (for a last release) is returned.
    Status reset();
    // The last external reference needs reset() for teardown or rights collection.
    [[nodiscard]] bool release_unless_last();

private:
    SchedulerState* owner_{};
    OpenFileDescription* open_{};
    u16 id_{invalid_description};
    bool referenced_{};
};

// Values usable after dropping ofd_table. A watch never owns the target.
struct PollSource
{
    DesktopHandle desktop;
    ModuleFileHandle module_file;
    private_pty::Handle pty_endpoint;
    net::TcpStreamHandle native_tcp_handle;
    u32 native_udp_handle;
    user::native::SharedFileHandle native_shared_file;
    fs::DisplayNode display;
    u64 fifo_peer_generation;
    u32 flags, pid_target;
    u16 process_job, pipe, unix_write_pipe;
    bool child_events, readable, writable, input_console, console, node, unix_endpoint;
    bool route_socket{};
    u8 route_ready{};

    [[nodiscard]] bool process_local() const
    {
        return child_events || process_job;
    }
};

// Inspection can pin the set. Delivery and channel walks copy only tickets and entries.
class EpollSnapshot final
{
public:
    EpollSnapshot() = default;
    EpollSnapshot(const EpollSnapshot&) = delete;
    EpollSnapshot& operator=(const EpollSnapshot&) = delete;
    ~EpollSnapshot();

    [[nodiscard]] const EpollEntry& operator[](usize index) const
    {
        return entries_[index];
    }

    [[nodiscard]] u32 revision() const
    {
        return revision_;
    }

    [[nodiscard]] EpollTicket ticket(usize i) const
    {
        return tickets_[i];
    }

private:
    friend class SchedulerState;
    SchedulerState* owner_{};
    u16 epoll_{invalid_description};
    u32 revision_{};
    usize count_{};
    FileBuffer<EpollEntry, descriptor_ceiling, 8> entries_{};
    std::array<EpollTicket, 8> tickets_{};
};

// Nonvirtual shared storage/mechanisms keep each policy instantiation small.
// Construction and dispatch are protected for use by BasicScheduler.
class SchedulerState
{
    friend class ProcObserver;
    // Record the status of a last release they run.
    friend class PinnedDescription;
    friend class EpollSnapshot;

protected:
    SchedulerState();
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    ~SchedulerState();
#else
    ~SchedulerState() = default;
#endif
public:
    using ProcessRows = memory::OwnerRows<max_processes>;

    // Optional ceiling for unprivileged forks, including hidden embryos and pins.
    void set_uid_process_limit(usize limit)
    {
        process_charges_.set_limit(limit);
    }

    Status bind_process_frames(memory::FrameAllocator& frames, usize limit, usize reserve = 32);
    // Gives back the pages of the pipes nobody uses.
    void release_idle_pipe_pages();

    ProcessRows& process_fields()
    {
        return fields_;
    }

    using PrepareFields = Status (*)(uptr, usize);

    void set_process_fields(PrepareFields prepare, memory::TaskRuns::Trim trim = nullptr)
    {
        prepare_fields_ = prepare;
        process_runs_.set_trim(trim);
    }

protected:
    Result<ProcessId> dispatch_selected(smp::CpuId cpu, Result<ProcessId> next, ThreadId requested = 0);

public:
    Status close_shutdown_admission();

    [[nodiscard]] bool shutdown_admission_closed() const
    {
        return shutdown_admission_closed_;
    }

    void set_mode(SchedulingMode mode)
    {
        mode_ = mode;
    }

    [[nodiscard]] SchedulingMode mode() const
    {
        return mode_;
    }

    Result<ProcessId> create_process(std::string_view name, arch::CpuContext initial_context);
    Result<ProcessId> create_user_process(std::string_view name, arch::CpuContext initial_context);
    // PID 1 is reserved independently of kernel task creation order.
    Result<ProcessId> create_init_process(arch::CpuContext initial_context);
    Result<ProcessId> create_background_process(std::string_view name, arch::CpuContext initial_context);
    Result<ThreadId> create_thread(ProcessId pid, arch::CpuContext initial_context);

    // Prepare only the unpublished TCB; do not mutate scheduler storage or its
    // identity. On failure the callback must retire every resource it acquired.
    // Capacity is preflighted, so successful preparation has a nonthrowing commit.
    template <typename Prepare>
    requires requires(Prepare&& prepare, ThreadControlBlock& thread) {
        { std::forward<Prepare>(prepare)(thread) } -> std::same_as<Status>;
    }
    Result<ThreadId> create_thread_prepared(ProcessId pid, arch::CpuContext initial_context, Prepare&& prepare)
    {
        smp::check_bkl("SchedulerState::create_thread_prepared");
        if (shutdown_admission_closed_)
        {
            return Status::denied("scheduler shutdown admission is closed");
        }
        auto* process = find(pid);
        if (process == nullptr)
        {
            return Status::not_found("process not found");
        }
        if (process->departed())
        {
            return Status::invalid_argument("cannot create a thread for an exited process");
        }
        if (process->live_count() == 0)
        {
            return Status::invalid_argument("cannot create a thread in a retired group");
        }
        // Spec 4.12: no thread joins a group that exits or runs a transition;
        // the caller exits at its next pick.
        if (in_table(*process)
            && (task_slot(*process).flagged(RunFlag::pending_exit)
                || task_slot(*process).transition != GroupTransition::none))
        {
            return Status::interrupted("thread group has a pending exit or transition");
        }
        if (exceeds_nproc(*process, true))
        {
            return Status::would_block("real UID task limit reached");
        }
        // An exited record that holds nothing is reused before a free slot;
        // the leader's slot never is.
        ThreadControlBlock* retired = nullptr;
        for (auto& thread : process->thread_records())
        {
            if (thread.slot_state == ThreadSlotState::exited && thread.tid != pid && !thread.native_active
                && !thread.wait_registration.active() && !thread.entry_stack.pool && !thread.kernel_stack_top)
            {
                retired = &thread;
                break;
            }
        }
        ThreadControlBlock* slot = retired ? retired : process->free_thread_slot();
        if (!slot)
        {
            slot = grow_threads(*process);
        }
        if (!slot)
        {
            return Status::would_block("thread table capacity exceeded");
        }
        if (next_task_id_ > max_task_id)
        {
            return Status::overflow("task identity exhausted");
        }
        const auto tid = next_task_id_++;
        ThreadControlBlock created{
            .tid = tid,
            .owner = pid,
            .state = ProcessState::created,
            .context = initial_context,
            .priority = process->priority(),
        };
        if (auto status = std::forward<Prepare>(prepare)(created); !status)
        {
            return status;
        }
        created.state = ProcessState::runnable;
        created.slot_state = ThreadSlotState::live;
        install_thread(*process, *slot, created);
        return tid;
    }

    // Serialized retirement only; caller drains external waits and releases
    // thread-owned resources first. Process/VM/FD ownership remains unchanged.
    Result<usize> exit_thread(ProcessId pid, ThreadId tid, smp::CpuId cpu = smp::current_cpu());
    Result<ProcessId> spawn(ScheduleRequest request);
    Status set_credentials(ProcessId pid, user::Credentials credentials);
    Status set_priority(ProcessId pid, u8 priority);
    Status set_cpu_affinity(ProcessId pid, u16 cpu_affinity_mask);
    Status set_cpu_accounting(ProcessId pid, ProcessCpuAccounting accounting);
    Status kill_process(ProcessId pid);
    Status activate(ProcessId pid, smp::CpuId cpu = smp::current_cpu());
    Status activate_thread(ProcessId pid, ThreadId tid, smp::CpuId cpu = smp::current_cpu());
    enum class UserEntry : u8
    {
        begin,
        trapped,
        refused
    };
    u64 account_user_mode(UserEntry entry, u64 last_trap = 0);
    [[nodiscard]] CpuUsage cpu_usage(const ProcessControlBlock& process, i32 who);
    [[nodiscard]] CpuUsage thread_usage(const ProcessControlBlock& process, const ThreadControlBlock& thread);
    // With publish=false only the builder, under the kernel lock, can address the embryo.
    Result<ProcessId> fork_process(ProcessId parent, bool publish = true);
    [[nodiscard]] bool exceeds_nproc(const ProcessControlBlock& process, bool creating) const;
    Result<ProcessId> stage_vfork(ProcessId parent);
    [[nodiscard]] ProcessControlBlock* staged_fork(ProcessId parent, ProcessId child);
    [[nodiscard]] Status discard_fork(ProcessId parent, ProcessId child);
    // Trusted serialized process mechanisms. Native and Linux syscall boundaries
    // authenticate the caller before entering these operations.
    [[nodiscard]] Result<ProcessId> process_group(ProcessId caller, i32 pid) const;
    [[nodiscard]] Result<ProcessId> session_id(ProcessId caller, i32 pid) const;
    Status set_process_group(ProcessId caller, i32 pid, i32 pgid);
    [[nodiscard]] Result<ProcessId> create_session(ProcessId caller);
    // Every check replace_image makes before it changes anything, except the
    // entry stack escrow: exec runs it before evicting sibling threads.
    [[nodiscard]] Status preflight_replace_image(ProcessId pid, const arch::CpuContext& context) const;
    Status replace_image(ProcessId pid, arch::CpuContext context, const MemoryMap& memory);
    Status exit_process(ProcessId pid, i32 code);
    Status terminate_process(ProcessId pid, u8 signal);
    Result<i32> wait_process(ProcessId parent, ProcessId child);
    Status reparent_children(ProcessId from, ProcessId to);
    [[nodiscard]] ProcessId user_adoption_target(ProcessId departing) const;
    Status reap_process(ProcessId pid);
    // Serialized completion only: unlink without moving or erasing PCB/TCB storage.
    [[nodiscard]] Status detach_completed_child_to_reaper(ProcessId parent, ProcessId child);
    // Stops at the first failure; progress is reset and filled on every call.
    [[nodiscard]] Status reap_orphans_checked(OrphanReapProgress& progress);
    // Call only at service boundaries: erasing records invalidates PCB/TCB pointers.
    usize reap_orphans();

    [[nodiscard]] ProcessResources& boot_resources()
    {
        return boot_resources_;
    }

    [[nodiscard]] const ProcessResources& boot_resources() const
    {
        return boot_resources_;
    }

    [[nodiscard]] OpenFileDescription* open_description(u16 id);
    [[nodiscard]] const OpenFileDescription* open_description(u16 id) const;
    // Callers retain the descriptor or a pin. Other owners change the count.
    [[nodiscard]] const OpenFileDescription* referenced_description(u16 id) const;
    // The position lock of a description in this table; null for any other.
    [[nodiscard]] DescriptionPositionLock* position_lock(const OpenFileDescription* description);
    // The process whose resources these are; 0 for the boot resources.
    [[nodiscard]] ProcessId resources_owner(const ProcessResources& resources) const;

    // Bound once before starting userland. Descriptors can outlive their opener.
    void set_identity_retirement(IdentityRetirement retirement)
    {
        retirement_ = retirement;
    }

    // Rebinding is allowed only after every UDP description, including an
    // unpublished zero-reference reservation, has been retired.
    Status set_native_udp_service(net::NativeUdpService& service);
    Status set_native_tcp_service(net::NativeTcpStreamService& service);
    Status set_shared_memory_files(user::native::SharedMemoryFiles& service);

    [[nodiscard]] user::native::SharedMemoryFiles* shared_memory_files() const
    {
        return shared_memory_files_;
    }

    [[nodiscard]] net::NativeTcpStreamService* native_tcp_service() const
    {
        return native_tcp_service_;
    }

    // The system-wide open-file tables: slots in use, the most ever in use and
    // the claims refused for want of one.
    struct OpenTableUsage
    {
        usize used{}, peak{}, refused{};
    };

    struct OpenTablesUsage
    {
        OpenTableUsage descriptions{}, unix_endpoints{}, pipes{};
    };

    [[nodiscard]] OpenTablesUsage open_tables_usage() const;

    [[nodiscard]] usize open_table_refusals() const
    {
        const OfdTableLock::Guard table(ofd_table_);
        return description_use_.refused + endpoint_use_.refused + pipe_use_.refused;
    }

    Result<u16> reserve_file_description(bool window_service);
    Result<u16> allocate_description(OpenFileDescription description, bool window_service = false);
    // Finish an open after the pending description has acquired its node.
    Status attach_fifo(u16 id, bool nonblocking, u32 uid, u32 gid);

    struct FileOpen
    {
        fs::Node* node{};
        fs::notify::Alias* alias{};
        usize mount_id{};
        fs::ControlNode control{};
        std::string_view path{};
        u64 inode{};
        u32 flags{};
        bool readable{}, writable{}, large_file{};
    };

    Status finish_file_description(u16 id, const FileOpen& file);
    // The empty record of a held, unpublished description's name.
    fs::notify::Alias* name_description(u16 id);
    // Frees an allocated description that never got a reference.
    void discard_description(u16 id);
    // A failed publication may already have released and recycled the slot.
    [[nodiscard]] bool discard_description(u16 id, net::TcpStreamHandle expected);
    // Linux desktop ABI objects (desktop_objects.hpp, docs/modules/desktop-abi.md),
    // table state under ofd_table. A parking call registers the caller's wait
    // on the object's channel in the same hold as its check, so a producer's
    // wake (owed from before its commit) cannot fall between them.
    Result<DesktopHandle> create_desktop_object(DesktopKind kind, u64 initial = 0, bool semaphore = false);
    void discard_desktop_object(DesktopHandle handle);
    // EPOLL_CTL_ADD (1), DEL (2) and MOD (3) of (target, fd) in an epoll description.
    void tcp_poll_channel_changed(net::TcpStreamHandle stream, u64 channel);
    Status epoll_control(u16 epoll, u32 operation, u16 target, i32 fd, u32 events, u64 data, u64 tcp_channel = 0);

    struct EpollTimer
    {
        DesktopHandle handle{};
        u16 description{invalid_description};
    };

    [[nodiscard]] EpollTimer epoll_timer(u16 epoll, u32 generation, bool wall) const;

    // Copy a batch for inspection.
    Result<usize> epoll_registrations(u16 epoll, std::span<EpollEntry> output, EpollCursor* cursor = nullptr);

    struct ImmediateEpoll
    {
        std::array<u16, 8> counters{};
        bool timers{};
    };

    // A wait takes delivery order. Inspection cursors keep insertion order.
    Result<usize> epoll_registrations(
        u16 epoll,
        EpollSnapshot& output,
        EpollCursor* cursor = nullptr,
        ImmediateEpoll* immediate = nullptr
    );
    // A caller without a ticket already holds the description.
    [[nodiscard]] std::optional<PollSource> poll_source(u16 id, EpollTicket ticket = {}) const;
    [[nodiscard]] bool epoll_current(EpollTicket ticket) const;
    [[nodiscard]] u32 epoll_revision(u16 epoll) const;
    // The part of the revision that is an edge for the sets watching `epoll`.
    [[nodiscard]] u32 epoll_edges(u16 epoll) const;
    // A registration reported: EPOLLONESHOT disables it until EPOLL_CTL_MOD;
    // EPOLLET keeps the stamp of the reported readiness sample.
    void epoll_reported_entry(u16 epoll, u16 target, i32 fd, bool oneshot, bool edge, u64 stamp);
    void epoll_finish(u16 epoll, EpollTicket ticket, u64 sampled, bool reported, bool partial, u64 stamp);

    // timerfd (Linux timerfd_settime/gettime/read): times are sampled
    // in nanoseconds, `next` absolute (0 disarms). settime returns the previous
    // setting as (remaining, interval). read takes the expirations, would_block
    // with none; with `park` the caller's wait is registered on the timer's
    // channel and `wake_at` is the deadline its owner arms.
    struct TimerSetting
    {
        u64 remaining{}, interval{};
    };

    Result<TimerSetting> timerfd_settime(
        u16 description,
        TimerfdTime sample,
        u64 next,
        u64 interval,
        bool realtime = false
    );
    void timerfd_clock_changed();
    [[nodiscard]] Result<TimerSetting> timerfd_gettime(u16 description, TimerfdTime sample);
    Result<u64> timerfd_read(u16 description, TimerfdTime sample, bool park, u64& wake_at, WaitTicket& ticket);

    struct TimerfdReadiness
    {
        bool readable{};
        u64 next{};
        u64 stamp{};
    };

    [[nodiscard]] Result<TimerfdReadiness> timerfd_readiness(
        u16 description,
        TimerfdTime sample,
        DesktopHandle expected = {}
    );
    // signalfd: the mask a signalfd description selects (SIGKILL and SIGSTOP
    // never; the caller sanitizes).
    Status signalfd_set_mask(u16 description, SignalMask mask);
    [[nodiscard]] Result<SignalMask> signalfd_mask(u16 description) const;
    // A timerfd description's clock id; -1 for any other description.
    [[nodiscard]] i32 desktop_timer_clock(u16 description) const;
    // eventfd read and write (Linux eventfd_read/eventfd_write): would_block
    // when the counter is zero (read) or would pass its maximum (write); with
    // `park` the caller's wait is registered on the counter's channel instead.
    Result<u64> eventfd_read(u16 description, bool park);
    Status eventfd_write(u16 description, u64 value, bool park);

    struct EventfdReadiness
    {
        bool readable{}, writable{};
    };

    [[nodiscard]] Result<EventfdReadiness> eventfd_readiness(u16 description) const;

    // A descriptor keeps its eventfd slot live across the acquire.
    [[nodiscard]] EventfdReadiness borrowed_eventfd_readiness(DesktopHandle handle) const
    {
        const auto* counter = desktop_objects_.eventfd(handle);
        if (!counter)
        {
            return {};
        }
        const auto mask = std::atomic_ref<u32>{counter->readiness}.load(std::memory_order_acquire);
        return {bool(mask & 1), bool(mask & 2)};
    }

    Status record_lock(
        RecordLock& request,
        bool query,
        bool park,
        ProcessResources* files = nullptr,
        i32 fd = -1,
        u16 description = invalid_description
    );
    // flock(2) of the file `key` by `owner`: 1 LOCK_SH, 2 LOCK_EX, 8 LOCK_UN.
    // would_block on a conflict; with `park` the caller waits for its key.
    Status flock(u64 key, u16 owner, u32 operation, bool park);
    [[nodiscard]] usize desktop_live_objects() const;
    [[nodiscard]] usize flock_count() const;
    Result<DescriptorReservation> prepare_descriptor(u64 pid);
    Result<i32> create_pidfd(ProcessId pid, u32 target, u32 flags);
    Result<i32> create_child_events(ProcessId pid);
    Result<i32> create_job(ProcessId pid, bool kill_on_close);
    Status signal_job(ProcessId pid, i32 fd, u32 signal);
    Result<JobStatus> job_status(ProcessId pid, i32 fd);
    [[nodiscard]] JobStatus job_status(const OpenFileDescription& pinned) const;
    [[nodiscard]] JobStatus job_status(JobId job) const;

    [[nodiscard]] bool job_work_pending() const
    {
        return process_jobs_.pending();
    }

    struct JobDelivery
    {
        ProcessId pid;
        u8 signal;
        u32 sender_pid, sender_uid;
    };

    [[nodiscard]] std::optional<JobDelivery> take_job_signal();
    Result<PreparedPtyPair> prepare_pty_pair(u64 pid, u32 flags = 0);
    using PreparedPtyRead = private_pty::RawPtyTable<>::PreparedRead;
    // `timer_expired`: a retry after the reader's VTIME timer ran out.
    Result<PreparedPtyRead> prepare_pty_read(
        u16 description,
        usize count,
        bool timer_expired = false,
        private_pty::ReadTimer timer = {}
    );
    using PtyReadState = private_pty::RawPtyTable<>::ReadState;
    Result<PtyReadState> pty_read_state(u16 description, usize count, private_pty::ReadTimer timer = {}) const;
    Result<bool> pty_write_progress(u16 description, std::byte next) const;
    Result<usize> commit_pty_read(PreparedPtyRead& preview);
    // The previewed bytes from `offset` on, under the tty lock; 0 once stale.
    [[nodiscard]] usize preview_pty_read(
        const PreparedPtyRead& preview,
        std::span<std::byte> output,
        usize offset = 0
    ) const;
    // Prepares a PTY read and copies its plan into `staged` in one tty hold.
    // With a `preview` to fill, the bytes stay queued until commit_pty_read;
    // without one they are dequeued in that same hold (and the peers woken).
    Result<usize> stage_pty_read(
        u16 description,
        private_pty::Handle endpoint,
        usize count,
        bool timer_expired,
        private_pty::ReadTimer timer,
        std::span<std::byte> staged,
        std::optional<PreparedPtyRead>* preview,
        PtyReadState* blocked = nullptr
    );
    // A PTY read as prepare and preview (tty lock), copy-out (`copy`, no lock)
    // and commit (tty lock, revision check; spec 4.13). A commit another
    // reader or a writer overtook (busy) is prepared again. The last attempt
    // dequeues while it stages, so a read always progresses; before it, the
    // whole destination is checked again (`writable(count)`, which resolves
    // withheld pages), so a bad buffer fails EFAULT with the input kept. Only
    // a sibling thread unmapping the buffer between that check and the
    // copy-out still loses the bytes, as Linux's tty_read does (WP7a).
    static constexpr usize pty_read_attempts = 8;

    template <typename Copy, typename Writable>
    Result<usize> read_pty_prepared(
        u16 description,
        private_pty::Handle endpoint,
        usize count,
        bool timer_expired,
        private_pty::ReadTimer timer,
        Copy&& copy,
        Writable&& writable,
        PtyReadState* blocked = nullptr
    )
    {
        for (usize attempt = 0;; ++attempt)
        {
            const bool last = attempt + 1 == pty_read_attempts;
            if (last && !writable(count))
            {
                return Status::fault("PTY read destination is not writable");
            }
            std::array<std::byte, private_pty::RawPtyTable<>::queue_capacity> staged;
            std::optional<PreparedPtyRead> preview;
            auto size = stage_pty_read(
                description,
                endpoint,
                count,
                timer_expired,
                timer,
                staged,
                last ? nullptr : &preview,
                blocked
            );
            if (!size)
            {
                return size;
            }
            if (auto status = copy(std::span<const std::byte>{staged.data(), size.value()}); !status)
            {
                if (preview)
                {
                    preview->cancel();
                }
                return status;
            }
            if (last)
            {
                return size;
            }
            auto consumed = commit_pty_read(*preview);
            if (consumed && consumed.value() == size.value())
            {
                return size;
            }
            preview->cancel();
            if (consumed)
            {
                return Status::fault("PTY read commit took another size");
            }
            if (consumed.status().code() != StatusCode::busy)
            {
                return consumed;
            }
        }
    }

    // Keys may spuriously collide across pair generations. Retained handle and
    // wait-ticket validation must compare the complete generation separately.
    static constexpr u64 pty_wait_key(private_pty::Handle endpoint)
    {
        return (static_cast<u64>(endpoint.slot) << 1) | (endpoint.side == private_pty::Side::slave ? 1u : 0u);
    }

    Result<usize> read_pty_description(u16 description, std::span<std::byte> output);
    Result<usize> write_pty_description(u16 description, std::span<const std::byte> input);
    Result<private_pty::Readiness> pty_description_readiness(u16 description) const;
    Result<private_pty::Readiness> pty_readiness(private_pty::Handle endpoint) const;

    [[nodiscard]] private_pty::Audit pty_audit() const
    {
        return pty_transport_.audit();
    }

    // ptmx-style pairs (docs/modules/tty.md section 8). The devfs open path
    // (S6) binds a fresh provider-free description that holds exactly one
    // reference; each bound description owns one endpoint open, shared by dup,
    // fork and SCM_RIGHTS, and its final release retires that open.
    // bind_pty_multiplexer creates the pair (slave locked and dormant) and
    // returns the master endpoint; bind_pty_slave admits one more slave open.
    Result<private_pty::Handle> bind_pty_multiplexer(u16 description);
    Status bind_pty_slave(u16 description, private_pty::Handle slave);
    [[nodiscard]] Result<u32> pty_index(u16 description) const;
    Status set_pty_lock(u16 description, bool locked);
    // Each endpoint's open count equals the descriptions bound to it, outside
    // an unpublished prepared raw pair (whose opens precede publication).
    [[nodiscard]] Status terminal_audit() const;
    // Terminal device nodes (docs/modules/tty.md sections 2 and 3). open()
    // binds a fresh provider-free description holding exactly one reference;
    // every check precedes the first change, and the node is re-validated
    // here (index, generation, lock and liveness), never trusted. /dev/tty is
    // the caller's derived controlling terminal or no_device (ENXIO);
    // /dev/console never acquires; /dev/ptmx gives no_space (ENOSPC) when every
    // pair slot, raw pairs included, is in use; a /dev/pts/N open without
    // O_NOCTTY by a session leader without a terminal acquires an unowned,
    // readable slave (Linux tty_open_proc_set_tty).
    Result<TerminalOpenResult> open_terminal(ProcessId pid, u16 description, const TerminalOpenRequest& request);
    // The node a terminal description reports to fstat; not_terminal for raw
    // pairs and every other description.
    [[nodiscard]] Result<TerminalStatus> terminal_status(u16 description) const;
    // chmod and chown of a /dev/pts entry (owner or root; chown root only).
    Status change_pts_mode(fs::TerminalNode node, u32 mode, user::Credentials caller);
    Status change_pts_owner(fs::TerminalNode node, u32 uid, u32 gid, user::Credentials caller);
    // The entry a description bound to a ptmx slave names; not_terminal otherwise.
    [[nodiscard]] Result<fs::TerminalNode> pts_node(u16 description) const;

    [[nodiscard]] fs::TerminalNamespace& terminal_namespace()
    {
        return terminal_namespace_;
    }

    [[nodiscard]] const fs::TerminalNamespace& terminal_namespace() const
    {
        return terminal_namespace_;
    }

    // Each successful retain owns one reference, released exactly once. A pin
    // keeps the ID, backing node and pipe endpoint alive across fd close/reuse.
    Status retain_description(u16 id);
    // The locked phase of a release (spec 3.6) runs under ofd_table: the
    // reference, the slot and the pipe endpoint counts. The pipe and PTY
    // wakes follow, then the unlocked phase: provider, socket path, TCP, UDP
    // and shared-file releases, with no scheduler lock held.
    Status release_description(u16 id);
    // Drop a reference under ofd_table only if another external reference
    // remains. Otherwise the caller keeps it for a full release.
    [[nodiscard]] bool release_unless_last(u16 id);
    Status install_descriptor(ProcessResources& resources, i32 fd, u16 description, bool close_on_exec = false);
    Status close_descriptor(ProcessResources& resources, i32 fd);
    // A resident backend may decline before removing the slot.
    [[nodiscard]] std::optional<Status> try_close_descriptor(
        ProcessResources& resources,
        i32 fd,
        bool resident,
        bool linux
    );
    // Sample before taking descriptor locks: a sibling can retire on another CPU.
    [[nodiscard]] bool single_threaded(const ProcessControlBlock& process);
    // pin(fd) (spec 3.6): the description slot `fd` of `resources` names, read
    // under the files lock. `shared`: the caller's process may run another
    // thread (more than one live thread, or an unknown caller); the pin then
    // takes a reference under ofd_table, so a sibling's close cannot retire
    // the description before the pin goes. A single-threaded caller skips it:
    // only its own thread closes its slots. `required`: pin only that
    // description (an expectation's), taking no reference on another one.
    // Return the installation token from the same files-lock hold if requested.
    [[nodiscard]] PinnedDescription pin_descriptor(
        ProcessResources& resources,
        i32 fd,
        bool shared,
        std::optional<u16> required = std::nullopt,
        u64* installation = nullptr
    );

    // A slot reserved under the files lock between an open's path walk and its
    // publication (spec 4.13; Linux get_unused_fd_flags then fd_install): two
    // threads opening at once get different slots.
    struct DescriptorSlot
    {
        i32 fd{-1};
        u64 token{};

        [[nodiscard]] explicit operator bool() const
        {
            return fd >= 0 && token;
        }
    };

    Result<DescriptorSlot> reserve_descriptor_slot(ProcessResources& resources, i32 minimum = 0);
    Result<u16> reserve_open(ProcessResources& resources, DescriptorSlot& reserved, bool window_service);
    enum class DescriptorReference : u8
    {
        retain,
        transfer
    };

    // Transfer consumes the caller's reference only on success.
    Status install_reserved_descriptor(
        ProcessResources& resources,
        DescriptorSlot& slot,
        u16 description,
        bool close_on_exec = false,
        DescriptorReference reference = DescriptorReference::retain,
        const FileOpen* opening = nullptr
    );
    // Gives an unpublished reserved slot back; nothing else changes.
    void cancel_descriptor_slot(ProcessResources& resources, DescriptorSlot& slot);
    // Clears matching slots in [first, last] (close_range,
    // exec's close-on-exec pass) under the files lock, a batch at a time, and
    // releases each batch's descriptions after dropping the lock.
    Status close_descriptors(ProcessResources& resources, i32 first, i32 last, bool exec);
    Status close_descriptor_range(ProcessResources& resources, i32 first, i32 last);
    Status close_on_exec_descriptors(ProcessResources& resources);
    // Arms the calling thread's pipe read or write wait under the pipe lock
    // (spec 4.3 A1). Should the condition the caller saw have changed (data,
    // space, or the last peer gone), the wait is completed as ready at once,
    // so its owner re-evaluates on its next dispatch.
    // `needed`: the free bytes a write needs (its whole size when atomic).
    Result<WaitTicket> arm_pipe_wait(ThreadWaitReason reason, u16 pipe, usize needed = 1);
    // Serialized shutdown/exit cleanup. Consume every fd/cwd edge even when a
    // release fails; no memory lock spans provider or endpoint callbacks.
    [[nodiscard]] Status drain_resources(ProcessResources& resources);
    void drain_exiting_files(ProcessControlBlock& process);
    // Caller stops new workload/resource admission first. External description
    // pins/reservations remain owned and return busy; prior cleanup failure is sticky.
    [[nodiscard]] Status drain_all_resources();

    [[nodiscard]] ResourceDrainReport resource_drain_report() const
    {
        return resource_drain_report_;
    }

    [[nodiscard]] usize open_description_count() const;

    FilePages* file_pages() const
    {
        return pipe_pages_;
    }

    void bind_pipe_pages(user::native::NativePagePool& pool)
    {
        pipe_pages_ = &pool;
        wait_channels_.bind(pool);
    }

    Result<usize> pipe_size(u16 pipe, std::optional<u32> requested = {});
    Result<std::array<i32, 2>> create_pipe(
        ProcessResources& resources,
        bool close_on_exec = false,
        u32 status_flags = 0,
        u32 uid = 0,
        u32 gid = 0
    );
    Result<std::array<i32, 2>> create_unix_socketpair(
        ProcessResources& resources,
        bool close_on_exec = false,
        u32 status_flags = 0,
        UnixPeerCredentials credentials = {},
        bool datagram = false
    );
    // Serialized immediate pathname stream operations; credentials are snapshots
    // supplied by the checked POSIX service, never inferred from a later accept.
    Result<i32> create_unix_socket(
        ProcessResources& resources,
        bool close_on_exec = false,
        u32 status_flags = 0,
        bool datagram = false
    );
    enum class SocketProvider : u8
    {
        other,
        unix_socket,
        tcp,
        udp,
        route
    };

    auto& route_monitor()
    {
        return descriptions_.routes;
    }

    // Do not carry ofd_table into packet allocation or wake delivery.
    PinnedDescription next_route_listener(u16& cursor, u32 group)
    {
        const OfdTableLock::Guard table(ofd_table_);
        while (cursor < max_open_descriptions)
        {
            const u16 id = cursor++;
            auto* open = open_description(id);
            if (open && (open->route.groups & group) && open->references && open->references != ~usize{0})
            {
                ++open->references;
                return {*this, id, open, true};
            }
        }
        return {};
    }

    template <class Visit>
    void visit_route_sockets(Visit&& visit) const
    {
        const OfdTableLock::Guard table(ofd_table_);
        descriptions_.visit(
            [&](const auto& open)
            {
                if (open.route.socket)
                {
                    visit(open.route);
                }
            }
        );
    }

    [[nodiscard]] SocketProvider socket_provider(const ProcessResources& resources, i32 fd) const;
    [[nodiscard]] bool is_unix_socket(u16 description) const;
    Status reserve_unix_bind(u16 description, std::string_view name);
    void cancel_unix_bind(u16 description);
    Status bind_unix_socket(u16 description, fs::SocketPathReference&& binding, std::string_view name = {});
    Status bind_unix_abstract(u16 description, std::string_view name);
    Result<UnixName> unix_name(u16 description, bool peer) const;
    Result<UnixOptions> unix_options(
        u16 description,
        std::optional<u32> send = {},
        std::optional<u32> receive = {},
        std::optional<bool> pass = {},
        std::optional<bool> reuse = {}
    );
    Status shutdown_unix(u16 description, u32 how);
    Status connect_unix_socket(
        u16 description,
        const fs::SocketPathReference* target,
        UnixPeerCredentials credentials,
        std::string_view abstract,
        u64* wait_key = nullptr
    );
    Status listen_unix_socket(u16 description, usize backlog, UnixPeerCredentials credentials);
    Status connect_unix_socket(u16 description, const fs::SocketPathReference& target, UnixPeerCredentials credentials);
    Result<UnixAccept> prepare_unix_accept(
        ProcessResources& resources,
        u16 listener,
        bool close_on_exec = false,
        u32 status_flags = 0
    );
    [[nodiscard]] Result<UnixPeerCredentials> unix_peer_credentials(u16 description) const;
    [[nodiscard]] Result<UnixSocketReadiness> unix_socket_readiness(u16 description, bool linux_stream = false) const;
    [[nodiscard]] usize unix_endpoint_count() const;
    // Read-only COMMIT/final-drain proof; stdio/cwd remain valid until retirement.
    [[nodiscard]] Status shutdown_endpoint_status() const;
    Result<usize> send_unix_rights(
        ProcessResources& resources,
        i32 fd,
        std::span<const std::byte> payload,
        std::span<const i32> descriptors,
        bool nonblocking = false,
        UnixPeerCredentials sender = {},
        const fs::SocketPathReference* target = nullptr,
        std::string_view abstract = {},
        u64* wait_key = nullptr,
        const OpenFileDescription* expected = nullptr
    );
    Result<UnixReceive> prepare_unix_receive(
        ProcessResources& resources,
        i32 fd,
        std::span<std::byte> preview,
        usize descriptor_capacity,
        bool peek = false,
        bool close_on_exec = false,
        bool nonblocking = false,
        usize credential_capacity = ~usize{0},
        const OpenFileDescription* expected = nullptr
    );
    // Diagnostic collection has the same serialized ownership boundary as fd close.
    Status collect_unix_rights();
    Result<usize> read_pipe(u16 pipe, std::span<std::byte> out, bool nonblocking = false, bool reserve = false);

    Result<usize> try_read_stream_bytes(u16 pipe, std::span<std::byte> out)
    {
        return read_pipe_data(pipe, out, true, false, false);
    }

    void finish_splice(u16 pipe, usize consumed);
    Result<usize> write_pipe(
        u16 pipe,
        std::span<const std::byte> in,
        bool nonblocking = false,
        bool atomic_request = true,
        UnixPeerCredentials sender = {}
    );
    // A continuation preserves atomicity of the original request, not its suffix.
    Result<usize> write_pipe_fragment(
        u16 pipe,
        std::span<const std::byte> in,
        bool atomic_request,
        UnixPeerCredentials sender = {}
    );
    [[nodiscard]] Result<PipeReadiness> pipe_readiness(u16 pipe) const;
    Status block_current(ThreadWaitReason reason, u64 key);
    // Arms the calling thread's wait (spec 4.2). The caller has checked its
    // condition under the object's lock (today the kernel lock) and keeps
    // holding it: a wait whose reason is a wait channel is linked on
    // (reason, key) before this returns (spec 4.3 A1), and the owner first
    // drops whatever its previous wait left linked. Tokens never identify a
    // TCB address.
    Result<WaitTicket> register_current_wait(ThreadWaitReason reason, u64 key, WaitClass initial = WaitClass::unknown);

    // Only lifecycle and socket policy changes need a sweep outside channel delivery.
    static constexpr u32 review_owners = 1, review_udp = 2, review_tcp = 4;

    void request_wait_review(u32 sources)
    {
        if constexpr (smp::concurrent_locks)
        {
            wait_reviews_.fetch_or(sources, std::memory_order_release);
        }
        else
        {
            wait_reviews_.store(wait_reviews_.load(std::memory_order_relaxed) | sources, std::memory_order_release);
        }
        smp::return_work[0].post();
    }

    u32 take_wait_reviews()
    {
        if constexpr (smp::concurrent_locks)
        {
            return wait_reviews_.exchange(0, std::memory_order_acquire);
        }
        const auto sources = wait_reviews_.load(std::memory_order_acquire);
        wait_reviews_.store(0, std::memory_order_relaxed);
        return sources;
    }

    void post_group_work(const ProcessControlBlock& process)
    {
        smp::return_work[0].post();
        if (cpu_count_ > 1 && in_table(process))
        {
            for (const auto& owner : task_slot(process).on_cpu)
            {
                const auto cpu = owner.load(std::memory_order_acquire);
                if (cpu && cpu < cpu_count_)
                {
                    smp::return_work[cpu].post();
                }
            }
        }
    }

    // The owner continues in the same syscall, even if a wake beat cancellation.
    void cancel_current_wait(WaitTicket ticket)
    {
        static_cast<void>(complete_wait(ticket, WaitCompletion::cancelled));
        static_cast<void>(resume_current(smp::current_cpu()));
    }

    // The reasons whose waits wake_waiters completes, so their waits are
    // linked on their own channel when armed: child, pipe, console, PTY,
    // job-control and display/input device reads. Every other wait completes
    // by its ticket.
    [[nodiscard]] static constexpr bool channel_reason(ThreadWaitReason reason)
    {
        return reason == ThreadWaitReason::child || reason == ThreadWaitReason::pipe_read
               || reason == ThreadWaitReason::pipe_write || reason == ThreadWaitReason::console_read
               || reason == ThreadWaitReason::pty_read || reason == ThreadWaitReason::pty_write
               || reason == ThreadWaitReason::job_control || reason == ThreadWaitReason::device_read;
    }

    // Links the caller's pending wait on one more channel (spec 4.3 A3: a
    // poll links every watched channel, then checks readiness). False when
    // the poll cannot grow. A wait that completed
    // meanwhile needs no entry (true); a ticket that is not the caller's is
    // refused (false).
    bool watch_channel(WaitTicket ticket, ThreadWaitReason reason, u64 key);
    // Owner unlink (spec 4.3): drops the entries a thread's waits left
    // linked. The owner calls it once its wait is over, the quiescer for a
    // thread it retires. Takes the bucket locks: no task lock may be held.
    void release_wait_links(const ProcessControlBlock& process, const ThreadControlBlock& thread);
    // The thread running on `cpu`, once its wait is no longer pending.
    void settle_wait_links(smp::CpuId cpu);
    // Arms the deadline of the caller's pending wait (spec 4.6): keeps the
    // earlier of an existing deadline of the same wait and this one.
    bool arm_wait_deadline(WaitTicket ticket, u64 deadline, DeadlineAction action = DeadlineAction::timeout);
    // A process slot's earliest timer expiry; DeadlineHeap::never removes it.
    void set_process_deadline(usize process_slot, u64 deadline);
    // A pass shares this budget between waiting threads and process timers.
    static constexpr usize expiry_budget = 256;

    usize expire_deadlines(u64 now, std::span<u16, max_processes> processes)
    {
        return expire_batch(now, processes);
    }

    // Without the kernel lock only thread tickets can be serviced.
    void expire_wait_deadlines(u64 now)
    {
        static_cast<void>(expire_batch(now, {}));
    }

    // The earliest armed deadline, loaded without the lock.
    [[nodiscard]] u64 earliest_deadline() const
    {
        auto result = earliest_.load(std::memory_order_acquire);
        for (const auto& queue : timer_queues_)
        {
            const auto at = queue.head.load(std::memory_order_acquire);
            if (at < result)
            {
                result = at;
            }
        }
        return result;
    }

    [[nodiscard]] u64 deadline_of(u32 key);

    [[nodiscard]] WaitChannels& wait_channels()
    {
        return wait_channels_;
    }

    // Refused channel registrations.
    [[nodiscard]] u64 unqueued_waits() const
    {
        return unqueued_waits_.load(std::memory_order_relaxed);
    }

    // `source` names what made the wait ready; completed waits are counted by
    // the source their registration recorded.
    // Under the waiter's task lock: a completed parked waiter is queued (and
    // its CPU woken after the unlock); an armed one is queued by put_prev.
    // The wait's deadline goes with it.
    bool complete_wait(WaitTicket ticket, WaitCompletion completion, WakeSource source = WakeSource::thread);
    // The same for a waker that holds a lock its wakes must not kick under
    // (a futex bucket): the CPU a completed waiter was queued on joins
    // `kicks` instead of being woken; notify_cpus wakes them after unlocking.
    bool complete_wait(WaitTicket ticket, WaitCompletion completion, WakeSource source, u32& kicks);
    // Signal publication may have finished while another CPU completed this ticket.
    enum class WaitClaim : u8
    {
        won,
        completed,
        stale
    };

    // Return the winning completion under the same task lock as the claim.
    [[nodiscard]] WaitClaim claim_wait(WaitTicket ticket, WaitCompletion& completion, WakeSource source)
    {
        u32 kicks{};
        const auto claim = claim_wait(ticket, completion, source, kicks);
        notify_cpus(kicks);
        return claim;
    }

    [[nodiscard]] WaitClaim signal_wait(
        WaitTicket ticket,
        WaitCompletion cause = WaitCompletion::interrupted,
        WaitCompletion* winner = nullptr
    );
    void notify_cpus(u32 kicks);
    // Whether `ticket` is its thread's pending wait, read under its task lock.
    [[nodiscard]] bool wait_pending(WaitTicket ticket);

    // A futex move and timeout must agree on which happened first.
    template <typename Move>
    requires requires(Move move) { move(); }
    bool move_pending_wait(WaitTicket ticket, Move&& move)
    {
        if (ticket.index >= max_thread_slots)
        {
            return false;
        }
        auto& slot = slots_[ticket.index / max_threads_per_process];
        TaskGuard guard{slot};
        if (!pending_wait_locked(slot, ticket))
        {
            return false;
        }
        move();
        return true;
    }

    // How `ticket` stands while it is still `thread`'s latest wait: none while
    // the thread is blocked on it for `reason` (and `key`), else how it was
    // completed. No value: the wait was replaced, or the thread is parked for
    // something else. A waker without the kernel lock changes these fields
    // together under the task lock; read one by one they can show a wait
    // completed in between as a stale one.
    [[nodiscard]] std::optional<WaitCompletion> observe_wait(
        const ProcessControlBlock& process,
        const ThreadControlBlock& thread,
        WaitTicket ticket,
        ThreadWaitReason reason,
        std::optional<u64> key = std::nullopt
    ) const;
    // Sets the probe of a pending wait (spec 4.7 A5: a timed signal wait
    // reached its deadline) and queues a parked owner. Signal generators also kick an armed owner.
    bool probe_wait(WaitTicket ticket, bool kick_owner = false);
    // Under the kernel and signal gates, select a live native TID (lowest if unnamed).
    [[nodiscard]] ThreadId live_native_tid(const ProcessControlBlock& process, ThreadId requested = 0);
    [[nodiscard]] ThreadControlBlock* find_thread(ProcessId pid, ThreadId tid);
    [[nodiscard]] ThreadControlBlock* current_thread();
    // Spec 4.3 A2: unlinks the channel's entries a batch at a time under the
    // bucket lock and completes each one as ready after releasing it, until
    // the bucket holds no match. The caller holds the lock of the condition
    // it made true (today the kernel lock), never a task lock.
    void wake_waiters(ThreadWaitReason reason, u64 key, WakeSource source = WakeSource::thread);
    void wake_window_file(ModuleFileHandle file);

    // The serial of the last wake_waiters call per hashed channel, stored
    // before the channel's waiters are taken. A reader that samples it before
    // checking a readiness condition sees it move with every later commit of
    // that condition's producer (EPOLLET; collisions only report early).
    [[nodiscard]] u32 wake_sequence(ThreadWaitReason reason, u64 key) const
    {
        return wake_sequences_[wake_sequence_bucket(reason, key)].load(std::memory_order_acquire);
    }

    // Whether serial `wake` is later than `last`, by their age, which the
    // wrap of the counter does not disturb. The latest serial of a set of
    // channels only moves forward with a wake: a channel that leaves the set
    // can neither look like one nor hide one.
    [[nodiscard]] bool wake_follows(u32 wake, u32 last) const
    {
        const u32 now = wake_serial_.load(std::memory_order_acquire);
        return now - wake < now - last;
    }

    // The wakes producers owe between their commit and their wake_waiters
    // (spec 4.10: the poll audit counts readiness only when none is owed).
    [[nodiscard]] OwedWakes& owed_wakes()
    {
        return owed_wakes_;
    }

    [[nodiscard]] bool wake_owed(ThreadWaitReason reason, u64 key) const
    {
        return owed_wakes_.owed(static_cast<u8>(reason), key);
    }

    // Ready and timed-out waits completed so far, by wake source: the sum of
    // the per-CPU counters, each written only by its CPU.
    [[nodiscard]] u64 wakes(WakeSource source) const;
    // Native single-console input; descriptor possession never grants membership.
    Result<u32> claim_console(ProcessId target);
    Status revoke_console(u32 expected_epoch);
    Status flush_console(u32 expected_epoch);
    [[nodiscard]] bool console_authorized(ProcessId pid, u32 expected_epoch = 0) const;
    [[nodiscard]] Status console_read_authority(ProcessId pid, u32 expected_epoch = 0) const;
    [[nodiscard]] bool console_readable(ProcessId pid, u32 expected_epoch) const;
    // Lease authority and a blocking read of `count` bytes that would complete now.
    [[nodiscard]] bool console_read_ready(ProcessId pid, u32 expected_epoch, usize count) const;
    [[nodiscard]] Status shutdown_console_status() const;
    // Console reads are planned, copied by the caller, then committed, so a
    // failed copy-out consumes nothing. A plan that must wait gives would_block.
    Result<TerminalLdisc::ReadPlan> prepare_console_read(
        ProcessId pid,
        u32 expected_epoch,
        usize count,
        bool nonblocking
    );
    usize preview_console_read(const TerminalLdisc::ReadPlan& plan, std::span<std::byte> output, usize offset) const;
    Status commit_console_read(const TerminalLdisc::ReadPlan& plan);
    // The bounded fallback after overtaken commits (as the PTY read's last
    // attempt): plans, copies into `staged` and consumes in one tty hold, so
    // the read progresses; the caller's copy-out follows the dequeue.
    Result<usize> stage_console_read(
        ProcessId pid,
        u32 expected_epoch,
        usize count,
        bool nonblocking,
        std::span<std::byte> staged
    );
    // One ingress byte through the console line discipline. ISIG signals go to
    // the console outbox; echo stays in the ldisc for the runtime to emit.
    // `source` is the console's: interrupt once its UART line is bound.
    TerminalLdisc::Input console_input(char value, WakeSource source = WakeSource::thread);
    // Terminals (docs/modules/tty.md sections 1, 4 and 5). The console is
    // terminal 0; the runtime moves echo and output and drains the outbox.
    [[nodiscard]] Terminal* terminal(TerminalRef ref);
    [[nodiscard]] const Terminal* terminal(TerminalRef ref) const;
    // Every terminal's storage by index (0 console, 1 + slot), live or not,
    // for the outbox drain.
    static constexpr usize terminal_count = 1 + private_pty::RawPtyTable<>::pair_capacity;
    [[nodiscard]] Terminal& terminal_storage(usize index);

    [[nodiscard]] Terminal& console_terminal()
    {
        return console_terminal_;
    }

    // The terminals' lock, for the runtime's console output and outbox work
    // (memory only, never across a user copy).
    [[nodiscard]] TtyLock& tty_lock() const
    {
        return tty_lock_;
    }

    [[nodiscard]] const Terminal& console_terminal() const
    {
        return console_terminal_;
    }

    // Null unless somebody reads there and shows what is typed. Under tty and
    // the window lock: from here on every change calls `revoke` first.
    [[nodiscard]] PtyField* watch_pty(private_pty::Handle master, u64 generation, PtyField::Revoke revoke);
    // Enqueue under both locks, then deliver the returned wakes outside them.
    Result<u8> enqueue_pty_text(
        private_pty::Handle master,
        u64 generation,
        std::span<const std::byte> text,
        OwedWakeBatch& owed
    );
    void wake_pty(private_pty::Handle endpoint, u8 wakes);

    [[nodiscard]] Result<TerminalSubject> terminal_subject(u16 description) const;
    [[nodiscard]] std::optional<TerminalRef> controlling_terminal(const ProcessControlBlock& process) const;
    [[nodiscard]] TerminalJobFacts terminal_job_facts(ProcessId pid, TerminalRef ref) const;
    Status acquire_terminal(TerminalRef ref, ProcessControlBlock& caller, bool readable, AcquireMode mode);
    // Association checks of the running caller; they precede every copy-in.
    Status terminal_check(const TerminalSubject& subject, ConsoleControlOperation operation);
    Result<TerminalReply> terminal_control(const TerminalSubject& subject, const TerminalRequest& request);

    // Job-control wait key of a terminal: 0 for the console, 1 + slot for a PTY.
    [[nodiscard]] static constexpr u64 job_control_key(TerminalRef ref)
    {
        return ref.index;
    }

    // Trusted runtime ingress failure closes ownership before returning to userland.
    void abort_console_input();
    // Clears every CPU slot and moves queue entries off CPUs beyond the count;
    // the online set keeps only its configured CPUs.
    Status configure_cpus(usize cpu_count);
    // CPU 0 stays online; every online CPU must be configured. Entries already
    // queued on a CPU that goes offline stay there and are not stolen.
    Status set_online_cpus(u32 mask);
    // Hotplug: a configured secondary CPU leaves the online set and every
    // entry queued on it moves to an online queue (stale ones are dropped),
    // so no thread is lost or queued twice and nothing waits on it. Its
    // current slot stays until that CPU vacates it itself.
    Status offline_cpu(smp::CpuId cpu);
    // A configured CPU joins the online set again; it starts with its empty queue.
    Status online_cpu(smp::CpuId cpu);
    // A thread's own mask (sched_setaffinity), kept in its process slot's
    // thread_affinity word; every CPU for a TCB outside the slot table.
    [[nodiscard]] u16 thread_affinity(const ProcessControlBlock& process, const ThreadControlBlock& thread) const;
    // Stores a thread's own mask without any check (clone, fork, exec, reset).
    void store_thread_affinity(const ProcessControlBlock& process, const ThreadControlBlock& thread, u16 mask);

    // The CPUs a thread may run on: its process mask and its own.
    [[nodiscard]] u16 effective_affinity(const ProcessControlBlock& process, const ThreadControlBlock& thread) const
    {
        return static_cast<u16>(process.cpu_affinity_mask() & thread_affinity(process, thread));
    }

    // Whether the thread may run on `cpu`; CPU 0 also admits a thread whose
    // effective mask names no configured CPU (the select_cpu fallback).
    [[nodiscard]] bool thread_admits(
        const ProcessControlBlock& process,
        const ThreadControlBlock& thread,
        smp::CpuId cpu
    ) const;
    // A thread none of whose allowed CPUs is online gets every CPU back (its
    // thread mask resets) and is recorded once as broken affinity. Returns
    // whether it was reset. Every placement of a thread calls it first.
    bool repair_affinity(ProcessControlBlock& process, ThreadControlBlock& thread);
    // sched_setaffinity on a thread: invalid_argument when the process mask
    // and `mask` share no online CPU, else the thread mask becomes `mask`.
    Status set_thread_affinity(ProcessControlBlock& process, ThreadControlBlock& thread, u16 mask);
    // A live thread of a live process by its id alone (sched_*affinity name
    // threads by tid).
    [[nodiscard]] ThreadControlBlock* find_record(ThreadId tid);
    [[nodiscard]] ThreadControlBlock* find_thread_by_tid(ThreadId tid);
    // A hint for services outside the kernel lock: false once the thread or its process is on its way out.
    [[nodiscard]] bool thread_runs(ThreadId tid) const;
    // The thread record (live or exited) a handle names; null once its slot
    // was freed or holds another tid. Kernel lock held: the TCB fields are
    // read without the task lock, so a lock-free caller pins first.
    [[nodiscard]] ThreadControlBlock* thread_at(ThreadHandle handle);
    [[nodiscard]] const ThreadControlBlock* thread_at(ThreadHandle handle) const;

    // The PCB of the slot a thread index falls in, whatever its lifecycle.
    [[nodiscard]] ProcessControlBlock& slot_process(u32 index)
    {
        return slots_[index / max_threads_per_process].block();
    }

    // A thread's handle; invalid for a TCB outside the slot table.
    [[nodiscard]] static ThreadHandle handle_of(const ProcessControlBlock& process, const ThreadControlBlock& thread)
    {
        return {process.thread_index(thread), static_cast<u32>(thread.tid)};
    }

    // Pins the [live, zombie] process `pid` (spec 3.2); empty when none. The
    // lookup for a caller without the kernel lock.
    [[nodiscard]] ProcessPin pin(ProcessId pid);
    // The process slot holding `pid` in any lifecycle but free; side tables
    // indexed by process slot check their stored pid against it.
    [[nodiscard]] std::optional<usize> slot_of(ProcessId pid) const;
    // Whether a thread is queued on `cpu` (run queues hold handles).
    [[nodiscard]] bool queued_on(smp::CpuId cpu, ThreadRef ref) const;
    // Broken-affinity records not yet reported, oldest first; the ring keeps
    // the last 16, the count every one.
    [[nodiscard]] std::optional<AffinityBroken> take_affinity_broken();
    [[nodiscard]] u64 affinity_broken() const;

    // Once native userland started, the kernel tick and the preemption tick
    // place only kernel_thread records: native threads belong to the
    // runtime's step, which honors their thread masks.
    void set_native_userland(bool started)
    {
        native_userland_ = started;
    }

    [[nodiscard]] bool native_userland() const
    {
        return native_userland_;
    }

    // Round robin over the kernel_thread records allowed on `cpu`, after the
    // one it runs; dispatches the choice there.
    Result<ProcessId> schedule_kernel_thread_on_cpu(smp::CpuId cpu);

    [[nodiscard]] u32 online_cpus() const
    {
        return online_cpus_.load(std::memory_order_acquire);
    }

    // Per-CPU run queues are a mechanism; nothing enqueues implicitly, so a
    // thread woken while still on its CPU must be enqueued again by whoever
    // vacates that CPU (the native runtime enqueues every runnable thread that
    // is off-CPU on each step). The
    // caller serializes scheduler state, while each queue lock guards only its
    // ring, so no path ever holds two queue locks.
    // Succeeds without change when the thread is on a CPU or already queued.
    Status enqueue_thread(ProcessId pid, ThreadId tid);
    // Placement: the last CPU of a thread that has run, while it is online
    // and allowed; otherwise the allowed online CPU with the shortest queue, lowest id on a
    // tie; with no allowed CPU online, CPU 0, which is never offline. CPU 0
    // runs the entry only if the affinity names no configured CPU; otherwise
    // the entry waits there until a CPU it allows comes online and takes it.
    [[nodiscard]] smp::CpuId select_cpu(ProcessControlBlock& process, ThreadControlBlock& thread);
    // Pops this online CPU's queue, discarding stale entries and moving
    // entries the affinity no longer allows. An empty queue steals the oldest
    // eligible entry from the longest other online queue it can try-lock,
    // trying shorter victims next. The caller marks the result with mark_on_cpu.
    std::optional<ThreadRef> dequeue_thread(smp::CpuId cpu);
    // Dispatches exactly this thread on an online, vacant CPU, like
    // activate_thread, and refuses a thread running on another CPU.
    Status mark_on_cpu(ProcessId pid, ThreadId tid, smp::CpuId cpu);
    // Vacates the CPU; the thread returns to runnable unless it blocked or exited.
    Status clear_on_cpu(ProcessId pid, ThreadId tid, smp::CpuId cpu);

    [[nodiscard]] bool has_peer(smp::CpuId cpu) const
    {
        for (smp::CpuId source = 0; source < cpu_count_; ++source)
        {
            const auto& queue = run_queue(source);
            if (cpu_online(source) && !queue.empty()
                && queue.any([&](ThreadHandle handle) { return steal_eligible(handle, source, cpu); }))
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const SchedulerRunQueue& run_queue(smp::CpuId cpu) const
    {
        return run_queues_.get(cpu);
    }

    // Earlier deadlines win. A new local placement vetoes the final work check.
    [[nodiscard]] bool limit_turn(smp::CpuId cpu, const ThreadControlBlock& running, u64 start, u64& deadline) const
    {
        const auto& local = run_queue(cpu);
        if (cpu ? !has_peer(cpu) : local.empty() && (cpu_count_ == 1 || !has_peer(0)))
        {
            return true;
        }
        if (!local.empty() && local.preempts(running.fair_lag_ns))
        {
            return false;
        }
        if (deadline > start && deadline - start > contested_turn_ns)
        {
            deadline = start + contested_turn_ns;
        }
        return true;
    }

    // The queue path (spec 4.2). Every transition that leaves a thread
    // runnable off its CPU queues it under its task lock: completion of a
    // parked wait, put_prev, thread and process creation, continue, the
    // probe of an interruptible wait and the audit. Only user_process
    // threads are queued this way; kernel_thread records keep the policy
    // dispatch of Kernel::tick.
    struct Picked
    {
        ThreadRef ref{};
        bool probed{}; // Admitted blocked: its resume re-evaluates the wait.
    };

    // Takes the next thread for `cpu` and occupies the CPU with it: its own
    // queue first, then the longest other online queue it can try-lock.
    // Each entry is validated under its task lock against the queue it came
    // from; stale and superseded entries are dropped, one the affinity no
    // longer admits here is queued again. A runnable thread becomes running;
    // a probed one stays blocked until its resume completes the wait.
    std::optional<Picked> pick(smp::CpuId cpu);

    // Vacates this CPU (spec 4.2 put_prev): a running thread becomes
    // runnable and is queued if it may run, the CPU-slot pin is dropped and
    // on_cpu is released last.
    void put_prev(smp::CpuId cpu)
    {
        vacate_cpu_slot(cpu);
    }

    // The owner consumes the probe only when starting the recheck.
    void begin_probe(smp::CpuId cpu);
    // After a probed pick: whether the thread on `cpu` is runnable now (its
    // resume completed the wait); it then becomes running.
    bool resume_current(smp::CpuId cpu);
    // The owner's record of its wait when it parks (spec 4.7): the
    // interruptible class, and a probe when a pending signal already
    // interrupts it (the owner check at park). The thread runs on `cpu`.
    void settle_park(smp::CpuId cpu, WaitClass wait_class, bool probe);
    // Generation's view of a thread (spec 4.7): armed (on a CPU, its owner
    // will check at park), parked, or not waiting.
    enum class WaitView : u8
    {
        not_waiting,
        armed,
        parked,
    };

    struct WaitSnapshot
    {
        ProcessState state{ProcessState::exited};
        WaitView view{WaitView::not_waiting};
        WaitClass wait_class{};
        WaitTicket ticket{};
        ThreadWaitReason reason{};
        u64 key{};
        WaitCompletion completion{};
        bool active{};
        bool probed{};
        u32 continue_generation{};
        ThreadId tid{};

        [[nodiscard]] bool runnable() const
        {
            return state == ProcessState::running || state == ProcessState::runnable;
        }

        [[nodiscard]] bool live() const
        {
            return runnable() || state == ProcessState::blocked;
        }

        [[nodiscard]] std::optional<WaitCompletion> observe(
            WaitTicket expected,
            ThreadWaitReason channel,
            std::optional<u64> expected_key = std::nullopt
        ) const
        {
            if (!live() || ticket != expected || !ticket.generation)
            {
                return std::nullopt;
            }
            if (active
                && (view == WaitView::not_waiting || reason != channel || (expected_key && key != *expected_key)))
            {
                return std::nullopt;
            }
            return completion;
        }
    };

    [[nodiscard]] WaitSnapshot wait_snapshot(
        const ProcessControlBlock& process,
        const ThreadControlBlock& thread
    ) const;

    // Group transitions (spec 4.8). A claim is taken under the task lock: it
    // freezes the group (pick and enqueue refuse its threads), drops every
    // other thread's queue entry and names the CPUs that still run one of
    // them; the claimer then waits until none does (group_quiesce.hpp).
    enum class ClaimOutcome : u8
    {
        claimed,      // Frozen by this claim; `kick` names the CPUs to wait for.
        held,         // This claimer holds it already.
        exit_held,    // Another thread exits the group: return to the boundary.
        exec_held,    // Another exec runs; its commit exits this thread.
        exit_pending, // An exec runs: exit beats it (pending_exit is set).
        busy,         // `quiesced_only` and a thread of the group runs on a CPU.
        departed,     // No live process.
    };

    struct GroupClaim
    {
        ClaimOutcome outcome{ClaimOutcome::departed};
        u32 kick{};
        // An exit claim taken while a pending exit was already recorded: the
        // kill came first, so the group exits with its status (Linux
        // do_group_exit after SIGNAL_GROUP_EXIT).
        std::optional<ExitRequest> owed{};
    };

    // The claimer identity of a CPU that claims for no thread of the group
    // (its kernel loop, boot): above every task id and distinct per CPU, so
    // two such claims never take each other's for their own.
    [[nodiscard]] static constexpr ThreadId kernel_claimer(smp::CpuId cpu)
    {
        return max_task_id + 1 + (cpu < smp::max_cpus ? cpu : smp::max_cpus);
    }

    // `quiesced_only`: claim only when no other thread of the group is on a
    // CPU (a caller that must not wait), else busy and nothing changes.
    GroupClaim claim_transition(
        ProcessId pid,
        ThreadId claimer,
        GroupTransition kind,
        ExitRequest request = {},
        bool quiesced_only = false
    );
    // Lock-free: no thread of `pid` other than `claimer` runs on a CPU (the
    // on_cpu mirrors, loaded with acquire after each put_prev's release).
    [[nodiscard]] bool group_quiesced(ProcessId pid, ThreadId claimer) const;
    // The CPUs a thread of `pid` other than `claimer` runs on.
    [[nodiscard]] u32 group_cpus(ProcessId pid, ThreadId claimer) const;
    // An exec claim ends: the group thaws, and every other thread that may
    // run is queued again (exec failure, spec 4.8 unfreeze).
    void unfreeze(ProcessId pid, ThreadId claimer);
    void resume_vfork(ProcessId parent, ThreadId caller, ProcessId child);
    // Exec's commit check: a pending exit beats the exec; the claim becomes
    // an exit claim and the request is returned.
    [[nodiscard]] std::optional<ExitRequest> exec_superseded(ProcessId pid, ThreadId claimer);
    // A kill or fatal decision that must not wait (spec 4.8): pending_exit
    // with its status (SIGKILL overrides an earlier request), a probe on
    // every waiting thread and an entry for every parked one. Returns the
    // CPUs to kick; false-y when the process is not live.
    u32 request_group_exit(ProcessId pid, ExitRequest request);
    // A pending exit of `pid`, read under its task lock.
    [[nodiscard]] std::optional<ExitRequest> pending_exit(ProcessId pid);
    [[nodiscard]] bool exit_pending(ProcessId pid) const;
    // Returns once a completion another CPU was making in `process`'s waits is
    // whole: a reader without the task lock that saw half of one looks again.
    void settle_waits(const ProcessControlBlock& process) const;
    [[nodiscard]] bool frozen(ProcessId pid) const;
    [[nodiscard]] GroupTransition transition(ProcessId pid) const;
    // Fork publication (spec 4.12): under the task table, the parent's task
    // lock refuses a parent with a pending exit (the child is undone and the
    // call restarts); otherwise the child becomes runnable.
    Status publish_fork(ProcessId parent, ProcessId child, const PinnedDescription* control = nullptr);

    // The task table lock (rank 46): lineage, group enumeration, and signal
    // generation of the stop family and SIGCONT (spec 4.7).
    [[nodiscard]] TaskTableLock& task_table_lock()
    {
        return task_table_;
    }
    // The idle handshake, idle side (spec 4.2): publishes `cpu` idle, fences,
    // then loads the queue counts. `halt`: every queue is empty, and a push
    // from now on sees the flag and wakes this CPU. `own_work`: its own queue
    // holds entries; the flag is cleared and the caller picks again.
    // `steal_hint`: only other queues hold entries; the flag stays published
    // and the caller may try one more steal before it halts (a push to
    // another queue wakes that queue's CPU, not this one).
    enum class IdleCheck : u8
    {
        halt,
        own_work,
        steal_hint,
    };
    IdleCheck enter_idle(smp::CpuId cpu);

    void leave_idle(smp::CpuId cpu)
    {
        idle_[cpu].store(false, std::memory_order_relaxed);
    }

    [[nodiscard]] bool cpu_idle(smp::CpuId cpu) const
    {
        return idle_[cpu].load(std::memory_order_relaxed);
    }

    // A push asked an idle or busy CPU to reschedule. Hosted models can
    // consume the request without an interrupt controller.
    bool take_wake_request(smp::CpuId cpu)
    {
        return wake_requests_[cpu].exchange(0, std::memory_order_acquire) != 0;
    }

    // Repair audit (spec 4.10): a user thread that may run but is neither on
    // a CPU nor queued is queued (orphan_runnable); a blocked thread whose
    // registration completed becomes runnable (stuck_completed). Each repair
    // counts audit_repairs. Returns the repairs.
    usize audit_queues();
    // The poll part of the audit (spec 4.10): every parked poll waiter is
    // probed and queued, so that its owner re-evaluates readiness; one that
    // finds readiness no wake reported counts poll_audit_ready. Returns the
    // waiters probed.
    usize probe_poll_waiters();
    Status set_runnable(ProcessId pid);
    Status block_process(ProcessId pid);
    // Job-control overlay (job_control.inc). A stopped process keeps its
    // threads and waits; the runtime never enters it until it is continued.
    // Meanwhile enqueue_thread, stealing, mark_on_cpu and activate_thread
    // refuse it, and dequeue_thread discards an entry queued before the stop.
    // `signal` is in the process's own numbering. Stopping an already stopped
    // process succeeds without change; a zombie gives already_exists.
    Status stop_process(ProcessId pid, u8 signal);
    // Returns true when the process was stopped.
    bool continue_process(ProcessId pid);
    void consume_job_report(ProcessId pid, bool stop);
    // A scan of the slots' stop flags (spec 4.9).
    [[nodiscard]] u16 stopped_processes() const;
    [[nodiscard]] bool process_group_orphaned(ProcessId group, ProcessId ignored = 0) const;
    [[nodiscard]] bool process_group_has_stopped(ProcessId group) const;

    // Child-wait key of a process-group selector; pid keys stay below 2^32.
    [[nodiscard]] static constexpr u64 child_group_wait_key(ProcessId group)
    {
        return (u64{1} << 32) | group;
    }

    // The pipe_read channel of a UNIX listener's accept queue; pipe keys are
    // descriptions below 2^16.
    [[nodiscard]] static constexpr u64 unix_listener_wait_key(u16 description)
    {
        return (u64{1} << 16) | description;
    }

    // A connect watches both the full listener and the shared client.
    [[nodiscard]] static constexpr u64 unix_connect_wait_key(u16 description)
    {
        return (u64{2} << 16) | description;
    }

    // No-argument native services act for the thread of the calling CPU.
    [[nodiscard]] ProcessId current_pid() const
    {
        return current_pid(smp::current_cpu());
    }

    [[nodiscard]] ProcessId current_pid(smp::CpuId cpu) const;
    [[nodiscard]] ThreadId current_tid(smp::CpuId cpu) const;

    [[nodiscard]] usize cpu_count() const
    {
        return cpu_count_;
    }

    // CPU time (docs/modules/procfs.md): the time a thread occupies a CPU,
    // charged when it leaves. The clock is monotonic nanoseconds, readable on
    // every CPU without a lock; without one all times stay zero.
    using AccountingClock = u64 (*)() noexcept;

    void set_accounting_clock(AccountingClock clock)
    {
        accounting_clock_ = clock;
    }

    [[nodiscard]] u64 accounting_now() const
    {
        return accounting_clock_ ? accounting_clock_() : 0;
    }

    // Everything charged to a process, and to a CPU, up to now.
    [[nodiscard]] u64 process_cpu_ns(const ProcessControlBlock& process);
    // A zero tid selects the process, including its exited threads.
    [[nodiscard]] std::optional<u64> cpu_clock_ns(ProcessId pid, ThreadId tid, bool user_only);
    // Under the task's lock, as procfs reads the leader's name without the kernel lock.
    void name_thread(ProcessControlBlock& process, ThreadControlBlock& thread, std::string_view name);

    struct CpuTime
    {
        u64 busy_ns{};
        u64 idle_ns{};
    };

    [[nodiscard]] CpuTime cpu_time(smp::CpuId cpu) const;

    [[nodiscard]] u64 cpu_busy_ns(smp::CpuId cpu) const
    {
        return cpu_time(cpu).busy_ns;
    }

    struct TaskCounts
    {
        u32 live{}, runnable{};
    };

    [[nodiscard]] TaskCounts task_counts();
    void sample_load(u64 now, std::optional<u32> runnable = {});

    [[nodiscard]] std::array<u32, 3> load_average() const
    {
        std::array<u32, 3> result{};
        for (usize i = 0; i < result.size(); ++i)
        {
            result[i] = load_average_[i].load(std::memory_order_relaxed);
        }
        return result;
    }

    [[nodiscard]] u64 last_task_id() const
    {
        return published_id_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] u64 created_processes() const
    {
        return created_processes_;
    }

    // Processes in [live, zombie].
    [[nodiscard]] usize process_count() const
    {
        return processes().size();
    }

    [[nodiscard]] usize background_process_count() const;
    // The [live, zombie] process `pid`: indexed by its leader.
    // Kernel lock held; the PCB is unpinned, so a caller without the kernel
    // lock uses pin() instead. The caller's own process (the one this CPU's
    // slot names) needs no lock: its CPU-slot pin keeps it (spec 3.2 (b)), so
    // find and find_thread answer it, and its thread, without one.
    [[nodiscard]] ProcessControlBlock* find(ProcessId pid);
    [[nodiscard]] const ProcessControlBlock* find(ProcessId pid) const;
    // This CPU's slot when it names `pid`, else null.
    [[nodiscard]] const CpuSlot* own_slot(ProcessId pid) const;

    // The [live, zombie] processes in slot order. The PCBs never move; the
    // caller holds the kernel lock or the task table (spec 3.2 (c): neither
    // a reap nor a fork's publication runs while it is held).
    [[nodiscard]] ProcessRange processes()
    {
        check_lookup("SchedulerState::processes");
        return {slots_.data(), slots_.size(), occupied_slots()};
    }

    [[nodiscard]] ProcessRange processes_in(ProcessIndices pending)
    {
        check_lookup("SchedulerState::processes_in");
        return {slots_.data(), slots_.size(), pending};
    }

    [[nodiscard]] ConstProcessRange processes() const
    {
        check_lookup("SchedulerState::processes");
        return {slots_.data(), slots_.size(), occupied_slots()};
    }

    // Lock-free slot tests (spec 3.2): the visible process named `pid`, and
    // its slot's lifecycle (free when no slot names it). The PCB pointer is
    // valid only under a pin, the CPU slot or the task table; callers that
    // hold none use it only for state their own lock orders (the runtime's
    // signal records, under the signal gate).
    [[nodiscard]] const ProcessControlBlock* visible_process(ProcessId pid) const
    {
        const auto* slot = visible_slot(pid);
        return slot ? &slot->block() : nullptr;
    }

    [[nodiscard]] ProcessLifecycle lifecycle_of(ProcessId pid) const
    {
        const auto* slot = visible_slot(pid);
        return slot ? slot->state() : ProcessLifecycle::free;
    }

    // A lookup's protection: the task table on this CPU, else the kernel lock.
    void check_lookup(const char* site) const
    {
        if (!task_table_.owned_by_current_cpu())
        {
            smp::check_bkl(site);
        }
    }

    // What `cpu` runs: its caller binding, written by that CPU.
    [[nodiscard]] const CpuSlot& cpu_slot(smp::CpuId cpu) const
    {
        return cpu_slots_[cpu];
    }

    [[nodiscard]] CpuSchedulingStats cpu_stats(smp::CpuId cpu) const;
    [[nodiscard]] u64 total_dispatches() const;
    [[nodiscard]] u64 total_accounted_dispatches() const;
    [[nodiscard]] u8 cpu_usage_percent(smp::CpuId cpu) const;
    [[nodiscard]] u8 process_usage_percent(ProcessId pid) const;

private:
    Result<ProcessId> build_fork(ProcessId parent, bool publish, bool borrow);

    [[nodiscard]] static bool thread_running_on_other_cpu(const ThreadControlBlock& thread, smp::CpuId cpu)
    {
        return thread.on_cpu != no_cpu && thread.on_cpu != cpu;
    }

    [[nodiscard]] bool cpu_online(smp::CpuId cpu) const
    {
        return cpu < cpu_count_ && (online_cpus() & (1u << cpu)) != 0;
    }

    // Drops the thread's queue entry, if any.
    void forget_queued(const ProcessControlBlock& process, ThreadControlBlock& thread);
    // Whether a queue may hold the thread (caller holds its task lock): not
    // frozen; a pending exit in any state; otherwise not stopped, and
    // runnable or probed.
    [[nodiscard]] static bool may_queue(const ProcessSlot& slot, const ThreadControlBlock& thread);

    // processes() without the kernel-lock check, for the scheduler's own walks.
    [[nodiscard]] ProcessRange process_range()
    {
        return {slots_.data(), slots_.size(), occupied_slots()};
    }

    [[nodiscard]] ConstProcessRange process_range() const
    {
        return {slots_.data(), slots_.size(), occupied_slots()};
    }

    // The [live, zombie] slot holding `pid`; null otherwise. Only a pin or
    // the kernel lock keeps the slot from being reaped and reused after.
    [[nodiscard]] ProcessSlot* visible_slot(ProcessId pid);
    [[nodiscard]] const ProcessSlot* visible_slot(ProcessId pid) const;
    // A free slot for a new process: the next free one after the last
    // allocation, so slot order follows creation order until it wraps.
    [[nodiscard]] ProcessSlot* claim_process_slot();
    // Reaped: the slot is freed now, or by the last unpin.
    void release_process_slot(ProcessSlot& slot);
    // Clears an exited sibling's slot (exec): it holds no resource any more.
    void free_thread_slot(ProcessControlBlock& process, ThreadControlBlock& thread);
    // Another bank of TCBs; its first slot, or null at the limit or without memory.
    ThreadControlBlock* grow_threads(ProcessControlBlock& process);
    // Whole pages for a process: its block, more threads or wait links. Zero without memory.
    uptr allocate_run(usize pages);
    void release_run(uptr base, usize pages);
    void vacate_cpu_slot(usize cpu);
    void occupy_cpu(smp::CpuId cpu, ProcessControlBlock& process, ThreadControlBlock& thread);

    // The task-lock layer (spec 4.2). `task_slot` names the slot of a PCB in
    // the table; callers of the *_locked functions hold that slot's task lock.
    // A transition that queues a thread wakes the chosen CPU after unlocking.
    static void settle_user_locked(ProcessControlBlock& process, const ThreadControlBlock* selected, u64 now);

    [[nodiscard]] ProcessSlot& task_slot(const ProcessControlBlock& process)
    {
        return slots_[process.process_slot_];
    }

    [[nodiscard]] bool in_table(const ProcessControlBlock& process) const
    {
        return process.process_slot_ < slots_.size() && slots_[process.process_slot_].pcb == &process;
    }

    void install_thread(ProcessControlBlock& process, ThreadControlBlock& slot, const ThreadControlBlock& created);
    // Queues `thread` on an online CPU its affinity admits, unless it is
    // queued already or may not run; returns the CPU it was pushed to, or
    // no_cpu. Wake that CPU with notify_cpu after the unlock. `requeue`
    // places an entry again (offline, affinity) whatever its process kind.
    smp::CpuId enqueue_locked(ProcessSlot& slot, ThreadControlBlock& thread, bool requeue = false, bool ipc = false);
    [[nodiscard]] smp::CpuId select_from(const ThreadControlBlock& thread, u32 allowed) const;
    // Where a woken thread goes instead of `last` while that CPU is busy: an
    // idle CPU of `allowed` with an empty queue, or else still `last`.
    [[nodiscard]] smp::CpuId spare_cpu(smp::CpuId last, u32 allowed) const;
    // Pops every entry of `cpu`'s queue and places the live ones again.
    void drain_queue(smp::CpuId cpu);
    void notify_cpu(smp::CpuId cpu);
    void set_queued_locked(ProcessSlot& slot, ThreadControlBlock& thread, smp::CpuId cpu);
    void set_on_cpu_locked(ProcessSlot& slot, ThreadControlBlock& thread, smp::CpuId cpu);
    void forget_queued_locked(ProcessSlot& slot, ThreadControlBlock& thread);
    void occupy_locked(smp::CpuId cpu, ProcessSlot& slot, ThreadControlBlock& thread);
    // Caller holds the thread's task lock: its wait deadline goes (the
    // deadline lock nests above the task lock).
    void forget_wait_deadline_locked(u32 index);
    // Links a pending wait of thread slot `index` on (reason, key) and records
    // the handle for unlink by the owner or its quiescer.
    bool link_wait(WaitTicket ticket, ThreadWaitReason reason, u64 key);
    WaitLinkPage* grow_links(WaitLinks& links);
    void release_link_pages(WaitLinkPage* pages);
    void release_wait_links(u32 index);
    void publish_earliest_locked();
    [[nodiscard]] static ThreadControlBlock* pending_wait_locked(ProcessSlot& slot, WaitTicket ticket);
    void wake_linked(WaitHashTicket item, WakeSource source, u32& kicks);
    void count_wake(WakeSource source);
    [[nodiscard]] bool steal_eligible(ThreadHandle handle, smp::CpuId victim, smp::CpuId cpu) const;
    // The CPU 0 fallback of select_cpu admits a thread whose affinity names no configured CPU.
    [[nodiscard]] bool affinity_admits(const ProcessControlBlock& process, smp::CpuId cpu) const;

    [[nodiscard]] bool affinity_admits(
        const ProcessControlBlock& process,
        const ThreadControlBlock& thread,
        smp::CpuId cpu
    ) const
    {
        return thread_admits(process, thread, cpu);
    }

    [[nodiscard]] bool eligible_on(ThreadHandle handle, smp::CpuId queue, smp::CpuId cpu) const;
    Result<ProcessId> create_process_with_pid(ProcessId pid, std::string_view name, arch::CpuContext initial_context);
    Result<ProcessSlot*> prepare_process(
        ProcessId pid,
        std::string_view name,
        arch::CpuContext initial_context,
        ProcessResources* parent = nullptr
    );
    Status inherit_descriptors(ProcessResources& parent, FileDescriptorTable& child);
    [[nodiscard]] Result<ThreadId> pick_next_thread(ProcessControlBlock& process, ThreadId current, smp::CpuId cpu);
    [[nodiscard]] u16 configured_cpu_mask() const;

    void initialize_resources(ProcessResources& resources);
    void release_resources(ProcessResources& resources);
    Status consume_resources(ProcessResources& resources);
    void record_resource_failure(Status status, i32 fd, u16 description, usize mount_id, bool cwd);
    Status begin_process_exit(ProcessId pid);
    [[nodiscard]] const ProcessControlBlock* session_process(ProcessId task) const;
    Status finish_process(ProcessId pid, i32 code, u8 signal);
    void change_process_group(ProcessControlBlock& process, ProcessId group);
    void wake_job_waiters(const ProcessControlBlock& process);
    void close_job_control(JobId id);
    void release_job_control(JobId id);
    void leave_process_job(ProcessControlBlock& process);
    [[nodiscard]] ProcessControlBlock* console_caller();
    void retire_console_process(ProcessId pid);
    void cancel_console_epoch(u32 epoch);
    void reset_console_terminal();
    void hangup_console(u32 epoch);
    void hangup_exiting_leader(ProcessControlBlock& process);
    void remember_hangup(ProcessId leader, ProcessId foreground, u16 terminal);
    void clear_association(TerminalRef ref, Terminal& target, PtyNotification& notice);
    bool live_recipient(ProcessId session, ProcessId group, ProcessId leaving = 0);
    struct PtyDeparture;
    void leave_pty_group(const ProcessControlBlock& process, PtyNotification& notice);
    void revoke_pty(TerminalRef ref, PtyNotification& notice);
    PtyField pty_field_{};
    [[nodiscard]] tty::Termios console_read_termios() const;
    // Under the tty lock: owes the channels wake_pty(endpoint, wakes) wakes.
    static void owe_pty(OwedWakeBatch& owed, private_pty::Handle endpoint, u8 wakes);
    Status pty_terminal_check(const TerminalSubject& subject, ConsoleControlOperation operation);
    void terminal_changed(TerminalRef ref);
    Result<private_pty::Handle> bind_pty_multiplexer(u16 description, u32 uid, u32 gid);
    private_pty::RawPtyTable<> pty_transport_{}; // One stable table; handles never cross scheduler domains.
    mutable TtyLock tty_lock_{};
    ConsoleInputLease console_input_{};

    // Completed waits by CPU and source, each row written by its CPU.
    struct alignas(64) WakeCounts
    {
        std::array<std::atomic<uptr>, wake_source_count> counts{};
    };

    std::array<WakeCounts, smp::max_cpus> wakes_{};
    // The idle handshake: a CPU's idle flag, and the wake a pusher owes it.
    std::array<std::atomic<bool>, smp::max_cpus> idle_{};
    std::array<std::atomic<u32>, smp::max_cpus> wake_requests_{};
    Terminal console_terminal_{};
    fs::TerminalNamespace terminal_namespace_{};
    [[nodiscard]] bool pipe_has_endpoint(u16 pipe, bool writable) const;
    friend class UnixReceive;
    friend class UnixAccept;
    friend class DescriptorReservation;
    friend class PreparedPtyPair;
    Result<u16> claim_description_locked(
        const OpenFileDescription& description,
        bool window_service = false,
        bool pinned = false
    );
    Result<u64> next_descriptor_token();
    Status validate_descriptor_reservation(const DescriptorReservation& operation);
    Status cancel_descriptor_reservation(DescriptorReservation& operation);
    i32 publish_descriptor_reservation(
        DescriptorReservation& operation,
        OpenFileDescription description,
        bool close_on_exec
    );
    [[nodiscard]] bool canonical_unix_description(u16 id) const;
    Result<usize> read_pipe_data(u16 pipe, std::span<std::byte> out, bool nonblocking, bool reserve, bool rights);
    [[nodiscard]] usize unix_read_count(u16 pipe, usize requested, u16& record) const;
    Status release_unix_record(UnixRightsRecord record);
    Status finish_pipe_close(u16 pipe);
    void consume_unix_bytes(u16 pipe, usize count, u16 record);
    // Under the pipe lock: consumes the bytes and returns the rights record
    // they completed, detached, for release after the lock is dropped.
    UnixRightsRecord consume_unix_bytes_locked(u16 pipe, usize count, u16 record);
    // Claims unused pipe buffers (under ofd_table, each reset under its lock).
    Status claim_pipes(std::span<u16> claimed);
    Status claim_pipes_locked(std::span<u16> claimed);
    Status install_endpoints(
        ProcessResources& resources,
        std::span<DescriptorSlot> slots,
        std::span<const u16> descriptions,
        bool close_on_exec
    );
    // Gives back a claimed buffer no description counts yet.
    void unclaim_pipe(u16 pipe);
    Result<usize> commit_unix_receive(UnixReceive& receive);
    void cancel_unix_receive(UnixReceive& receive);
    enum class UnixEndpointState : u8
    {
        unbound,
        binding,
        bound,
        listening,
        connected
    };

    struct UnixEndpoint
    {
        bool used{};
        u64 generation{};
        u16 description{invalid_description};
        UnixEndpointState state{UnixEndpointState::unbound};
        std::optional<fs::SocketPathReference> binding{};
        UnixPeerCredentials listen_credentials{}, peer_credentials{};
        UnixName local_name{}, peer_name{};
        bool owns_abstract{};
        UnixEndpointHandle destination{};
        std::array<UnixName, max_unix_records> senders{};
        std::array<UnixPeerCredentials, max_unix_records> identities{};
        usize backlog{}, pending_count{};
        std::array<u16, max_unix_backlog> pending{};
        u64 accept_token{};
    };

    [[nodiscard]] UnixEndpoint* unix_endpoint(u16 description);
    [[nodiscard]] const UnixEndpoint* unix_endpoint(u16 description) const;
    [[nodiscard]] bool unix_socket_locked(u16 description) const;
    [[nodiscard]] Status validate_unix_bind(u16 description) const;
    [[nodiscard]] const OpenFileDescription* listener_description_locked(const UnixEndpoint& queue) const;
    Result<UnixEndpointHandle> reserve_unix_endpoint();
    Result<UnixEndpointHandle> datagram_target(const fs::SocketPathReference* target, std::string_view abstract) const;
    const OpenFileDescription* datagram_peer(UnixEndpointHandle handle) const;
    Status release_unix_endpoint(UnixEndpointHandle handle);
    Status release_unix_pending(u16 child);
    Result<i32> commit_unix_accept(UnixAccept& operation);
    void cancel_unix_accept(UnixAccept& operation);
    // Without a process the caller is the kernel.
    [[nodiscard]] u32 caller_uid() const;
    WaitClaim claim_wait(WaitTicket ticket, WaitCompletion& completion, WakeSource source, u32& kicks);

    // The slots of a table that caller may claim, the lowest free one first.
    [[nodiscard]] usize claimable(usize capacity, usize reserved, u32* charge = nullptr) const
    {
        const auto uid = caller_uid();
        const bool system = user::is_system_uid(uid);
        if (charge)
        {
            *charge = system ? 0 : uid;
        }
        return system ? capacity : capacity - reserved;
    }

    // Under ofd_table. Claims take the lowest free slot, so a claimed slot's
    // index is how many others were in use: the highest gives the peak.
    struct TableUse
    {
        usize peak{}, refused{};

        void claimed(usize slot)
        {
            if (slot >= peak)
            {
                peak = slot + 1;
            }
        }
    };

    TableUse description_use_{}, endpoint_use_{}, pipe_use_{};
    std::atomic<usize> rights_in_flight_{}; // Used rights records of all pipes.
    std::array<UnixEndpoint, max_unix_endpoints> unix_endpoints_{};
    u32 next_abstract_{};
    Status autobind_locked(UnixEndpoint& endpoint);
    u64 next_unix_endpoint_generation_{1};
    user::native::NativePagePool* pipe_pages_{};
    u64 next_pipe_inode_{1};
    usize pipe_charge(u32 uid) const;
    Status prepare_pipe_pages(PipeBuffer& buffer, usize count);
    void trim_pipe_pages(PipeBuffer& buffer);
    std::array<PipeBuffer, max_process_pipes> pipes_{};
    // A slot's first page, allocated when it is first claimed and then kept:
    // claims take the lowest free slot, so this is the peak use.
    std::array<std::byte*, max_process_pipes> pipe_rings_{};
    mutable std::array<PipeLock, max_process_pipes> pipe_locks_{};
    DescriptionStore descriptions_{};
    mutable OfdTableLock ofd_table_{};
    RecordLocks record_locks_{};
    DesktopObjects desktop_objects_{}; // Under ofd_table.

    struct ChannelWatches
    {
        EpollChannel* head{};
        std::atomic<bool> interested{};
    };

    struct EpollWakes
    {
        std::array<u64, max_epoll_objects> keys;
        u32 mask{};
        void add(DesktopHandle handle, OwedWakeBatch& owed);
        void send(SchedulerState& scheduler, WakeSource source = WakeSource::thread);
    };

    void announce_channel(ThreadWaitReason reason, u64 key, WakeSource source);
    void link_epoll_channel(u16 id, usize side, ThreadWaitReason reason, u64 key);
    void link_unix_channels(u16 id, const OpenFileDescription& open);
    void expire_timer(u16 id, TimerfdObject& timer, u64 now, bool setting = false);
    Status release_slow(u16 id);
    void announce_counter(
        u16 description,
        const EventfdObject& counter,
        u32 event,
        EpollWakes& wakes,
        OwedWakeBatch& owed
    );
    void watch_epoll(EpollRegistration& node, const OpenFileDescription& open, bool added, u64 tcp_channel);
    [[nodiscard]] usize epoll_chain(u16 from, bool up, u16 stop);
    static constexpr usize wake_sequence_buckets = 256;

    [[nodiscard]] static constexpr usize wake_sequence_bucket(ThreadWaitReason reason, u64 key)
    {
        u64 mixed = (key ^ (key >> 29) ^ (u64{static_cast<u8>(reason)} << 56)) * 0x9e3779b97f4a7c15ULL;
        return static_cast<usize>(mixed >> 56) % wake_sequence_buckets;
    }

    std::array<ChannelWatches, wake_sequence_buckets> channel_watches_{};
    std::atomic<u32> wake_serial_{};
    std::array<std::atomic<u32>, wake_sequence_buckets> wake_sequences_{}; // Last serial, lock-free.
    // A description's contribution to its pipes' endpoint counts, under
    // ofd_table and the pipe locks: `delta` +1 at its first reference, -1 at
    // its last release.
    void count_pipe_endpoints(const OpenFileDescription& description, int delta);
    // The pipe endpoint counts against a scan of the table (debug kernels; a
    // difference counts audit_repairs and the scan wins).
    [[nodiscard]] bool pipe_endpoint_audit(u16 pipe, bool writable) const;

    // Rights records in the pipes (SCM_RIGHTS in flight), summed from the
    // per-pipe counts: the collection runs only while some are (spec 4.13).
    [[nodiscard]] usize rights_in_flight() const
    {
        return rights_in_flight_.load(std::memory_order_acquire);
    }

    struct ClosedDescriptor;
    // A slot cleared under the files lock: the TCP close notice, then the release.
    Status retire_closed_slot(ProcessResources& resources, i32 fd, u16 description);
    u64 next_unix_receive_token_{1}; // ABI58 diagnostic name; shared by UNIX receive, TCP accept and fd installation.
    usize active_unix_receives_{};   // Shutdown admission waits for prepared resource owners.
    usize active_descriptor_reservations_{};
    bool collecting_unix_rights_{};
    IdentityRetirement retirement_{};
    net::NativeUdpService* native_udp_service_{};
    net::NativeTcpStreamService* native_tcp_service_{};
    user::native::SharedMemoryFiles* shared_memory_files_{};
    bool shutdown_admission_closed_{};
    ResourceDrainReport resource_drain_report_{};
    // A release's failure record (record_resource_failure): free calls of
    // several CPUs release descriptions at once (WP7a). Unranked leaf.
    smp::SpinLock resource_failure_lock_{};
    ProcessResources boot_resources_{};
    SchedulingMode mode_{SchedulingMode::round_robin};
    // Process slots never move or compact (task_table.hpp). Slot allocation
    // and release hold task_table, then the slot's task lock.
    mutable TaskTableLock task_table_{};
    ChildLinks<max_process_children> children_{};
    ProcessCharges process_charges_{};
    memory::TaskRuns process_runs_{};
    bool frame_backed_{};
    ProcessRows fields_{};
    PrepareFields prepare_fields_{};
    usize field_count_{};
    smp::SpinLock fields_lock_{};
    Status allocate_block(ProcessSlot& slot, ProcessId pid, std::string_view name);
    void release_block(u16 slot, ProcessControlBlock* block);
    TaskDirectory directory_{};
    TaskBits<max_processes> orphans_{};

    void track_orphan(const ProcessControlBlock& process)
    {
        orphans_.set(
            process.process_slot(),
            process.pid() != user_init_pid && !process.parent_pid() && process.departed()
        );
    }

    TaskBits<max_processes> staged_forks_{};
    ProcessJobs process_jobs_{};

    [[nodiscard]] ProcessIndices occupied_slots() const
    {
        return directory_.occupied();
    }

    std::array<ProcessSlot, max_processes> slots_{};
    usize next_slot_{};
    friend struct SchedulerIdentityTestAccess;
    u64 next_task_id_{2};
    std::atomic<u32> published_id_{};
    std::atomic<u32> load_period_{};
    std::array<u64, 3> load_fixed_{};
    std::array<std::atomic<u32>, 3> load_average_{};
    u64 next_address_space_id_{1};
    usize cpu_count_{1};
    std::array<CpuSlot, smp::max_cpus> cpu_slots_{};
    AccountingClock accounting_clock_{};
    u64 created_processes_{};

    // CPU 0 (configuration and the hotplug turn) is its single writer, by
    // store; selection on every CPU loads it without a lock (spec 6.6).
    std::atomic<u32> online_cpus_{1};
    smp::PerCpu<SchedulerRunQueue> run_queues_{};
    // The broken-affinity ring: written under a thread's task lock on any
    // CPU, drained by CPU 0; affinity_lock_ (a leaf) orders the writers.
    std::array<AffinityBroken, 16> affinity_broken_{};
    u64 affinity_broken_total_{}, affinity_broken_taken_{};
    mutable smp::RankedSpinLock<smp::LockRank::affinity_report> affinity_lock_{};
    bool native_userland_{};
    // Wait channels and the entries each thread slot's waits linked there
    // (written by the owner, or by the quiescer of a thread it retires).
    WaitChannels wait_channels_{};
    OwedWakes owed_wakes_{};

    std::atomic<u32> unqueued_waits_{}, wait_reviews_{};
    // Deadlines (spec 4.6): the heap, the wait each thread key belongs to,
    // and the earliest deadline for lock-free checks.
    DeadlineLock deadline_lock_{};
    DeadlineTree deadlines_{};
    using TimerLock = smp::RankedSpinLock<smp::LockRank::timer_queue>;

    struct alignas(64) TimerQueue
    {
        TimerLock lock{};
        DeadlineTree tree{};
        DeadlineWord head{~u64{0}};

        bool publish()
        {
            const auto previous = head.load(std::memory_order_relaxed);
            const auto next = tree.root() ? tree.root()->minimum : ~u64{};
            if (previous != next)
            {
                head.store(next, std::memory_order_release);
            }
            return next < previous;
        }
    };

    // Slot assignment survives both migration and CPU removal.
    std::array<TimerQueue, smp::shared_smp_state ? smp::max_cpus : 1> timer_queues_{};
    usize next_timer_queue_{};
    usize expire_batch(u64 now, std::span<u16> processes);
    std::array<DeadlineTree::Node, max_processes> timers_{};

    u64 first_deadline() const
    {
        return deadlines_.root() ? deadlines_.root()->minimum : ~u64{};
    }

    ThreadControlBlock& indexed_thread(u32 index)
    {
        return slots_[index / max_threads_per_process].block().thread_slot(index % max_threads_per_process);
    }

    DeadlineWord earliest_{~u64{0}};
};

template <SchedulerPolicy Policy = RoundRobinPolicy>
class BasicScheduler final : public SchedulerState
{
public:
    BasicScheduler() = default;

    explicit BasicScheduler(Policy policy)
        : policy_(std::move(policy))
    {
    }

    void set_policy(Policy policy)
    {
        policy_ = std::move(policy);
    }

    [[nodiscard]] const Policy& policy() const
    {
        return policy_;
    }

    Result<ProcessId> schedule_next()
    {
        return schedule_next_on_cpu(0);
    }

    Result<ProcessId> schedule_next_on_cpu(smp::CpuId cpu)
    {
        if (shutdown_admission_closed())
        {
            return Status::denied("scheduler shutdown admission is closed");
        }
        if (cpu >= cpu_count())
        {
            return Status::invalid_argument("scheduler cpu id out of range");
        }
        if (native_userland())
        {
            return schedule_kernel_thread_on_cpu(cpu);
        }
        return dispatch_selected(cpu, policy_.pick_next(processes(), current_pid(cpu), cpu));
    }

private:
    [[no_unique_address]] Policy policy_{};
};

using Scheduler = BasicScheduler<RoundRobinPolicy>;
static_assert(max_unix_endpoints == unix_pathname_endpoint_capacity);
static_assert(max_unix_backlog == unix_pathname_backlog_capacity);
static_assert(SchedulerPolicy<RoundRobinPolicy>);
static_assert(!std::is_polymorphic_v<Scheduler>);
static_assert(
    fs::pts_capacity == private_pty::RawPtyTable<>::pair_capacity,
    "every PTY pair slot has one /dev/pts entry"
);
static_assert(
    std::is_same_v<private_pty::RawPtyTable<>::SlaveTerminal, Terminal>,
    "every kernel PTY slave is a Terminal with the kernel line discipline"
);

} // namespace ok::sched
