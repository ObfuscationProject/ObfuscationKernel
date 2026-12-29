#pragma once

#include "ok/abi/linux_profile_data.hpp"
#include "ok/memory/kernel_entry_stack_pool.hpp"
#include "ok/sched/scheduler.hpp"

#include <optional>

namespace ok::user::native
{
// One backend invocation per active lease epoch. Both observers consume its final
// private active-view capability before the runtime deactivates the view.
class BackendCapture final : private NonCopyable
{
public:
    using Pool = memory::KernelEntryStackPool;
    using Lease = memory::KernelEntryStackHandle;
    using Frame = arch::execution::UserFrame;
    using Space = arch::execution::AddressSpace;
    using Trap = arch::execution::Trap;
    using View = arch::execution::KernelEntryStackView;
    enum class Observer : u8
    {
        restart_origin = 1,
        vfs_continuation = 2,
        both = 3
    };

    template <bool Joint>
    class BasicObservation final
    {
    public:
        BasicObservation(const BasicObservation&) = delete;
        BasicObservation& operator=(const BasicObservation&) = delete;
        BasicObservation& operator=(BasicObservation&&) = delete;

        BasicObservation(BasicObservation&& other) noexcept
            : authority_(std::exchange(other.authority_, nullptr))
            , lease_(other.lease_)
            , sequence_(std::exchange(other.sequence_, 0))
            , epoch_(other.epoch_)
            , pid_(other.pid_)
            , tid_(other.tid_)
            , space_(other.space_)
            , frame_(other.frame_)
            , trap_(other.trap_)
        {
        }

        [[nodiscard]] Lease lease() const
        {
            return lease_;
        }

        [[nodiscard]] u64 epoch() const
        {
            return epoch_;
        }

        [[nodiscard]] u64 sequence() const
        {
            return sequence_;
        }

        [[nodiscard]] Space space() const
        {
            return space_;
        }

        [[nodiscard]] const Frame& frame() const
        {
            return frame_;
        }

        [[nodiscard]] const Trap& trap() const
        {
            return trap_;
        }

        [[nodiscard]] u64 pid() const
        {
            return pid_;
        }

        [[nodiscard]] u64 tid() const
        {
            return tid_;
        }

    private:
        friend class BackendCapture;

        BasicObservation(
            BackendCapture& owner,
            Lease lease,
            u64 sequence,
            u64 epoch,
            u64 pid,
            u64 tid,
            Space space,
            const Frame& frame,
            Trap trap
        )
            : authority_(&owner)
            , lease_(lease)
            , sequence_(sequence)
            , epoch_(epoch)
            , pid_(pid)
            , tid_(tid)
            , space_(space)
            , frame_(frame)
            , trap_(trap)
        {
        }

        BackendCapture* authority_{};
        Lease lease_{};
        u64 sequence_{}, epoch_{}, pid_{}, tid_{};
        Space space_{};
        std::conditional_t<Joint, const Frame&, Frame> frame_;
        Trap trap_{};
    };

    using Observation = BasicObservation<false>;

    // The backend entry. The native runtime installs one that leaves the
    // kernel lock while user code runs on this CPU; the thread is named by its
    // identity because another CPU may retire it while the lock is not held.
    // Without one, the backend is entered directly.
    using Entry = Result<Trap> (*)(Space& space, Frame& frame, const View& view, Lease lease, u64 pid, u64 tid);

    explicit constexpr BackendCapture(Pool& pool, Entry entry = nullptr)
        : pool_(&pool)
        , entry_(entry)
    {
    }

    void set_entry(Entry entry)
    {
        entry_ = entry;
    }

    // A process's address space as its threads' captures see it: since WP6
    // a step captures without the kernel lock, so a sibling's mmap, munmap,
    // mprotect or brk (which replace the space under the process's mm) could
    // fall between the capture's reading of the live space and its
    // observers' claims. With `space_hold`, a thread with live siblings holds
    // its process's mm from its return from user mode until the caller drops
    // the hold after the observers ran: the space it records is the live one
    // throughout (a replacement waits, or finished before the hold). A
    // single thread's space changes only by its own calls.
    using SpaceHold = std::optional<sched::AddressSpaceGate::Hold>;

    // On success `process`/`thread` still name the canonical records (they
    // never move). A no_process status means another CPU retired the
    // thread while it ran: its lease and frame are no longer this caller's.
    Result<Observation> enter(
        sched::SchedulerState& scheduler,
        sched::ProcessControlBlock*& process,
        sched::ThreadControlBlock*& thread,
        const View& view,
        SpaceHold* space_hold = nullptr
    )
    {
        return enter_impl<false>(scheduler, process, thread, view, space_hold, 0, smp::current_cpu());
    }

private:
    template <abi::linux_user::Profile>
    friend class SharedNativeCapture;

    [[nodiscard]] Observation save(const auto& borrowed)
    {
        return Observation(
            *this,
            borrowed.lease(),
            borrowed.sequence(),
            borrowed.epoch(),
            borrowed.pid(),
            borrowed.tid(),
            borrowed.space(),
            borrowed.frame(),
            borrowed.trap()
        );
    }

    template <bool Joint>
    Result<BasicObservation<Joint>> enter_impl(
        sched::SchedulerState& scheduler,
        sched::ProcessControlBlock*& process,
        sched::ThreadControlBlock*& thread,
        const View& view,
        SpaceHold* space_hold,
        u64 validated_epoch,
        smp::CpuId cpu
    )
    {
        if (!process || !thread || (!Joint && !canonical(scheduler, *process, *thread, cpu)) || thread->syscall_pending
            || !thread->native_active || thread->state != sched::ProcessState::running
            || thread->entry_stack.pool != pool_)
        {
            return Status::denied("shared backend capture has no current canonical native owner");
        }
        const u64 pid = thread->owner, tid = thread->tid;
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(epoch);
#endif
        const auto epoch =
            Joint ? Result<u64>{validated_epoch} : pool_->active_epoch(thread->entry_stack, {pid, tid}, view);
        if (!epoch)
        {
            return epoch.status();
        }
        const Lease lease = thread->entry_stack;
        auto& entry = entries_[lease.slot];
        if (entry.lease == lease && entry.epoch == epoch.value())
        {
            return Status::already_exists("backend already invoked for this active lease epoch");
        }
        const auto sequence = sequence_.next();
        if (!sequence)
        {
            return Status::overflow("shared backend capture sequence exhausted");
        }
        Space space = process->resources().native_space;
        // Consume the epoch even on backend failure; replay requires a new entry.
        entry = {lease, epoch.value(), sequence, 0};
#ifdef OK_RETURN_POINT
        OK_RETURN_POINT(frame);
#endif
        Frame frame = thread->native_frame;
        const auto translations = process->resources().vm().mm.translation_sequence.load(std::memory_order_acquire);
        auto trap =
            entry_ ? entry_(space, frame, view, lease, pid, tid) : arch::execution::enter_owned(space, frame, view);
        if (space_hold && process->live_count() > 1)
        {
            space_hold->emplace(process->resources().vm().mm);
        }
        if (!trap && trap.status().code() == StatusCode::no_process)
        {
            return trap.status();
        }
        // The records never move; a slot that another CPU retired or reused
        // while this thread ran no longer carries these identities.
        if (process->pid() != pid || thread->owner != pid || thread->tid != tid
            || thread->slot_state == sched::ThreadSlotState::free || (!Joint && scheduler.find(pid) != process))
        {
            return Status::no_process("native thread retired during its user entry");
        }
        thread->native_frame = frame;
        // The backend ran on the copy; its capture now names the canonical frame.
        arch::execution::rebind_owned_capture(frame, thread->native_frame);
        // Only the pinned CPU can end this activation. valid() compares the minted epoch.
        const auto after =
            Joint ? Result<u64>{view.valid() ? validated_epoch : 0} : pool_->active_epoch(lease, {pid, tid}, view);
        if (!after || after.value() != epoch.value() || cpu != smp::current_cpu()
            || !canonical(scheduler, *process, *thread, cpu) || thread->entry_stack != lease
            || (Joint
                && (thread->syscall_pending || !thread->native_active
                    || thread->state != sched::ProcessState::running)))
        {
            return Status::denied("shared backend capture changed canonical owner or lease");
        }
        // A sibling on another CPU may have replaced the address space while
        // this thread ran (mmap, munmap, mprotect): the old tables were
        // quiesced before they were freed, and the trap belongs to the live one.
        const Space entered = space;
        space = process->resources().native_space;
        // A replacement that marked the entered space retiring after this
        // entry read its handle makes the backend refuse it (spec 4.11): no
        // user code ran, and the next dispatch enters the current space.
        if (!trap && !same_space(entered, space))
        {
            return Status::would_block("native address space was replaced during the entry");
        }
        if (!trap)
        {
            // A missing PC translation can be the gap between two executable leaves,
            // or a page of a shared file that a shrink revoked. The backends that
            // report it as not_found check the rest of the frame before; for the
            // others a page of a shared file is taken as the reason.
            auto& resources = process->resources().vm();
            const sched::AddressSpaceGate::Hold hold(resources.mm);
            const auto* page = resources.native_pages.view().find(frame.pc);
            if (trap.status().code() == StatusCode::not_found || (page && (page->shm || page->deferred)))
            {
                if (resources.mm.translation_sequence.load(std::memory_order_relaxed) != translations && page
                    && (page->flags & arch::execution::page_execute))
                {
                    return Status::would_block("native entry translation changed during the entry");
                }
                return Status{StatusCode::not_found, trap.status().message()};
            }
            return trap.status();
        }
        const auto stack = trap.value().kernel_stack_pointer;
        const bool required = trap.value().kind == arch::execution::TrapKind::syscall
                              || trap.value().kind == arch::execution::TrapKind::timer
                              || trap.value().kind == arch::execution::TrapKind::interrupt;
        if ((stack && !view.contains(stack)) || (required && !stack))
        {
            return Status::denied("shared backend capture lacks its privileged stack");
        }
        return BasicObservation<
            Joint>(*this, lease, entry.sequence, entry.epoch, pid, tid, space, thread->native_frame, trap.value());
    }

public:
    Result<Observation> enter(
        sched::SchedulerState& scheduler,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const View& view
    )
    {
        auto* owner = &process;
        auto* current = &thread;
        return enter(scheduler, owner, current, view);
    }

    [[nodiscard]] static bool claim(
        const Observation& observation,
        Observer observer,
        sched::SchedulerState& scheduler,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const View& view
    )
    {
        auto* owner = observation.authority_;
        if (!owner || observation.lease_.pool != owner->pool_ || observation.lease_.slot >= owner->entries_.size()
            || !observation.sequence_ || !canonical(scheduler, process, thread) || !thread.native_active
            || thread.syscall_pending || thread.state != sched::ProcessState::running
            || thread.entry_stack != observation.lease_ || thread.owner != observation.pid_
            || thread.tid != observation.tid_ || !same_space(process.resources().native_space, observation.space_)
            || !same_frame(thread.native_frame, observation.frame_))
        {
            return false;
        }
        const auto epoch = owner->pool_->active_epoch(observation.lease_, {observation.pid_, observation.tid_}, view);
        auto& entry = owner->entries_[observation.lease_.slot];
        const u8 bit = static_cast<u8>(observer);
        if ((bit == 0 || bit > 3) || !epoch || epoch.value() != observation.epoch_ || entry.lease != observation.lease_
            || entry.epoch != observation.epoch_ || entry.sequence != observation.sequence_ || (entry.claimed & bit))
        {
            return false;
        }
        entry.claimed |= bit;
        return true;
    }

    [[nodiscard]] static bool same_frame(const Frame& a, const Frame& b)
    {
        return a.pc == b.pc && a.sp == b.sp && a.flags == b.flags && a.fs_base == b.fs_base && a.gs_base == b.gs_base
               && same_bank(a.registers, b.registers) && same_bank(a.fp_state, b.fp_state);
    }

    [[nodiscard]] static bool same_space(Space a, Space b)
    {
        return a.root == b.root && a.slot == b.slot && a.generation == b.generation;
    }

    void fields(auto&& visit)
    {
        visit(entries_);
    }

private:
    // Equality needs neither memcmp's byte ordering nor a check for alignment per word.
    template <class T, usize N>
    static bool same_bank(const std::array<T, N>& a, const std::array<T, N>& b)
    {
        constexpr usize stride = 8 * sizeof(uptr) / sizeof(T);
        static_assert(N % stride == 0);
        for (usize i = 0; i < N; i += stride)
        {
#ifdef OK_CAPTURE_BLOCK
            OK_CAPTURE_BLOCK();
#endif
            uptr left[8], right[8];
            __builtin_memcpy(left, a.data() + i, sizeof(left));
            __builtin_memcpy(right, b.data() + i, sizeof(right));
            uptr different{};
            for (usize j = 0; j < 8; ++j)
            {
                different |= left[j] ^ right[j];
            }
            if (different)
            {
                return false;
            }
        }
        return true;
    }

    static bool canonical(
        sched::SchedulerState& scheduler,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        smp::CpuId cpu = smp::current_cpu()
    )
    {
        if (cpu >= scheduler.cpu_count())
        {
            return false;
        }
        const auto& slot = scheduler.cpu_slot(cpu);
        return slot.occupied() && slot.pid && slot.pid == process.pid() && slot.pid == thread.owner
               && slot.tid == thread.tid && slot.process == &process && slot.thread == &thread;
    }

    struct Record
    {
        Lease lease{};
        u64 epoch{}, sequence{};
        u8 claimed{};
    };

    Pool* pool_{};
    Entry entry_{};
    // By lease slot: only the CPU the lease is active on touches its record.
    memory::LeaseTable<Record> entries_{};
    // Per CPU (spec 4.14): each CPU tags the sequences of its own entries.
    smp::PerCpuSequence sequence_{};
};
} // namespace ok::user::native
