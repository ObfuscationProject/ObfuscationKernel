#pragma once

#include "linux_udp_immediate_operation.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/memory/kernel_entry_stack_pool.hpp"
#include "ok/memory/object_pool.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/syscall/syscall.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/native_backend_capture.hpp"
#include "ok/user/native_child_wait.hpp"
#include "ok/user/native_pipe_vectors.hpp"
#include "ok/user/native_syscall_restart.hpp"
#include "ok/user/uaccess.hpp"
#include "ok/user/unix_pathname_operation.hpp"
#include "runtime/dispatch_policy.hpp"
#include "tcp_immediate_operation.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
class LinuxUdpOperationRuntimeAuthority;
class TcpImmediateRuntime;
} // namespace runtime_detail

template <abi::linux_user::Profile Selected>
class SharedNativeCapture;

template <abi::linux_user::Profile Selected>
class LinuxUdpReceiveCoordinator;

template <abi::linux_user::Profile Selected>
requires abi::linux_user::SupportedProfile<Selected>
class VfsStatContinuation;

// Private runtime authority. No TCB, frame or resource pointer survives entry.
// A record is its thread's: the thread's own CPU or the kernel lock's holder
// changes it. It names its address space, whose handle lasts until exec or exit.
template <abi::linux_user::Profile Selected>
class SyscallOriginTable final : private NonCopyable
{
    friend class LinuxUdpReceiveCoordinator<Selected>;
    enum class Kind : u8
    {
        none,
        linux_restart,
        native_udp_receive,
        linux_udp_immediate,
        linux_udp_receive,
        tcp_immediate
    };

public:
    using Adapter = RestartAdapter<Selected>;
    using Frame = arch::execution::UserFrame;
    using Trap = arch::execution::Trap;
    using Space = arch::execution::AddressSpace;
    using Pool = memory::KernelEntryStackPool;
    using Handle = memory::KernelEntryStackHandle;
    static constexpr usize capacity = memory::LeaseTable<u8>{}.size();

    struct Identity
    {
        Handle lease{};
        u64 pid{}, tid{}, image{}, capture{}, epoch{};
        uptr lower{}, top{};
        Space space{};

        [[nodiscard]] bool operator==(const Identity& other) const
        {
            return lease == other.lease && pid == other.pid && tid == other.tid && image == other.image
                   && capture == other.capture && epoch == other.epoch && lower == other.lower && top == other.top
                   && same_space(space, other.space);
        }
    };

    // Only a concrete dispatcher can borrow the check it just made. Moving
    // the capture never transfers this privilege.
    class ImmediateScope final
    {
        friend class runtime_detail::LinuxUdpOperationRuntimeAuthority;
        friend class runtime_detail::TcpImmediateRuntime;

        template <class Capture>
        explicit ImmediateScope(Capture& capture, bool data)
            : active_(capture.scoped_)
        {
#ifndef OK_ENABLE_TEST_POINTS
            active_ = data;
#else
            static_cast<void>(data);
#endif
        }

        bool& active_;

    public:
        ImmediateScope(const ImmediateScope&) = delete;
        ImmediateScope& operator=(const ImmediateScope&) = delete;

        ~ImmediateScope()
        {
            active_ = false;
        }
    };

    class TcpImmediateCapture final
    {
    public:
        TcpImmediateCapture(const TcpImmediateCapture&) = delete;
        TcpImmediateCapture& operator=(const TcpImmediateCapture&) = delete;
        TcpImmediateCapture& operator=(TcpImmediateCapture&&) = delete;

        TcpImmediateCapture(TcpImmediateCapture&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , identity_(other.identity_)
            , operation_(other.operation_)
            , syscall_(other.syscall_)
            , linux_(other.linux_)
        {
        }

        ~TcpImmediateCapture()
        {
            reset();
        }

        [[nodiscard]] bool live() const
        {
            if (scoped_)
            {
                return owner_ && owner_->current_immediate(identity_, Kind::tcp_immediate);
            }
            return revalidate();
        }

        [[nodiscard]] bool revalidate() const
        {
            if (!owner_)
            {
                return false;
            }
            if (owner_->resolve_tcp_immediate(*this))
            {
                return true;
            }
            owner_->retire_tcp_immediate(*this);
            owner_ = nullptr;
            return false;
        }

        [[nodiscard]] bool scoped() const
        {
            return scoped_;
        }

        [[nodiscard]] u32 raw_syscall() const
        {
            return syscall_;
        }

        [[nodiscard]] u64 pid() const
        {
            return identity_.pid;
        }

        [[nodiscard]] u64 tid() const
        {
            return identity_.tid;
        }

        [[nodiscard]] abi::linux_user::TcpCall operation() const
        {
            return operation_;
        }

        [[nodiscard]] bool linux_personality() const
        {
            return linux_;
        }

        [[nodiscard]] Result<Space> address_space() const
        {
            if (!live())
            {
                return Status::denied("TCP immediate image is no longer current");
            }
            return identity_.space;
        }

        void reset()
        {
            if (owner_)
            {
                owner_->retire_tcp_immediate(*this);
            }
            owner_ = nullptr;
        }

    private:
        friend class SyscallOriginTable;
        friend class ImmediateScope;
        bool scoped_{};

        TcpImmediateCapture(
            SyscallOriginTable& owner,
            Identity identity,
            abi::linux_user::TcpCall operation,
            u32 number,
            bool linux
        )
            : owner_(&owner)
            , identity_(identity)
            , operation_(operation)
            , syscall_(number)
            , linux_(linux)
        {
        }

        mutable SyscallOriginTable* owner_{};
        Identity identity_{};
        abi::linux_user::TcpCall operation_{abi::linux_user::TcpCall::none};
        u32 syscall_{};
        bool linux_{};
    };

    class LinuxUdpImmediateCapture final
    {
    public:
        LinuxUdpImmediateCapture(const LinuxUdpImmediateCapture&) = delete;
        LinuxUdpImmediateCapture& operator=(const LinuxUdpImmediateCapture&) = delete;
        LinuxUdpImmediateCapture& operator=(LinuxUdpImmediateCapture&&) = delete;

        LinuxUdpImmediateCapture(LinuxUdpImmediateCapture&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , identity_(other.identity_)
            , operation_(std::exchange(other.operation_, LinuxUdpImmediateOperation::none))
            , syscall_(std::exchange(other.syscall_, 0))
        {
        }

        ~LinuxUdpImmediateCapture()
        {
            reset();
        }

        [[nodiscard]] bool live() const
        {
            if (scoped_)
            {
                return owner_ && owner_->current_immediate(identity_, Kind::linux_udp_immediate);
            }
            return revalidate();
        }

        [[nodiscard]] bool revalidate() const
        {
            if (!owner_)
            {
                return false;
            }
            if (owner_->resolve_linux_udp_immediate(*this))
            {
                return true;
            }
            owner_->retire_linux_udp_immediate(*this);
            owner_ = nullptr;
            return false;
        }

        [[nodiscard]] bool scoped() const
        {
            return scoped_;
        }

        [[nodiscard]] u64 raw_syscall() const
        {
            return syscall_;
        }

        [[nodiscard]] LinuxUdpImmediateOperation operation() const
        {
            return operation_;
        }

        [[nodiscard]] Result<Space> address_space() const
        {
            if (!live())
            {
                return Status::denied("Linux immediate image is no longer current");
            }
            return identity_.space;
        }

        void reset()
        {
            if (owner_)
            {
                owner_->retire_linux_udp_immediate(*this);
            }
            owner_ = nullptr;
        }

    private:
        friend class SyscallOriginTable;
        friend class ImmediateScope;
        bool scoped_{};
        friend class LinuxUdpReceiveCoordinator<Selected>;

        LinuxUdpImmediateCapture(
            SyscallOriginTable& owner,
            Identity identity,
            LinuxUdpImmediateOperation operation,
            u32 number
        )
            : owner_(&owner)
            , identity_(identity)
            , operation_(operation)
            , syscall_(number)
        {
        }

        mutable SyscallOriginTable* owner_{};
        Identity identity_{};
        LinuxUdpImmediateOperation operation_{LinuxUdpImmediateOperation::none};
        u32 syscall_{};
    };

    struct LinuxUdpReceiveBinding
    {
        memory::ObjectHandle object{};
        u64 request_sequence{};
        sched::WaitTicket ticket{};
        u16 description{sched::invalid_description};
        u32 endpoint{};
        abi::linux_user::UdpRequest operation{};
        [[nodiscard]] bool operator==(const LinuxUdpReceiveBinding&) const = default;
    };

    class LinuxUdpReceiveCapture final
    {
    public:
        LinuxUdpReceiveCapture(const LinuxUdpReceiveCapture&) = delete;
        LinuxUdpReceiveCapture& operator=(const LinuxUdpReceiveCapture&) = delete;
        LinuxUdpReceiveCapture& operator=(LinuxUdpReceiveCapture&&) = delete;

        LinuxUdpReceiveCapture(LinuxUdpReceiveCapture&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , identity_(other.identity_)
        {
        }

        ~LinuxUdpReceiveCapture() = default; // Exact retirement is explicit, never a destructor callback.
    private:
        friend class SyscallOriginTable;
        friend class LinuxUdpReceiveCoordinator<Selected>;

        LinuxUdpReceiveCapture(SyscallOriginTable& owner, Identity identity) noexcept
            : owner_(&owner)
            , identity_(identity)
        {
        }

        SyscallOriginTable* owner_{};
        Identity identity_{};
    };

    // An ephemeral borrow has no raw owner/frame/PCB pointer. Retirement refuses
    // a live borrow; its destructor drops only the exact table borrow count.
    class LinuxUdpReceiveBorrow final
    {
    public:
        LinuxUdpReceiveBorrow(const LinuxUdpReceiveBorrow&) = delete;
        LinuxUdpReceiveBorrow& operator=(const LinuxUdpReceiveBorrow&) = delete;
        LinuxUdpReceiveBorrow& operator=(LinuxUdpReceiveBorrow&&) = delete;

        LinuxUdpReceiveBorrow(LinuxUdpReceiveBorrow&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , identity_(other.identity_)
            , binding_(other.binding_)
        {
        }

        ~LinuxUdpReceiveBorrow()
        {
            reset();
        }

        void reset()
        {
            if (auto* owner = std::exchange(owner_, nullptr))
            {
                owner->drop_linux_udp_borrow(identity_);
            }
        }

        [[nodiscard]] bool live() const
        {
            return owner_ && owner_->current_linux_udp_access(identity_, binding_);
        }

        [[nodiscard]] Result<Space> address_space() const
        {
            if (!live())
            {
                return Status::denied("Linux UDP receive borrow lost current image");
            }
            return identity_.space;
        }

    private:
        friend class SyscallOriginTable;

        LinuxUdpReceiveBorrow(SyscallOriginTable& owner, Identity identity, LinuxUdpReceiveBinding binding) noexcept
            : owner_(&owner)
            , identity_(identity)
            , binding_(binding)
        {
        }

        SyscallOriginTable* owner_{};
        Identity identity_{};
        LinuxUdpReceiveBinding binding_{};
    };

    struct NativeUdpReceiveRequest
    {
        i32 fd{};
        uptr output{};
        usize count{};
        uptr flags{};
        uptr source_address{}, source_length{};
        u32 source_capacity{};
        [[nodiscard]] constexpr bool operator==(const NativeUdpReceiveRequest&) const = default;
    };

    struct NativeUdpReceiveBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        u16 description{sched::invalid_description};
        u32 endpoint{};
        NativeUdpReceiveRequest operation{};
        [[nodiscard]] constexpr bool operator==(const NativeUdpReceiveBinding&) const = default;
    };
    enum class NativeUdpWaitState : u8
    {
        pending,
        ready,
        cancelled,
        interrupted
    };

    class NativeUdpCapture final
    {
    public:
        NativeUdpCapture(const NativeUdpCapture&) = default;
        NativeUdpCapture& operator=(const NativeUdpCapture&) = default;

        [[nodiscard]] u64 pid() const
        {
            return identity_.pid;
        }

        [[nodiscard]] u64 tid() const
        {
            return identity_.tid;
        }

        [[nodiscard]] u64 sequence() const
        {
            return identity_.capture;
        }

    private:
        friend class SyscallOriginTable;

        NativeUdpCapture(const SyscallOriginTable* owner, Identity identity)
            : owner_(owner)
            , identity_(identity)
        {
        }

        const SyscallOriginTable* owner_{};
        Identity identity_{};
    };

    // A fork interrupted before child creation has no wait ticket.
    struct ForkBinding
    {
        [[nodiscard]] constexpr bool operator==(const ForkBinding&) const = default;
    };

    struct PipeBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        i32 fd{};
        uptr output{};
        usize count{};
        u16 description{sched::invalid_description}, pipe{sched::invalid_description};
        PipeVectors vectors{};
        [[nodiscard]] constexpr bool operator==(const PipeBinding&) const = default;
    };

    struct PipeWriteBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        i32 fd{};
        uptr input{};
        usize count{};
        u16 description{sched::invalid_description}, pipe{sched::invalid_description};
        PipeVectors vectors{};
        usize committed{};
        [[nodiscard]] constexpr bool operator==(const PipeWriteBinding&) const = default;
    };

    struct FutexBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        uptr address{};
        u32 operation{}, expected{};
        u64 syscall{};
        uptr timeout_address{};
        u64 deadline{}, deadline_generation{};
        u32 mask{~u32{0}};
        [[nodiscard]] constexpr bool operator==(const FutexBinding&) const = default;
    };

    struct TcpBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        net::tcp::Handle endpoint{};
        bool operator==(const TcpBinding&) const = default;
    };

    struct ChildBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        ChildWaitRequest operation{};
        [[nodiscard]] constexpr bool operator==(const ChildBinding&) const = default;
    };

    // Terminal waits share the read/write restart families: a PTY read or
    // write keeps a captured continuation, a console read re-dispatches its
    // frame and binds each wait it arms (docs/modules/tty.md).
    struct PtyReadBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        i32 fd{};
        uptr output{};
        usize count{};
        u16 description{sched::invalid_description};
        sched::private_pty::Handle endpoint{};
        PipeVectors vectors{};
        [[nodiscard]] constexpr bool operator==(const PtyReadBinding&) const = default;
    };

    struct PtyWriteBinding
    {
        memory::ObjectHandle object{};
        sched::WaitTicket ticket{};
        u64 request{};
        i32 fd{};
        uptr input{};
        usize count{};
        u16 description{sched::invalid_description};
        sched::private_pty::Handle endpoint{};
        PipeVectors vectors{};
        usize committed{};
        [[nodiscard]] constexpr bool operator==(const PtyWriteBinding&) const = default;
    };

    struct ConsoleReadBinding
    {
        sched::WaitTicket ticket{};
        i32 fd{};
        uptr output{};
        usize count{}; // The raw count (read) or vector count (readv) argument.
        u32 epoch{};
        bool vectored{};
        usize bytes{}; // The bytes the call reads (the readv total), for its readiness.
        [[nodiscard]] constexpr bool operator==(const ConsoleReadBinding&) const = default;
    };

    // A terminal call parked by job control (a read, a write under TOSTOP or a
    // tty_check_change request); its frame is re-dispatched when the park ends.
    struct TerminalControlBinding
    {
        sched::WaitTicket ticket{};
        i32 fd{};
        u64 key{}; // Job-control key of the terminal (0 console, 1 + PTY slot).
        [[nodiscard]] constexpr bool operator==(const TerminalControlBinding&) const = default;
    };

    // A native module's file call parked on the file's channel: a blocking
    // read that got -EAGAIN, or a call whose module returned -ERESTARTSYS
    // (docs/modules/module-files.md "Signals"). Its frame is re-dispatched
    // when the wait completes; a re-dispatched call rebinds each wait it arms.
    // A UNIX socket call parks the same way, on the channel `reason` and `key`
    // name (unix_pathname_wait.hpp).
    struct ModuleCallBinding
    {
        sched::WaitTicket ticket{};
        i32 fd{};
        u64 key{}; // The module file's wait channel key.
        sched::ThreadWaitReason reason{sched::ThreadWaitReason::device_read};
        [[nodiscard]] constexpr bool operator==(const ModuleCallBinding&) const = default;
    };

    template <typename Binding>
    static constexpr bool terminal_binding =
        std::same_as<Binding, PtyReadBinding> || std::same_as<Binding, PtyWriteBinding>
        || std::same_as<Binding, ConsoleReadBinding> || std::same_as<Binding, TerminalControlBinding>
        || std::same_as<Binding, ModuleCallBinding>;
    template <typename Binding>
    static constexpr bool supported_binding =
        std::same_as<Binding, PipeBinding> || std::same_as<Binding, PipeWriteBinding>
        || std::same_as<Binding, FutexBinding> || std::same_as<Binding, ChildBinding>
        || std::same_as<Binding, TcpBinding> || std::same_as<Binding, LinuxUdpReceiveBinding>
        || terminal_binding<Binding> || std::same_as<Binding, ForkBinding>;

    template <typename Binding>
    requires supported_binding<Binding>
    class BoundRestartPermit
    {
    public:
        BoundRestartPermit() = default; // Invalid until minted by a live bound record.

        [[nodiscard]] const Identity& identity() const
        {
            return identity_;
        }

        [[nodiscard]] const Binding& binding() const
        {
            return binding_;
        }

        [[nodiscard]] const Frame& capture() const
        {
            return capture_;
        }

        [[nodiscard]] const Trap& trap() const
        {
            return trap_;
        }

        [[nodiscard]] const typename Adapter::Plan& plan() const
        {
            return plan_;
        }

    private:
        friend class SyscallOriginTable;

        BoundRestartPermit(
            const SyscallOriginTable* authority,
            Identity identity,
            Binding binding,
            const Frame& capture,
            Trap trap,
            const typename Adapter::Plan& plan
        )
            : authority_(authority)
            , identity_(identity)
            , binding_(binding)
            , capture_(capture)
            , trap_(trap)
            , plan_(plan)
        {
        }

        const SyscallOriginTable* authority_{};
        Identity identity_{};
        Binding binding_{};
        Frame capture_{};
        Trap trap_{};
        typename Adapter::Plan plan_{};
    };

    using RestartPermit = BoundRestartPermit<PipeBinding>;
    using PipeWriteRestartPermit = BoundRestartPermit<PipeWriteBinding>;
    using FutexRestartPermit = BoundRestartPermit<FutexBinding>;
    using ChildRestartPermit = BoundRestartPermit<ChildBinding>;
    using LinuxUdpRestartPermit = BoundRestartPermit<LinuxUdpReceiveBinding>;

    explicit constexpr SyscallOriginTable(Pool& pool)
        : pool_(&pool)
        , legacy_capture_(pool)
    {
    }

    Status prepare(const sched::ThreadControlBlock& thread)
    {
        smp::check_bkl("SyscallOriginTable::prepare");
        if (auto status = pool_->validate_inactive(thread.entry_stack, {thread.owner, thread.tid}); !status)
        {
            return status;
        }
        auto& record = records_[thread.entry_stack.slot];
        if (record.linux_udp_borrows)
        {
            return Status::busy("syscall origin prepare has a live Linux UDP borrow");
        }
        record = {};
        if (image_sequence_.exhausted())
        {
            return Status::overflow("syscall origin image sequence exhausted");
        }
        record.identity.lease = thread.entry_stack;
        record.identity.pid = thread.owner;
        record.identity.tid = thread.tid;
        record.identity.image = image_sequence_.next();
        return Status::success();
    }

    // No callback or lease transition separates the two preparations.
    Status prepare_image(const sched::ThreadControlBlock& thread, VfsStatContinuation<Selected>& continuation)
    {
        if (continuation.pool_ != pool_)
        {
            return Status::invalid_argument("image tables disagree on entry stack owner");
        }
        if (auto status = prepare(thread); !status)
        {
            return status;
        }
        if (auto status = continuation.prepare_validated(thread); !status)
        {
            retire(thread);
            return status;
        }
        return {};
    }

    // The checks prepare makes of a lease's record, for exec to make before it
    // evicts sibling threads; prepare itself runs once the old image retired.
    [[nodiscard]] Status preflight_prepare(Handle lease) const
    {
        if (lease.pool != pool_ || lease.slot >= capacity)
        {
            return Status::invalid_argument("syscall origin prepare names a foreign lease");
        }
        if (records_[lease.slot].linux_udp_borrows)
        {
            return Status::busy("syscall origin prepare has a live Linux UDP borrow");
        }
        if (image_sequence_.exhausted())
        {
            return Status::overflow("syscall origin image sequence exhausted");
        }
        return Status::success();
    }

    struct Ownership
    {
        usize prepared{}, live{}, bound{}, borrows{}, pending{};
    };

    [[nodiscard]] Ownership ownership() const
    {
        Ownership result{};
        for (const auto& record : records_)
        {
            result.prepared += record.identity.lease.pool != nullptr;
            result.live += record.live;
            result.bound += record.bound;
            result.borrows += record.linux_udp_borrows;
            result.pending += record.linux_udp_retire_pending || record.linux_udp_revoke_pending;
        }
        return result;
    }

    // One thread's share of ownership(): its own record's live and bound bits.
    [[nodiscard]] Ownership thread_ownership(const sched::ThreadControlBlock& thread) const
    {
        Ownership result{};
        if (const auto* record = owned(thread))
        {
            result.live = record->live;
            result.bound = record->bound;
        }
        return result;
    }

    [[nodiscard]] bool borrowed(const sched::ThreadControlBlock& thread) const
    {
        const auto* record = owned(thread);
        return record && record->linux_udp_borrows;
    }

    Status retire_checked(const sched::ThreadControlBlock& thread)
    {
        if (auto* record = owned(thread))
        {
            if (record->linux_udp_borrows)
            {
                return Status::busy("syscall origin retirement has a live Linux UDP borrow");
            }
            *record = {};
        }
        return {};
    }

    void retire(const sched::ThreadControlBlock& thread)
    {
        if (auto* record = owned(thread))
        {
            if (record->linux_udp_borrows)
            {
                record->linux_udp_retire_pending = true;
                return;
            }
            *record = {};
        }
    }

    void revoke(const sched::ThreadControlBlock& thread)
    {
        if (auto* record = owned(thread))
        {
            revoke_record(*record);
        }
    }

    // At exec commit the old leases are in escrow, no longer in the TCBs.
    void revoke_lease(Handle lease, memory::KernelEntryStackOwner owner)
    {
        smp::check_bkl("SyscallOriginTable::revoke_lease");
        if (lease.pool != pool_ || lease.slot >= capacity)
        {
            return;
        }
        auto& record = records_[lease.slot];
        if (record.identity.lease == lease && record.identity.pid == owner.pid && record.identity.tid == owner.tid)
        {
            revoke_record(record);
        }
    }

    void revoke_frame(const sched::ProcessControlBlock& process, const Frame& frame)
    {
        for (const auto& thread : process.thread_records())
        {
            if (&thread.native_frame == &frame)
            {
                revoke(thread);
                return;
            }
        }
    }

    class CaptureStage final
    {
    public:
        CaptureStage(const CaptureStage&) = delete;
        CaptureStage& operator=(const CaptureStage&) = delete;
        CaptureStage& operator=(CaptureStage&&) = delete;

        CaptureStage(CaptureStage&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , lease_(other.lease_)
            , image_(std::exchange(other.image_, 0))
            , epoch_(other.epoch_)
        {
        }

    private:
        friend class SyscallOriginTable;

        CaptureStage(SyscallOriginTable& owner, Handle lease, u64 image, u64 epoch)
            : owner_(&owner)
            , lease_(lease)
            , image_(image)
            , epoch_(epoch)
        {
        }

        SyscallOriginTable* owner_{};
        Handle lease_{};
        u64 image_{}, epoch_{};
    };

    Result<CaptureStage> stage_capture(
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler
    )
    {
        return stage_impl(process, thread, view, scheduler, 0);
    }

private:
    Result<CaptureStage> stage_impl(
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler,
        u64 validated_epoch
    )
    {
        auto* record = owned(thread);
        if (!record || !record->identity.image || process.pid() != thread.owner || !thread.native_active
            || thread.syscall_pending || (!validated_epoch && scheduler.find(process.pid()) != &process)
            || (!validated_epoch && scheduler.find_thread(thread.owner, thread.tid) != &thread))
        {
            return Status::denied("syscall origin entry owner is not prepared");
        }
        record->live = false;
        record->bound = false;
        const auto epoch = validated_epoch ? Result<u64>{validated_epoch}
                                           : pool_->active_epoch(thread.entry_stack, {thread.owner, thread.tid}, view);
        if (!epoch)
        {
            return epoch.status();
        }
        return CaptureStage(*this, thread.entry_stack, record->identity.image, epoch.value());
    }

public:
    Status observe(
        CaptureStage& stage,
        const BackendCapture::Observation& observation,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler
    )
    {
        return observe_impl<false>(stage, observation, process, thread, view, scheduler);
    }

private:
    friend class SharedNativeCapture<Selected>;

    template <bool Joint>
    Status observe_impl(
        CaptureStage& stage,
        const auto& observation,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler,
        abi::linux_user::ClassifiedCall<Selected> classified = {}
    )
    {
        namespace hw = arch::execution;
        auto* record = owned(thread);
        if (stage.owner_ != this || !stage.image_ || !record || record->identity.image != stage.image_
            || stage.lease_ != thread.entry_stack || stage.lease_ != observation.lease()
            || stage.epoch_ != observation.epoch())
        {
            return Status::denied("syscall origin has no shared owned capture stage");
        }
        if constexpr (!Joint)
        {
            if (!BackendCapture::claim(
                    observation,
                    BackendCapture::Observer::restart_origin,
                    scheduler,
                    process,
                    thread,
                    view
                ))
            {
                return Status::denied("observer lost its independent claim");
            }
        }
        stage.owner_ = nullptr;
        stage.image_ = 0;
        if (observation.trap().kind != hw::TrapKind::syscall)
        {
            return {};
        }
        if (process.resources().personality == sched::UserPersonality::native)
        {
            const auto call = hw::syscall(observation.frame());
            const auto dispatch_family = dispatch_policy::native_family(call.number);
            if (dispatch_family == smp::KernelFamily::identity || dispatch_family == smp::KernelFamily::clock)
            {
                return {};
            }
            if (native_unix_path_call(call, scheduler, process) != abi::linux_user::UnixPathCall::none)
            {
                return {}; // Immediate UNIX owner pins before its first user copy.
            }
            const auto tcp_operation = native_tcp_call(call, scheduler, process);
            if (tcp_operation != abi::linux_user::TcpCall::none && Adapter::syscall_trap(observation.trap()))
            {
                if (capture_sequence_.exhausted())
                {
                    return Status::overflow("TCP capture sequence exhausted");
                }
                record->identity.capture = capture_sequence_.next();
                record->identity.epoch = stage.epoch_;
                record->identity.space = observation.space();
                record->identity.lower = view.lower();
                record->identity.top = view.top();
                record->frame = observation.frame();
                record->scheduler = &scheduler;
                record->trap = observation.trap();
                record->kind = Kind::tcp_immediate;
                record->family = Adapter::Family::none;
                record->tcp_operation = tcp_operation;
                record->tcp_syscall = static_cast<u32>(call.number);
                record->tcp_linux = false;
                record->tcp_wait = thread.wait_registration.ticket();
                record->tcp_dispatch = thread.dispatch_count;
                record->live = true;
                return {};
            }
            if (!Adapter::syscall_trap(observation.trap())
                || call.number != static_cast<uptr>(syscall::Number::recvfrom)
                || call.arguments[0] > static_cast<uptr>(__INT32_MAX__) || call.arguments[3]
                || bool(call.arguments[4]) != bool(call.arguments[5]))
            {
                return {};
            }
            if (capture_sequence_.exhausted())
            {
                return Status::overflow("syscall origin capture sequence exhausted");
            }
            record->identity.capture = capture_sequence_.next();
            record->identity.epoch = stage.epoch_;
            record->identity.space = observation.space();
            record->identity.lower = view.lower();
            record->identity.top = view.top();
            record->frame = observation.frame();
            record->scheduler = &scheduler;
            record->trap = observation.trap();
            record->kind = Kind::native_udp_receive;
            record->family = Adapter::Family::none;
            record->live = true;
            return {};
        }
        if (process.resources().personality != sched::UserPersonality::linux)
        {
            return {};
        }
        const auto number = Adapter::Bridge::syscall_number(observation.frame());
        if (classified.number() != number)
        {
            classified = abi::linux_user::ClassifiedCall<Selected>{number};
        }
        if (!classified.restart() && classified.socket() == abi::linux_user::TcpCall::none)
        {
            return {};
        }
        const u64 sequence = capture_sequence_.next();
        if (!sequence)
        {
            return Status::overflow("syscall origin capture sequence exhausted");
        }
        if (classified.socket() == abi::linux_user::TcpCall::none)
        {
            const auto family = Adapter::family(observation.frame());
            if (family != Adapter::Family::none)
            {
                capture_restart(*record, stage.epoch_, sequence, observation, process, view, scheduler, family);
            }
            return {};
        }
        const auto raw_call = Adapter::Bridge::decode_call(observation.frame(), 0);
        // UNIX precedes TCP and UDP origin capture. Its calls that may wait
        // keep a restart origin; the others are immediate.
        const auto unix_operation = linux_unix_path_call<Selected>(observation.frame(), scheduler, process);
        if (unix_operation != abi::linux_user::UnixPathCall::none)
        {
            using Call = abi::linux_user::UnixPathCall;
            if (unix_operation == Call::accept || unix_operation == Call::accept4 || unix_operation == Call::connect
                || unix_operation == Call::sendto || unix_operation == Call::recvfrom || unix_operation == Call::sendmsg
                || unix_operation == Call::recvmsg)
            {
                capture_restart(
                    *record,
                    stage.epoch_,
                    sequence,
                    observation,
                    process,
                    view,
                    scheduler,
                    unix_operation == Call::recvfrom || unix_operation == Call::recvmsg ? Adapter::Family::pipe_read
                    : unix_operation == Call::sendto || unix_operation == Call::sendmsg ? Adapter::Family::pipe_write
                                                                                        : Adapter::Family::module_call
                );
            }
            return {};
        }
        auto tcp_operation = linux_tcp_direct_call<Selected>(observation.frame(), scheduler, process);
        // A socketcall's descriptor lives in its argument array: one copied
        // head decides whether TCP owns it (TcpSocketcall). This runs under the
        // capture's space hold, so prepare_words made the head readable.
        if (tcp_operation == abi::linux_user::TcpCall::none)
        {
            tcp_operation = linux_tcp_socketcall_call<Selected>(
                observation.frame(),
                scheduler,
                process,
                [&](u64 address, std::span<std::byte> bytes)
                {
                    return bool(
                        hw::copy_from_user(observation.space(), bytes.data(), static_cast<uptr>(address), bytes.size())
                    );
                }
            );
        }
        if (raw_call && tcp_operation != abi::linux_user::TcpCall::none && Adapter::syscall_trap(observation.trap()))
        {
            record->site = {};
            if (tcp_can_wait(tcp_operation))
            {
                capture_restart(
                    *record,
                    stage.epoch_,
                    sequence,
                    observation,
                    process,
                    view,
                    scheduler,
                    Adapter::Family::tcp_connect
                );
            }
            record->identity.capture = sequence;
            record->identity.epoch = stage.epoch_;
            record->identity.space = observation.space();
            record->identity.lower = view.lower();
            record->identity.top = view.top();
            record->frame = observation.frame();
            record->scheduler = &scheduler;
            record->trap = observation.trap();
            record->kind = Kind::tcp_immediate;
            record->family = Adapter::Family::none;
            // The immutable frame binds an effective accept/accept4 to its
            // exact outer socketcall number/selector on legacy profiles too.
            record->tcp_operation = tcp_operation;
            record->tcp_syscall = raw_call.value().number;
            record->tcp_linux = true;
            record->tcp_wait = thread.wait_registration.ticket();
            record->tcp_dispatch = thread.dispatch_count;
            record->live = true;
            return {};
        }
        const auto socket_operation =
            raw_call ? linux_udp_immediate_operation_for_call<Selected>(observation.frame(), scheduler, process)
                     : LinuxUdpImmediateOperation::none;
        if (socket_operation != LinuxUdpImmediateOperation::none && Adapter::syscall_trap(observation.trap()))
        {
            record->identity.capture = sequence;
            record->identity.epoch = stage.epoch_;
            record->identity.space = observation.space();
            record->identity.lower = view.lower();
            record->identity.top = view.top();
            record->frame = observation.frame();
            record->scheduler = &scheduler;
            record->trap = observation.trap();
            record->kind = Kind::linux_udp_immediate;
            record->family = Adapter::Family::none;
            record->site = {};
            record->opcode = {};
            if (socket_operation == LinuxUdpImmediateOperation::recvmsg
                || socket_operation == LinuxUdpImmediateOperation::read
                || socket_operation == LinuxUdpImmediateOperation::readv
                || Adapter::family(observation.frame()) == Adapter::Family::linux_udp_receive)
            {
                const auto plan = Adapter::prepare_copy(
                    observation.frame(),
                    observation.trap(),
                    hw::user_begin,
                    hw::user_end,
                    [&](uptr address, std::span<u8> bytes)
                    {
                        if (!executable(process.resources(), address, bytes.size()))
                        {
                            return Status::fault("Linux UDP restart opcode is not completely executable");
                        }
                        return uaccess::copy_from_user(observation.space(), bytes.data(), address, bytes.size());
                    },
                    Adapter::Family::linux_udp_receive
                );
                if (plan)
                {
                    record->family = Adapter::Family::linux_udp_receive;
                    record->site = plan.value().site;
                    record->opcode = plan.value().opcode;
                }
            }
            record->linux_udp_wait = thread.wait_registration.ticket();
            record->linux_udp_dispatch = thread.dispatch_count;
            record->linux_udp_operation = socket_operation;
            record->linux_udp_syscall = raw_call.value().number;
            record->live = true;
            return {};
        }
        // Unsupported instructions, other syscall families and MIPS BD keep normal
        // syscall behavior but obtain no restart authority.
        const auto family = Adapter::family(observation.frame());
        if (family != Adapter::Family::none)
        {
            capture_restart(*record, stage.epoch_, sequence, observation, process, view, scheduler, family);
        }
        // n64/PPC observation consumption still occurs while this view is
        // active. Runtime revokes this unbound record if that validation fails.
        return {};
    }

public:
    // Before observe(): makes the argument words that it reads of a socketcall
    // readable. Under `hold` no page of a shared file can be restored.
    static void prepare_words(
        const auto& observation,
        sched::ProcessControlBlock& process,
        BackendCapture::SpaceHold& hold
    )
    {
        using Socketcall = TcpSocketcall<Selected>;
        if constexpr (Socketcall::available)
        {
            if (process.resources().personality != sched::UserPersonality::linux
                || !Adapter::syscall_trap(observation.trap()))
            {
                return;
            }
            const auto route = Socketcall::route(Adapter::Bridge::snapshot(observation.frame()));
            if (!Socketcall::interval(route))
            {
                return;
            }
            const auto words = static_cast<uptr>(route.array);
            if (!arch::execution::user_range(observation.space(), words, socketcall_head, false))
            {
                restore_words(observation.space(), words, process, hold);
            }
        }
    }

    // Compatibility path for callers owning only the restart observer.
    Result<Trap> enter(
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler
    )
    {
        auto stage = stage_capture(process, thread, view, scheduler);
        if (!stage)
        {
            return stage.status();
        }
        auto observed = legacy_capture_.enter(scheduler, process, thread, view);
        if (!observed)
        {
            return observed.status();
        }
        if (auto status = observe(stage.value(), observed.value(), process, thread, view, scheduler); !status)
        {
            return status;
        }
        return observed.value().trap();
    }

    [[nodiscard]] u64 image(const sched::ThreadControlBlock& thread) const
    {
        const auto* record = owned(thread);
        return record ? record->identity.image : 0;
    }

    [[nodiscard]] Identity identity(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    ) const
    {
        const auto* record = owned(thread);
        if (!record || !record->live || record->kind != Kind::linux_restart
            || process.resources().personality != sched::UserPersonality::linux || process.pid() != thread.owner
            || !thread.native_active)
        {
            return {};
        }
        auto identity = record->identity;
        identity.space = process.resources().native_space;
        return identity;
    }

    [[nodiscard]] bool live(const Identity& identity) const
    {
        return resolve(identity) != nullptr;
    }

    template <typename Binding>
    requires(
        supported_binding<Binding> && !std::same_as<Binding, LinuxUdpReceiveBinding>
        && !std::same_as<Binding, ForkBinding>
    )
    bool bind(const Identity& identity, const Frame& frame, const Binding& binding)
    {
        auto* record = resolve(identity);
        if (!record || record->kind != Kind::linux_restart || record->bound || !family_admits<Binding>(record->family)
            || !same_frame(record->frame, frame) || !valid_binding(identity, binding)
            || !current_wait(*record, binding))
        {
            return false;
        }
        if constexpr (std::same_as<Binding, PtyReadBinding> || std::same_as<Binding, PtyWriteBinding>)
        {
            constexpr bool writing = std::same_as<Binding, PtyWriteBinding>;
            if (!terminal_call(
                    record->frame,
                    writing,
                    binding.fd,
                    binding.vectors.count != 0,
                    writing ? input_of(binding) : output_of(binding),
                    binding.vectors.count ? std::optional<usize>{binding.vectors.called()} : std::nullopt
                )
                || !terminal_count(
                    record->frame,
                    std::same_as<Binding, PtyWriteBinding>,
                    binding.vectors,
                    binding.count
                ))
            {
                return false;
            }
        }
        else if constexpr (std::same_as<Binding, ConsoleReadBinding>)
        {
            if (!terminal_call(record->frame, false, binding.fd, binding.vectored, binding.output, binding.count))
            {
                return false;
            }
        }
        else if constexpr (std::same_as<Binding, TerminalControlBinding> || std::same_as<Binding, ModuleCallBinding>)
        {
            const auto call = Adapter::Bridge::decode_call(record->frame, 1);
            if (!call || static_cast<i32>(call.value().arguments[0]) != binding.fd)
            {
                return false;
            }
        }
        else if constexpr (std::same_as<Binding, PipeBinding>)
        {
            auto call = Adapter::Bridge::decode_call(record->frame, 3);
            const auto operation = Adapter::Codec::syscall_number(
                binding.vectors.count ? abi::linux_user::Operation::readv : abi::linux_user::Operation::read
            );
            if (!call || !operation
                || (call.value().number != *operation
                    && (binding.vectors.count
                        || abi::linux_user::tcp_call<Selected>(call.value().number)
                               != abi::linux_user::TcpCall::recvfrom))
                || static_cast<i32>(call.value().arguments[0]) != binding.fd
                || call.value().arguments[1] != binding.output)
            {
                return false;
            }
            if (binding.vectors.count)
            {
                const auto bytes = binding.vectors.staged_count(sched::pipe_capacity);
                if (call.value().arguments[2] != binding.vectors.called() || !bytes || *bytes != binding.count)
                {
                    return false;
                }
            }
            else if (
                (call.value().arguments[2] < sched::pipe_capacity ? call.value().arguments[2] : sched::pipe_capacity)
                != binding.count
            )
            {
                return false;
            }
        }
        else if constexpr (std::same_as<Binding, PipeWriteBinding>)
        {
            auto call = Adapter::Bridge::decode_call(record->frame, 3);
            const auto operation = Adapter::Codec::syscall_number(
                binding.vectors.count ? abi::linux_user::Operation::writev : abi::linux_user::Operation::write
            );
            if (!call || !operation
                || (call.value().number != *operation
                    && (binding.vectors.count
                        || abi::linux_user::tcp_call<Selected>(call.value().number)
                               != abi::linux_user::TcpCall::sendto))
                || static_cast<i32>(call.value().arguments[0]) != binding.fd
                || call.value().arguments[1] != binding.input)
            {
                return false;
            }
            if (binding.vectors.count)
            {
                const auto bytes = binding.vectors.staged_count(static_cast<usize>(__INTPTR_MAX__));
                if (call.value().arguments[2] != binding.vectors.called() || !bytes || *bytes != binding.count)
                {
                    return false;
                }
            }
            else if (call.value().arguments[2] != binding.count)
            {
                return false;
            }
        }
        else if constexpr (std::same_as<Binding, FutexBinding>)
        {
            const auto call = Adapter::Bridge::decode_call(record->frame, 4);
            if (!call || call.value().number != binding.syscall || call.value().arguments[0] != binding.address
                || static_cast<u32>(call.value().arguments[1]) != binding.operation
                || static_cast<u32>(call.value().arguments[2]) != binding.expected
                || call.value().arguments[3] != binding.timeout_address)
            {
                return false;
            }
            // O32's stacked mask was copied at dispatch. Never fetch it
            // again during binding, handover or signal delivery.
            if constexpr (Selected != abi::linux_user::Profile::mips)
            {
                if (futex_wait_bitset(binding.operation)
                    && static_cast<u32>(Adapter::Bridge::template argument<5>(record->frame)) != binding.mask)
                {
                    return false;
                }
            }
        }
        else if constexpr (std::same_as<Binding, TcpBinding>)
        {
            if (!record->tcp_linux || !tcp_can_wait(record->tcp_operation))
            {
                return false;
            }
        }
        else
        {
            const auto& operation = binding.operation;
            // O32 passes waitid's rusage on the user stack. A restarted call
            // reads it again, so it needs no copy here.
            constexpr bool stacked = Selected == abi::linux_user::Profile::mips;
            const auto call = Adapter::Bridge::decode_call(record->frame, operation.siginfo && !stacked ? 5 : 4);
            if (!call || operation.big_endian != Adapter::Codec::profile.big_endian
                || ((operation.usage || operation.siginfo)
                    && operation.word_bytes != Adapter::Codec::profile.word_bytes))
            {
                return false;
            }
            const auto& a = call.value().arguments;
            if (operation.siginfo)
            {
                const auto number = Adapter::Codec::syscall_number(abi::linux_user::Operation::waitid);
                if (!number || call.value().number != *number || static_cast<u32>(a[0]) != operation.idtype
                    || (operation.idtype
                        && static_cast<u32>(a[1])
                               != static_cast<u32>(operation.idtype == 3 ? operation.pidfd : operation.selector))
                    || a[2] != operation.output || static_cast<u32>(a[3]) != operation.raw_options
                    || (!stacked && a[4] != operation.usage))
                {
                    return false;
                }
            }
            else
            {
                const auto number = Adapter::Codec::syscall_number(abi::linux_user::Operation::wait4);
                if (!number || call.value().number != *number || static_cast<i32>(a[0]) != operation.selector
                    || a[1] != operation.output || static_cast<u32>(a[2]) != operation.raw_options
                    || a[3] != operation.usage)
                {
                    return false;
                }
            }
        }
        bound_record<Binding>(*record) = binding;
        record->terminal = terminal_tag<Binding>();
        record->bound = true;
        return true;
    }

    [[nodiscard]] bool validate_bound(const Identity& identity, const Frame& frame, ForkBinding) const
    {
        const auto* record = resolve(identity);
        return record && !record->bound && record->family == Adapter::Family::fork_process
               && same_frame(record->frame, frame);
    }

    // Timed FUTEX_WAIT owns a captured continuation but cannot acquire a caught
    // handler restart permit. Completion authority is separate from restart.
    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] bool validate_bound(const Identity& identity, const Frame& frame, const Binding& binding) const
    {
        if constexpr (std::same_as<Binding, LinuxUdpReceiveBinding>)
        {
            const auto* record = resolve_linux_udp_receive_identity(identity);
            return record && !record->linux_udp_borrows && record->linux_udp_receive_binding == binding
                   && same_frame(record->frame, frame) && binding.ticket.generation
                   && current_linux_udp_wait(*record, binding);
        }
        const auto* record = resolve(identity);
        return record && record->kind == Kind::linux_restart && record->bound && family_admits<Binding>(record->family)
               && record->terminal == terminal_tag<Binding>() && bound_record<Binding>(*record) == binding
               && same_frame(record->frame, frame);
    }

    // A PTY write rearm may also carry the progress made before it.
    template <typename Binding>
    requires(
        std::same_as<Binding, PipeBinding> || std::same_as<Binding, PipeWriteBinding>
        || std::same_as<Binding, ChildBinding> || std::same_as<Binding, TcpBinding> || terminal_binding<Binding>
    )
    bool rearm(const Identity& identity, const Frame& frame, const Binding& before, const Binding& after)
    {
        // Scheduler has just armed the new ticket; resolve the immutable owner
        // without requiring its already-replaced old wait to remain current.
        auto* record = resolve(identity, false);
        if (!record || record->kind != Kind::linux_restart || !record->bound || !family_admits<Binding>(record->family)
            || record->terminal != terminal_tag<Binding>() || bound_record<Binding>(*record) != before
            || !same_frame(record->frame, frame) || !valid_binding(identity, after)
            || after.ticket.generation <= before.ticket.generation)
        {
            return false;
        }
        auto unchanged = after;
        unchanged.ticket = before.ticket;
        if constexpr (std::same_as<Binding, PtyWriteBinding>)
        {
            if (after.committed < before.committed)
            {
                return false;
            }
            unchanged.committed = before.committed;
        }
        if (unchanged != before || !current_wait(*record, after))
        {
            return false;
        }
        bound_record<Binding>(*record) = after;
        return true;
    }

    [[nodiscard]] bool validate_cancelled_pipe_write(
        const Identity& identity,
        const Frame& frame,
        const PipeWriteBinding& binding
    ) const
    {
        const auto* record = resolve(identity, false);
        const auto* thread =
            record && record->scheduler ? record->scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        const auto* process = thread ? record->scheduler->find(identity.pid) : nullptr;
        return record && record->kind == Kind::linux_restart && record->bound
               && record->family == Adapter::Family::pipe_write && record->terminal == Terminal::none
               && record->write_binding == binding && same_frame(record->frame, frame) && process
               && thread->syscall_pending
               && record->scheduler->observe_wait(
                      *process,
                      *thread,
                      binding.ticket,
                      sched::ThreadWaitReason::pipe_write,
                      binding.pipe
                  ) == sched::WaitCompletion::cancelled;
    }

    // A FUTEX_WAIT whose wait completed (woken, timed out or cancelled) and
    // whose owner has not produced its result yet: the binding still names
    // the record's capture and frame. validate_bound admits a pending wait
    // only, so a completed one can neither restart nor be published as one.
    [[nodiscard]] bool validate_completed_futex(
        const Identity& identity,
        const Frame& frame,
        const FutexBinding& binding
    ) const
    {
        const auto* record = resolve(identity, false);
        return record && record->kind == Kind::linux_restart && record->bound
               && family_admits<FutexBinding>(record->family) && record->terminal == terminal_tag<FutexBinding>()
               && record->futex_binding == binding && same_frame(record->frame, frame) && completed_futex_wait(*record);
    }

    bool advance_pipe_write(
        const Identity& identity,
        const Frame& frame,
        const PipeWriteBinding& before,
        const PipeWriteBinding& after
    )
    {
        auto* record = resolve(identity);
        if (!record || record->kind != Kind::linux_restart || !validate_bound(identity, frame, before)
            || !valid_binding(identity, after) || after.committed <= before.committed)
        {
            return false;
        }
        auto unchanged = after;
        unchanged.committed = before.committed;
        if (unchanged != before)
        {
            return false;
        }
        record->write_binding = after;
        return true;
    }

    template <typename Binding>
    requires supported_binding<Binding>
    void retire_binding(const sched::ThreadControlBlock* thread, const Binding& binding)
    {
        auto* record = thread ? owned(*thread) : nullptr;
        if (record && record->kind == Kind::linux_restart && record->live && record->bound
            && family_admits<Binding>(record->family) && record->terminal == terminal_tag<Binding>()
            && bound_record<Binding>(*record) == binding)
        {
            record->live = false;
            record->bound = false;
        }
    }

    // The binding of the console wait the record currently owns.
    [[nodiscard]] std::optional<ConsoleReadBinding> bound_console_read(
        const Identity& identity,
        const Frame& frame
    ) const
    {
        const auto* record = resolve(identity);
        if (!record || record->kind != Kind::linux_restart || !record->bound
            || record->terminal != Terminal::console_read || record->family != Adapter::Family::pipe_read
            || !same_frame(record->frame, frame))
        {
            return std::nullopt;
        }
        return record->console_binding;
    }

    // A console read binds every wait it arms: the first one binds, a later
    // one of the same re-dispatched call replaces the ticket.
    bool bind_console_read(const Identity& identity, const Frame& frame, const ConsoleReadBinding& binding)
    {
        const auto* record = resolve(identity, false);
        if (!record || record->kind != Kind::linux_restart)
        {
            return false;
        }
        if (!record->bound)
        {
            return bind(identity, frame, binding);
        }
        return rearm(identity, frame, record->console_binding, binding);
    }

    // During park preparation use the owner's original observation, even if a wake won since.
    [[nodiscard]] std::optional<ModuleCallBinding> bound_module_call(
        const Identity& identity,
        const Frame& frame,
        const sched::SchedulerState::WaitSnapshot* wait = nullptr
    ) const
    {
        const auto* record = resolve(identity, !wait);
        if (!record || !record->bound || record->terminal != Terminal::module_call || !same_frame(record->frame, frame))
        {
            return std::nullopt;
        }
        const auto& binding = record->module_binding;
        if (wait && wait->observe(binding.ticket, binding.reason, binding.key) != sched::WaitCompletion::none)
        {
            return std::nullopt;
        }
        return binding;
    }

    // A module file call binds every wait it arms: the first one binds, a
    // later one of the same re-dispatched call replaces the ticket. The key may
    // change: a call sleeps in its service and then waits for its restart.
    bool bind_module_call(const Identity& identity, const Frame& frame, const ModuleCallBinding& binding)
    {
        const auto* record = resolve(identity, false);
        if (!record || record->kind != Kind::linux_restart)
        {
            return false;
        }
        if (record->bound && record->terminal == Terminal::module_call && record->module_binding.key != binding.key
            && record->module_binding.fd == binding.fd
            && binding.ticket.generation > record->module_binding.ticket.generation)
        {
            release_terminal(identity, frame, false);
        }
        if (!record->bound)
        {
            return bind(identity, frame, binding);
        }
        return record->terminal == Terminal::module_call && rearm(identity, frame, record->module_binding, binding);
    }

    // The job-control park the record currently owns.
    [[nodiscard]] std::optional<TerminalControlBinding> bound_terminal_control(
        const Identity& identity,
        const Frame& frame
    ) const
    {
        const auto* record = resolve(identity);
        if (!record || record->kind != Kind::linux_restart || !record->bound
            || record->terminal != Terminal::job_control || !same_frame(record->frame, frame))
        {
            return std::nullopt;
        }
        return record->control_binding;
    }

    // Unbinds the terminal wait the record holds for this frame and keeps the
    // capture live, so the re-dispatched call can bind its next wait: a
    // job-control park replaces a data wait, and a data wait follows a park.
    // `parks_only` leaves data-wait bindings alone.
    void release_terminal(const Identity& identity, const Frame& frame, bool parks_only)
    {
        auto* record = const_cast<Record*>(resolve(identity, false));
        if (!record || record->kind != Kind::linux_restart || !record->bound || record->terminal == Terminal::none
            || !same_frame(record->frame, frame) || (parks_only && record->terminal != Terminal::job_control))
        {
            return;
        }
        record->bound = false;
        record->terminal = Terminal::none;
    }

    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] Result<BoundRestartPermit<Binding>> prepare_restart(
        const Identity& identity,
        const Frame& frame,
        const Binding& binding
    ) const
    {
        if (!validate_bound(identity, frame, binding))
        {
            return Status::denied("syscall restart origin identity or wait changed");
        }
        if constexpr (std::same_as<Binding, PipeWriteBinding> || std::same_as<Binding, PtyWriteBinding>)
        {
            if (binding.committed)
            {
                return Status::unsupported("pipe write progress cannot restart after a handler");
            }
        }
        if constexpr (std::same_as<Binding, FutexBinding>)
        {
            if (binding.timeout_address)
            {
                return Status::unsupported("timed FUTEX_WAIT cannot restart after a handler");
            }
        }
        const auto* record = restart_record<Binding>(identity);
        if (!record || !family_admits<Binding>(record->family) || !record->site.bytes)
        {
            return Status::unsupported("syscall restart has no captured opcode qualification");
        }
        auto plan = Adapter::prepare(
            record->frame,
            record->trap,
            std::span<const u8>{record->opcode}.first(record->site.bytes),
            arch::execution::user_begin,
            arch::execution::user_end,
            record->family
        );
        if (!plan)
        {
            return plan.status();
        }
        return BoundRestartPermit<Binding>(this, identity, binding, record->frame, record->trap, plan.value());
    }

    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] bool validate_restart(
        const BoundRestartPermit<Binding>& permit,
        const Identity& identity,
        const Frame& frame,
        const Binding& binding
    ) const
    {
        const auto prepared = prepare_restart(identity, frame, binding);
        return prepared && permit.authority_ == this && permit.identity_ == identity && permit.binding_ == binding
               && same_frame(permit.capture_, prepared.value().capture_)
               && same_frame(permit.plan_.frame, prepared.value().plan_.frame)
               && permit.plan_.opcode == prepared.value().plan_.opcode
               && permit.plan_.site.instruction == prepared.value().plan_.site.instruction
               && permit.plan_.site.bytes == prepared.value().plan_.site.bytes
               && permit.plan_.site.thumb == prepared.value().plan_.site.thumb
               && permit.plan_.ppc_result == prepared.value().plan_.ppc_result;
    }

    template <typename Binding>
    requires supported_binding<Binding>
    bool consume_restart(
        const BoundRestartPermit<Binding>& permit,
        const Identity& identity,
        const Frame& frame,
        const Binding& binding
    )
    {
        if (!validate_restart(permit, identity, frame, binding))
        {
            return false;
        }
        auto* record = const_cast<Record*>(restart_record<Binding>(identity));
        if (!record)
        {
            return false;
        }
        record->live = false;
        record->bound = false;
        return true;
    }

    [[nodiscard]] Result<TcpImmediateCapture> tcp_immediate_capture(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    )
    {
        auto* record = owned(thread);
        if (!record || !record->live || record->kind != Kind::tcp_immediate || record->bound
            || process.pid() != thread.owner || !record->scheduler || record->scheduler->find(process.pid()) != &process
            || record->scheduler->find_thread(process.pid(), thread.tid) != &thread)
        {
            return Status::denied("TCP immediate capture is absent or already claimed");
        }
        record->bound = true;
        TcpImmediateCapture
            capture{*this, record->identity, record->tcp_operation, record->tcp_syscall, record->tcp_linux};
        if (!capture.live())
        {
            return Status::denied("TCP immediate capture has no current image");
        }
        return capture;
    }

    // Transfer the frame, even if the opcode could not qualify for restart.
    void defer_tcp(const sched::ThreadControlBlock& thread)
    {
        auto* record = owned(thread);
        if (record && record->kind == Kind::tcp_immediate && record->bound && record->live && record->tcp_linux
            && tcp_can_wait(record->tcp_operation))
        {
            record->kind = Kind::linux_restart;
            record->family = Adapter::Family::tcp_connect;
            record->terminal = Terminal::none;
            record->bound = false;
        }
    }

    // Only the completed poll owner can borrow the original copy authority again.
    bool resume_tcp(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread,
        const TcpBinding& binding
    )
    {
        auto* record = resolve(identity(process, thread), false);
        if (!record || !record->bound || record->family != Adapter::Family::tcp_connect
            || record->tcp_binding != binding || thread.wait_registration.ticket() != binding.ticket
            || thread.wait_registration.active() || !thread.syscall_pending
            || (thread.wait_registration.completion() != sched::WaitCompletion::ready
                && thread.wait_registration.completion() != sched::WaitCompletion::timeout))
        {
            return false;
        }
        record->kind = Kind::tcp_immediate;
        record->bound = false;
        record->tcp_wait = binding.ticket;
        record->tcp_dispatch = thread.dispatch_count;
        return true;
    }

    // Only the frozen trap can carry unclaimed copy authority across a pick.
    [[nodiscard]] bool resume_deferred_socket(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    )
    {
        auto* record = owned(thread);
        if (!thread.syscall_deferred || !thread.syscall_pending || !thread.native_active || !record || !record->live
            || record->bound || !record->scheduler
            || (record->kind != Kind::tcp_immediate && record->kind != Kind::linux_udp_immediate))
        {
            return false;
        }
        const bool tcp = record->kind == Kind::tcp_immediate;
        const auto personality =
            tcp && !record->tcp_linux ? sched::UserPersonality::native : sched::UserPersonality::linux;
        const auto& identity = record->identity;
        auto& scheduler = *record->scheduler;
        const auto epoch = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (!identity.image || !identity.capture || !identity.epoch || !epoch || epoch.value() != identity.epoch
            || scheduler.find(identity.pid) != &process || scheduler.find_thread(identity.pid, identity.tid) != &thread
            || scheduler.current_thread() != &thread || scheduler.current_pid() != identity.pid || process.departed()
            || process.resources().personality != personality
            || !same_space(process.resources().native_space, identity.space)
            || !same_frame(thread.native_frame, record->frame))
        {
            return false;
        }
        const auto wait = scheduler.wait_snapshot(process, thread);
        if (wait.state != sched::ProcessState::running || wait.active
            || wait.ticket != (tcp ? record->tcp_wait : record->linux_udp_wait))
        {
            return false;
        }
        auto& dispatch = tcp ? record->tcp_dispatch : record->linux_udp_dispatch;
        dispatch = thread.dispatch_count;
        return true;
    }

    [[nodiscard]] bool has_tcp_immediate(const sched::ThreadControlBlock& thread) const
    {
        const auto* record = owned(thread);
        return record && record->live && !record->bound && record->kind == Kind::tcp_immediate;
    }

    [[nodiscard]] bool has_linux_udp_immediate(const sched::ThreadControlBlock& thread) const
    {
        const auto* record = owned(thread);
        return record && record->live && !record->bound && record->kind == Kind::linux_udp_immediate;
    }

    [[nodiscard]] Result<LinuxUdpImmediateCapture> linux_udp_immediate_capture(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    )
    {
        auto* record = owned(thread);
        if (!record || !record->live || record->kind != Kind::linux_udp_immediate || record->bound
            || process.pid() != thread.owner || !record->scheduler || record->scheduler->find(process.pid()) != &process
            || record->scheduler->find_thread(process.pid(), thread.tid) != &thread)
        {
            return Status::denied("Linux UDP immediate capture is absent or already claimed");
        }
        record->bound = true;
        LinuxUdpImmediateCapture
            capture(*this, record->identity, record->linux_udp_operation, record->linux_udp_syscall);
        if (!capture.live())
        {
            return Status::denied("Linux UDP immediate capture has no current image");
        }
        return capture;
    }

    [[nodiscard]] Status bind_linux_udp_receive(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& binding
    )
    {
        auto* record = resolve_linux_udp_receive(capture);
        if (!record || record->linux_udp_borrows || record->linux_udp_receive_binding.ticket.generation
            || !same_frame(record->frame, frame) || !valid_linux_udp_binding(record->identity, binding, true)
            || binding.request_sequence != binding.ticket.generation
            || !same_linux_udp_request(record->linux_udp_receive_binding, binding)
            || !current_linux_udp_wait(*record, binding, sched::WaitCompletion::none))
        {
            return Status::denied("Linux UDP receive bind lost staged authority");
        }
        record->linux_udp_receive_binding = binding;
        return {};
    }

    [[nodiscard]] bool validate_linux_udp_receive(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& binding,
        std::optional<sched::WaitCompletion> cause = std::nullopt
    ) const
    {
        const auto* record = resolve_linux_udp_receive(capture);
        return record && record->linux_udp_receive_binding == binding && same_frame(record->frame, frame)
               && (binding.ticket.generation ? current_linux_udp_wait(*record, binding, cause)
                                             : current_linux_udp_access(capture.identity_, binding));
    }

    [[nodiscard]] Status rearm_linux_udp_receive(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& before,
        const LinuxUdpReceiveBinding& after
    )
    {
        auto* record = resolve_linux_udp_receive(capture);
        auto unchanged = after;
        unchanged.ticket = before.ticket;
        if (!record || record->linux_udp_borrows || record->linux_udp_receive_binding != before
            || !same_frame(record->frame, frame) || unchanged != before
            || after.ticket.generation <= before.ticket.generation
            || !valid_linux_udp_binding(record->identity, after, true)
            || !current_linux_udp_wait(*record, after, sched::WaitCompletion::none))
        {
            return Status::denied("Linux UDP receive rearm changed original authority");
        }
        record->linux_udp_receive_binding = after;
        return {};
    }

    [[nodiscard]] Result<LinuxUdpReceiveBorrow> acquire_linux_udp_receive_access(
        const LinuxUdpReceiveCapture& capture,
        const LinuxUdpReceiveBinding& binding
    )
    {
        auto* record = resolve_linux_udp_receive(capture);
        if (!record || !current_linux_udp_access(capture.identity_, binding)
            || record->linux_udp_borrows == static_cast<u16>(~u16{0}))
        {
            return Status::denied("Linux UDP receive has no current borrow authority");
        }
        ++record->linux_udp_borrows;
        return LinuxUdpReceiveBorrow(*this, record->identity, binding);
    }

    [[nodiscard]] bool linux_udp_receive_borrowed(const LinuxUdpReceiveCapture& capture) const
    {
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity)
        {
            return false;
        }
        const auto& record = records_[identity.lease.slot];
        return same_native_udp_owner(record.identity, identity) && record.linux_udp_borrows;
    }

    [[nodiscard]] Status retire_linux_udp_receive(
        const LinuxUdpReceiveCapture& capture,
        const LinuxUdpReceiveBinding& binding
    )
    {
        net::check_service_gate("SyscallOriginTable::retire_linux_udp_receive");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity)
        {
            return Status::denied("foreign Linux UDP receive capture");
        }
        auto& record = records_[identity.lease.slot];
        if (record.kind != Kind::linux_udp_receive || !same_native_udp_owner(record.identity, identity)
            || record.linux_udp_receive_binding != binding)
        {
            return Status::denied("Linux UDP receive retirement lost exact origin");
        }
        if (record.linux_udp_borrows)
        {
            return Status::busy("Linux UDP receive retirement has a live borrow");
        }
        record.live = false;
        record.bound = false;
        return {};
    }

    // Publication is one-shot and can only consume a current staged/ready owner.
    // No borrow survives this operation, including failure paths.
    [[nodiscard]] Status consume_linux_udp_receive(
        const LinuxUdpReceiveCapture& capture,
        const LinuxUdpReceiveBinding& binding
    )
    {
        auto* record = resolve_linux_udp_receive(capture);
        if (!record || record->linux_udp_borrows || !current_linux_udp_access(capture.identity_, binding))
        {
            return Status::denied("Linux UDP receive publication lost exact authority");
        }
        record->live = false;
        record->bound = false;
        return {};
    }

    // Recipient-side EINTR authority is separate from a current-image borrow
    // and from restart permits. A ready wake alone has not consumed a packet.
    [[nodiscard]] Status consume_linux_udp_receive_interruption(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& binding
    )
    {
        auto* record = resolve_linux_udp_receive(capture);
        if (!record || record->linux_udp_borrows || !binding.ticket.generation
            || record->linux_udp_receive_binding != binding || !same_frame(record->frame, frame)
            || !current_linux_udp_wait(*record, binding))
        {
            return Status::denied("Linux UDP interruption lost exact published authority");
        }
        record->live = false;
        record->bound = false;
        return {};
    }

    // This identity belongs only to the dedicated receive kind. Ordinary
    // identity()/resolve() remain unable to grant UDP restart authority.
    [[nodiscard]] Result<Identity> linux_udp_receive_identity(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& binding
    ) const
    {
        if (capture.owner_ != this || !validate_bound(capture.identity_, frame, binding))
        {
            return Status::denied("Linux UDP restart identity has no current exact receive");
        }
        return capture.identity_;
    }

    [[nodiscard]] Result<bool> linux_udp_receive_restart_qualified(
        const LinuxUdpReceiveCapture& capture,
        const Frame& frame,
        const LinuxUdpReceiveBinding& binding
    ) const
    {
        const auto identity = linux_udp_receive_identity(capture, frame, binding);
        if (!identity)
        {
            return identity.status();
        }
        const auto* record = resolve_linux_udp_receive_identity(identity.value());
        return record->family == Adapter::Family::linux_udp_receive && record->site.bytes;
    }

    [[nodiscard]] Result<NativeUdpCapture> native_udp_capture(
        const sched::ProcessControlBlock& process,
        const sched::ThreadControlBlock& thread
    ) const
    {
        const auto* record = owned(thread);
        if (!record || record->kind != Kind::native_udp_receive || record->bound || process.pid() != thread.owner
            || record->scheduler == nullptr || record->scheduler->find(process.pid()) != &process
            || record->scheduler->find_thread(process.pid(), thread.tid) != &thread
            || record->scheduler->current_thread() != &thread || thread.state != sched::ProcessState::running)
        {
            return Status::denied("native UDP receive has no unbound captured owner");
        }
        const NativeUdpCapture capture(this, record->identity);
        if (!resolve_native_udp(capture))
        {
            return Status::denied("native UDP receive capture is not current");
        }
        return capture;
    }

    Status bind_native_udp(const NativeUdpCapture& capture, const Frame& frame, const NativeUdpReceiveBinding& binding)
    {
        auto* record = resolve_native_udp(capture);
        if (!record || record->bound || !same_frame(record->frame, frame)
            || binding.request != binding.ticket.generation || !valid_native_udp_binding(record->identity, binding)
            || !native_udp_operation_matches(record->frame, binding.operation)
            || !current_native_udp_wait(*record, binding, NativeUdpWaitState::pending))
        {
            return Status::denied("native UDP binding does not own the captured pending request");
        }
        record->native_udp_binding = binding;
        record->bound = true;
        return {};
    }

    [[nodiscard]] bool validate_native_udp(
        const NativeUdpCapture& capture,
        const Frame& frame,
        const NativeUdpReceiveBinding& binding,
        NativeUdpWaitState state
    ) const
    {
        const auto* record = resolve_native_udp(capture);
        return record && record->bound && record->native_udp_binding == binding && same_frame(record->frame, frame)
               && current_native_udp_wait(*record, binding, state);
    }

    Status rearm_native_udp(
        const NativeUdpCapture& capture,
        const Frame& frame,
        const NativeUdpReceiveBinding& before,
        const NativeUdpReceiveBinding& after
    )
    {
        auto* record = resolve_native_udp(capture);
        if (!record || !record->bound || record->native_udp_binding != before || !same_frame(record->frame, frame)
            || !valid_native_udp_binding(record->identity, after)
            || after.ticket.generation <= before.ticket.generation)
        {
            return Status::denied("native UDP rearm lost its original captured binding");
        }
        auto unchanged = after;
        unchanged.ticket = before.ticket;
        if (unchanged != before || !current_native_udp_wait(*record, after, NativeUdpWaitState::pending))
        {
            return Status::denied("native UDP rearm changed its request or scheduler owner");
        }
        record->native_udp_binding = after;
        return {};
    }

    void retire_native_udp(const NativeUdpCapture& capture, const NativeUdpReceiveBinding& binding)
    {
        net::check_service_gate("SyscallOriginTable::retire_native_udp");
        if (capture.owner_ != this || capture.identity_.lease.pool != pool_ || capture.identity_.lease.slot >= capacity)
        {
            return;
        }
        auto& record = records_[capture.identity_.lease.slot];
        if (record.kind == Kind::native_udp_receive && record.live && record.bound
            && same_native_udp_owner(record.identity, capture.identity_) && record.native_udp_binding == binding)
        {
            record.live = false;
            record.bound = false;
        }
    }

    [[nodiscard, gnu::noinline]] static bool same_frame(const Frame& a, const Frame& b)
    {
#ifdef OK_NET_POINT
        OK_NET_POINT(comparisons, 1);
#endif
        // Compare the defined words in one reduction, skipping FP alignment padding.
        constexpr usize prefix = offsetof(Frame, gs_base) + sizeof(uptr);
        constexpr usize words = (prefix + sizeof(Frame::fp_state)) / sizeof(uptr);
        static_assert(prefix == 37 * sizeof(uptr) && sizeof(Frame::fp_state) % sizeof(uptr) == 0);
        const auto word = [](const Frame& frame, usize index)
        {
            const usize at = index * sizeof(uptr);
            const usize offset = at < prefix ? at : at - prefix + offsetof(Frame, fp_state);
            uptr value;
            __builtin_memcpy(&value, reinterpret_cast<const std::byte*>(&frame) + offset, sizeof(value));
            return value;
        };
        return [&]<usize... I>(std::index_sequence<I...>)
        { return ((word(a, I) ^ word(b, I)) | ...) == 0; }(std::make_index_sequence<words>{});
    }

    [[nodiscard]] static bool same_space(Space a, Space b)
    {
        return a.root == b.root && a.slot == b.slot && a.generation == b.generation;
    }

    void fields(auto&& visit)
    {
        visit(records_);
        legacy_capture_.fields(visit);
    }

private:
    // Bytes of a socketcall's argument array that observe() reads.
    static constexpr usize socketcall_head = 8;

    // Drops `hold`, restores the words and takes it (again), so also after a
    // call without one. A shrink may revoke the page again meanwhile: bounded
    // retries. The space keeps its handle until this thread leaves the CPU.
    [[gnu::noinline]] static void restore_words(
        Space space,
        uptr words,
        sched::ProcessControlBlock& process,
        BackendCapture::SpaceHold& hold
    )
    {
        for (usize retry = 0; retry < uaccess::max_retries; ++retry)
        {
            hold.reset();
            const bool readable = uaccess::user_range(space, words, socketcall_head);
            hold.emplace(process.resources().vm().mm);
            if (!readable || arch::execution::user_range(space, words, socketcall_head, false))
            {
                return;
            }
        }
    }

    enum class Terminal : u8
    {
        none,
        pty_read,
        pty_write,
        console_read,
        job_control,
        module_call
    };

    struct Record
    {
        Identity identity{};
        Frame frame{};
        Trap trap{};
        typename Adapter::Site site{};
        std::array<u8, 4> opcode{};
        PipeBinding binding{};
        PipeWriteBinding write_binding{};
        FutexBinding futex_binding{};
        ChildBinding child_binding{};
        TcpBinding tcp_binding{};
        NativeUdpReceiveBinding native_udp_binding{};
        LinuxUdpReceiveBinding linux_udp_receive_binding{};
        PtyReadBinding pty_read_binding{};
        PtyWriteBinding pty_write_binding{};
        ConsoleReadBinding console_binding{};
        TerminalControlBinding control_binding{};
        ModuleCallBinding module_binding{};
        Terminal terminal{Terminal::none};
        u16 linux_udp_borrows{};
        bool linux_udp_revoke_pending{}, linux_udp_retire_pending{};
        LinuxUdpImmediateOperation linux_udp_operation{LinuxUdpImmediateOperation::none};
        u32 linux_udp_syscall{};
        sched::WaitTicket linux_udp_wait{};
        u64 linux_udp_dispatch{};
        abi::linux_user::TcpCall tcp_operation{abi::linux_user::TcpCall::none};
        u32 tcp_syscall{};
        sched::WaitTicket tcp_wait{};
        u64 tcp_dispatch{};
        bool tcp_linux{};
        Kind kind{Kind::none};
        typename Adapter::Family family{Adapter::Family::none};
        sched::SchedulerState* scheduler{};
        bool live{}, bound{};
    };

    // Keeps the trapped call restartable: its frame, trap and the instruction
    // it entered by. Without a readable site it gets no restart authority.
    void capture_restart(
        Record& record,
        u64 epoch,
        u64 sequence,
        const auto& observation,
        const sched::ProcessControlBlock& process,
        const arch::execution::KernelEntryStackView& view,
        sched::SchedulerState& scheduler,
        typename Adapter::Family family
    )
    {
        namespace hw = arch::execution;
        // Save the original frame once. Rewind only when a restart is admitted.
        const auto site = Adapter::locate(observation.frame(), observation.trap(), hw::user_begin, hw::user_end);
        if (!site || family == Adapter::Family::none)
        {
            return;
        }
        std::array<u8, 4> opcode{};
        const auto bytes = std::span<u8>{opcode}.first(site.value().bytes);
        const auto address = site.value().instruction;
        if (!executable(process.resources(), address, bytes.size())
            || !uaccess::copy_from_user(observation.space(), bytes.data(), address, bytes.size())
            || !Adapter::instruction(site.value(), bytes))
        {
            return;
        }
        record.identity.capture = sequence;
        record.identity.epoch = epoch;
        record.identity.space = observation.space();
        record.identity.lower = view.lower();
        record.identity.top = view.top();
        record.frame = observation.frame();
        record.scheduler = &scheduler;
        record.trap = observation.trap();
        record.family = family;
        record.kind = Kind::linux_restart;
        record.site = site.value();
        record.opcode = opcode;
        record.live = true;
    }

    static void revoke_record(Record& record)
    {
        // revoke() for the owner (its CPU, or the kernel lock), revoke_lease under the lock.
        if (record.linux_udp_borrows)
        {
            record.linux_udp_revoke_pending = true;
        }
        else
        {
            record.live = false;
            record.bound = false;
        }
    }

    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] static constexpr Terminal terminal_tag()
    {
        if constexpr (std::same_as<Binding, PtyReadBinding>)
        {
            return Terminal::pty_read;
        }
        else if constexpr (std::same_as<Binding, PtyWriteBinding>)
        {
            return Terminal::pty_write;
        }
        else if constexpr (std::same_as<Binding, ConsoleReadBinding>)
        {
            return Terminal::console_read;
        }
        else if constexpr (std::same_as<Binding, TerminalControlBinding>)
        {
            return Terminal::job_control;
        }
        else if constexpr (std::same_as<Binding, ModuleCallBinding>)
        {
            return Terminal::module_call;
        }
        else
        {
            return Terminal::none;
        }
    }

    // A job-control park belongs to a terminal read, write or checked request.
    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] static constexpr bool family_admits(typename Adapter::Family family)
    {
        if constexpr (std::same_as<Binding, TerminalControlBinding>)
        {
            return family == Adapter::Family::pipe_read || family == Adapter::Family::pipe_write
                   || family == Adapter::Family::terminal_control;
        }
        // A module file's read, readv, write, writev, ioctl, pread64 or pwrite64.
        else if constexpr (std::same_as<Binding, ModuleCallBinding>)
        {
            return family == Adapter::Family::pipe_read || family == Adapter::Family::pipe_write
                   || family == Adapter::Family::module_call;
        }
        else
        {
            return family == binding_family<Binding>();
        }
    }

    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] static constexpr typename Adapter::Family binding_family()
    {
        if constexpr (
            std::same_as<Binding, PipeBinding> || std::same_as<Binding, PtyReadBinding>
            || std::same_as<Binding, ConsoleReadBinding>
        )
        {
            return Adapter::Family::pipe_read;
        }
        else if constexpr (std::same_as<Binding, PtyWriteBinding>)
        {
            return Adapter::Family::pipe_write;
        }
        else if constexpr (std::same_as<Binding, PipeWriteBinding>)
        {
            return Adapter::Family::pipe_write;
        }
        else if constexpr (std::same_as<Binding, FutexBinding>)
        {
            return Adapter::Family::futex_wait;
        }
        else if constexpr (std::same_as<Binding, ForkBinding>)
        {
            return Adapter::Family::fork_process;
        }
        else if constexpr (std::same_as<Binding, LinuxUdpReceiveBinding>)
        {
            return Adapter::Family::linux_udp_receive;
        }
        else
        {
            if constexpr (std::same_as<Binding, TcpBinding>)
            {
                return Adapter::Family::tcp_connect;
            }
            return Adapter::Family::child_wait;
        }
    }

    template <typename Binding, typename RecordType>
    requires supported_binding<Binding>
    [[nodiscard]] static auto& bound_record(RecordType& record)
    {
        if constexpr (std::same_as<Binding, PipeBinding>)
        {
            return record.binding;
        }
        else if constexpr (std::same_as<Binding, PtyReadBinding>)
        {
            return record.pty_read_binding;
        }
        else if constexpr (std::same_as<Binding, PtyWriteBinding>)
        {
            return record.pty_write_binding;
        }
        else if constexpr (std::same_as<Binding, ConsoleReadBinding>)
        {
            return record.console_binding;
        }
        else if constexpr (std::same_as<Binding, TerminalControlBinding>)
        {
            return record.control_binding;
        }
        else if constexpr (std::same_as<Binding, ModuleCallBinding>)
        {
            return record.module_binding;
        }
        else if constexpr (std::same_as<Binding, PipeWriteBinding>)
        {
            return record.write_binding;
        }
        else if constexpr (std::same_as<Binding, FutexBinding>)
        {
            return record.futex_binding;
        }
        else if constexpr (std::same_as<Binding, LinuxUdpReceiveBinding>)
        {
            return record.linux_udp_receive_binding;
        }
        else if constexpr (std::same_as<Binding, TcpBinding>)
        {
            return record.tcp_binding;
        }
        else
        {
            return record.child_binding;
        }
    }

    template <typename Binding>
    requires supported_binding<Binding>
    [[nodiscard]] const Record* restart_record(const Identity& identity) const
    {
        if constexpr (std::same_as<Binding, LinuxUdpReceiveBinding>)
        {
            return resolve_linux_udp_receive_identity(identity);
        }
        else
        {
            // validate_bound already checked the ticket under task.
            return resolve(identity, false);
        }
    }

    [[nodiscard]] static bool current_bound_wait(const Record& record)
    {
        if (record.kind == Kind::native_udp_receive)
        {
            return current_native_udp_wait(record, record.native_udp_binding, NativeUdpWaitState::pending)
                   || current_native_udp_wait(record, record.native_udp_binding, NativeUdpWaitState::ready)
                   || current_native_udp_wait(record, record.native_udp_binding, NativeUdpWaitState::cancelled)
                   || current_native_udp_wait(record, record.native_udp_binding, NativeUdpWaitState::interrupted);
        }
        if (record.kind == Kind::linux_udp_receive)
        {
            return current_linux_udp_wait(record, record.linux_udp_receive_binding);
        }
        if (record.kind != Kind::linux_restart)
        {
            return false;
        }
        if (record.terminal == Terminal::job_control)
        {
            return current_wait(record, record.control_binding);
        }
        if (record.terminal == Terminal::module_call)
        {
            return current_wait(record, record.module_binding);
        }
        switch (record.family)
        {
            case Adapter::Family::pipe_read:
                return record.terminal == Terminal::pty_read       ? current_wait(record, record.pty_read_binding)
                       : record.terminal == Terminal::console_read ? current_wait(record, record.console_binding)
                                                                   : current_wait(record, record.binding);
            case Adapter::Family::pipe_write:
                return record.terminal == Terminal::pty_write ? current_wait(record, record.pty_write_binding)
                                                              : current_wait(record, record.write_binding);
            case Adapter::Family::futex_wait:
                return current_wait(record, record.futex_binding);
            case Adapter::Family::tcp_connect:
                return current_wait(record, record.tcp_binding);
            case Adapter::Family::child_wait:
                return current_wait(record, record.child_binding);
            default:
                return false;
        }
    }

    [[nodiscard]] const Record* owned(const sched::ThreadControlBlock& thread) const
    {
        smp::check_owner_or_bkl(thread.owner, thread.tid, "SyscallOriginTable::owned");
        if (thread.entry_stack.pool != pool_ || thread.entry_stack.slot >= capacity)
        {
            return nullptr;
        }
        const auto& record = records_[thread.entry_stack.slot];
        return record.identity.lease == thread.entry_stack && record.identity.pid == thread.owner
                       && record.identity.tid == thread.tid
                   ? &record
                   : nullptr;
    }

    Record* owned(const sched::ThreadControlBlock& thread)
    {
        return const_cast<Record*>(static_cast<const SyscallOriginTable*>(this)->owned(thread));
    }

    [[nodiscard]] const Record* resolve(const Identity& identity, bool check_wait = true) const
    {
        // An empty identity (a call with no capture) names no record.
        if (identity.lease.pool != pool_ || identity.lease.slot >= capacity || !identity.capture || !identity.epoch
            || !identity.image || !identity.pid || !identity.tid)
        {
            return nullptr;
        }
        smp::check_owner_or_bkl(identity.pid, identity.tid, "SyscallOriginTable::resolve");
        const auto& record = records_[identity.lease.slot];
        const auto retained = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (record.kind != Kind::linux_restart || !record.live || record.identity != identity || !retained
            || retained.value() != identity.epoch)
        {
            return nullptr;
        }
        const auto* process = record.scheduler ? record.scheduler->find(identity.pid) : nullptr;
        const auto* thread = record.scheduler ? record.scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        if (!process || process->resources().personality != sched::UserPersonality::linux || !thread
            || !thread->native_active || owned(*thread) != &record
            || !same_space(process->resources().native_space, identity.space)
            || !same_frame(thread->native_frame, record.frame)
            || (check_wait && record.bound && !current_bound_wait(record)))
        {
            return nullptr;
        }
        return &record;
    }

    Record* resolve(const Identity& identity, bool check_wait = true)
    {
        return const_cast<Record*>(static_cast<const SyscallOriginTable*>(this)->resolve(identity, check_wait));
    }

    [[nodiscard]] static bool same_native_udp_owner(const Identity& current, const Identity& captured)
    {
        return current.lease == captured.lease && current.pid == captured.pid && current.tid == captured.tid
               && current.image == captured.image && current.capture == captured.capture
               && current.epoch == captured.epoch && current.lower == captured.lower && current.top == captured.top;
    }

    [[nodiscard]] bool current_immediate(const Identity& id, Kind kind) const
    {
        const auto& record = records_[id.lease.slot];
        return record.live && record.bound && record.kind == kind && record.identity.capture == id.capture
               && record.identity.epoch == id.epoch && record.identity.lease.generation == id.lease.generation;
    }

    [[nodiscard]] const Record* resolve_linux_udp_immediate(const LinuxUdpImmediateCapture& capture) const
    {
#ifdef OK_NET_POINT
        OK_NET_POINT(validations, 1);
#endif
        net::check_service_gate("SyscallOriginTable::resolve_linux_udp_immediate");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity || !identity.pid
            || !identity.tid || !identity.image || !identity.capture || !identity.epoch)
        {
            return nullptr;
        }
        const auto& record = records_[identity.lease.slot];
        const auto epoch = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (!record.live || !record.bound || record.kind != Kind::linux_udp_immediate || record.identity != identity
            || !epoch || epoch.value() != identity.epoch || record.linux_udp_operation != capture.operation_
            || record.linux_udp_syscall != capture.syscall_)
        {
            return nullptr;
        }
        const auto* process = record.scheduler ? record.scheduler->find(identity.pid) : nullptr;
        const auto* thread = record.scheduler ? record.scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        const auto wait = process && thread ? record.scheduler->wait_snapshot(*process, *thread)
                                            : sched::SchedulerState::WaitSnapshot{};
        if (!process || !thread || process->resources().personality != sched::UserPersonality::linux
            || process->departed() || !thread->native_active || !thread->syscall_pending || owned(*thread) != &record
            || wait.state != sched::ProcessState::running || wait.active || wait.ticket != record.linux_udp_wait
            || thread->dispatch_count != record.linux_udp_dispatch || record.scheduler->current_thread() != thread
            || record.scheduler->current_pid() != identity.pid
            || !same_space(process->resources().native_space, identity.space)
            || !same_frame(thread->native_frame, record.frame))
        {
            return nullptr;
        }
        return &record;
    }

    [[nodiscard]] const Record* resolve_tcp_immediate(const TcpImmediateCapture& capture) const
    {
#ifdef OK_NET_POINT
        OK_NET_POINT(validations, 1);
#endif
        net::check_service_gate("SyscallOriginTable::resolve_tcp_immediate");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity || !identity.pid
            || !identity.tid || !identity.image || !identity.capture || !identity.epoch)
        {
            return nullptr;
        }
        const auto& record = records_[identity.lease.slot];
        const auto epoch = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (!record.live || !record.bound || record.kind != Kind::tcp_immediate || record.identity != identity || !epoch
            || epoch.value() != identity.epoch || record.tcp_operation != capture.operation_
            || record.tcp_syscall != capture.syscall_ || record.tcp_linux != capture.linux_)
        {
            return nullptr;
        }
        const auto* process = record.scheduler ? record.scheduler->find(identity.pid) : nullptr;
        const auto* thread = record.scheduler ? record.scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        const auto personality = capture.linux_ ? sched::UserPersonality::linux : sched::UserPersonality::native;
        if (!process || !thread || process->resources().personality != personality || process->departed()
            || !thread->native_active || !thread->syscall_pending || owned(*thread) != &record
            || thread->state != sched::ProcessState::running || thread->wait_registration.active()
            || thread->wait_registration.ticket() != record.tcp_wait || thread->dispatch_count != record.tcp_dispatch
            || record.scheduler->current_thread() != thread || record.scheduler->current_pid() != identity.pid
            || !same_space(process->resources().native_space, identity.space)
            || !same_frame(thread->native_frame, record.frame))
        {
            return nullptr;
        }
        return &record;
    }

    void retire_tcp_immediate(const TcpImmediateCapture& capture)
    {
        net::check_service_gate("SyscallOriginTable::retire_tcp_immediate");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity)
        {
            return;
        }
        auto& record = records_[identity.lease.slot];
        if (record.kind == Kind::tcp_immediate && record.bound && same_native_udp_owner(record.identity, identity)
            && record.tcp_operation == capture.operation_ && record.tcp_syscall == capture.syscall_
            && record.tcp_linux == capture.linux_)
        {
            record.live = false;
            record.bound = false;
        }
    }

    void retire_linux_udp_immediate(const LinuxUdpImmediateCapture& capture)
    {
        net::check_service_gate("SyscallOriginTable::retire_linux_udp_immediate");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity)
        {
            return;
        }
        auto& record = records_[identity.lease.slot];
        if (record.kind == Kind::linux_udp_immediate && record.bound && same_native_udp_owner(record.identity, identity)
            && record.linux_udp_operation == capture.operation_ && record.linux_udp_syscall == capture.syscall_)
        {
            record.live = false;
            record.bound = false;
        }
    }

    [[nodiscard]] static bool pure_linux_udp(const sched::OpenFileDescription* description, u32 endpoint)
    {
        return description && description->readable && endpoint && description->native_udp_handle == endpoint
               && !description->native_tcp_handle && !description->native_shared_file && !description->unix_endpoint
               && description->unix_write_pipe == sched::invalid_description && !description->node
               && description->pipe == sched::invalid_description && !description->console
               && !description->input_console;
    }

    [[nodiscard]] const Record* resolve_linux_udp_receive_identity(const Identity& identity) const
    {
        net::check_service_gate("SyscallOriginTable::resolve_linux_udp_receive_identity");
        if (identity.lease.pool != pool_ || identity.lease.slot >= capacity || !identity.pid || !identity.tid
            || !identity.image || !identity.capture || !identity.epoch)
        {
            return nullptr;
        }
        const auto& record = records_[identity.lease.slot];
        const auto epoch = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (!record.live || !record.bound || record.linux_udp_revoke_pending || record.linux_udp_retire_pending
            || record.kind != Kind::linux_udp_receive || record.identity != identity || !epoch
            || epoch.value() != identity.epoch)
        {
            return nullptr;
        }
        const auto* process = record.scheduler ? record.scheduler->find(identity.pid) : nullptr;
        const auto* thread = record.scheduler ? record.scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        if (!process || !thread || process->resources().personality != sched::UserPersonality::linux
            || process->departed() || !thread->native_active || !thread->syscall_pending || owned(*thread) != &record
            || !record.scheduler->wait_snapshot(*process, *thread).live()
            || !same_space(process->resources().native_space, identity.space)
            || !same_frame(thread->native_frame, record.frame)
            || !pure_linux_udp(
                record.scheduler->referenced_description(record.linux_udp_receive_binding.description),
                record.linux_udp_receive_binding.endpoint
            ))
        {
            return nullptr;
        }
        return &record;
    }

    [[nodiscard]] const Record* resolve_linux_udp_receive(const LinuxUdpReceiveCapture& capture) const
    {
        return capture.owner_ == this ? resolve_linux_udp_receive_identity(capture.identity_) : nullptr;
    }

    Record* resolve_linux_udp_receive(const LinuxUdpReceiveCapture& capture)
    {
        return const_cast<Record*>(static_cast<const SyscallOriginTable*>(this)->resolve_linux_udp_receive(capture));
    }

    [[nodiscard]] static bool same_linux_udp_request(const LinuxUdpReceiveBinding& a, const LinuxUdpReceiveBinding& b)
    {
        return a.object == b.object && a.description == b.description && a.endpoint == b.endpoint
               && a.operation == b.operation;
    }

    [[nodiscard]] static bool valid_linux_udp_binding(
        const Identity& identity,
        const LinuxUdpReceiveBinding& binding,
        bool ticket
    )
    {
        const auto& operation = binding.operation;
        return binding.object.pool && binding.object.generation && binding.description != sched::invalid_description
               && binding.endpoint && operation.call == abi::linux_user::UdpCall::recvfrom && operation.fd >= 0
               && !(operation.flags & ~abi::linux_user::UdpConstants<Selected>::receive_flags_mask())
               && !(
                   operation.flags
                   & *abi::linux_user::UdpConstants<Selected>::message(abi::linux_user::UdpMessage::dontwait)
               )
               && (ticket ? binding.ticket.generation && binding.request_sequence
                                && binding.request_sequence <= binding.ticket.generation
                                && binding.ticket.owner == identity.pid && binding.ticket.thread == identity.tid
                          : !binding.ticket.generation && !binding.request_sequence);
    }

    [[nodiscard]] static std::optional<sched::WaitCompletion> udp_completion(
        const Record& record,
        sched::WaitTicket ticket,
        u32 endpoint
    )
    {
        const auto* process = record.scheduler->find(record.identity.pid);
        const auto* thread = record.scheduler->find_thread(record.identity.pid, record.identity.tid);
        if (!process || !thread || !thread->native_active || !thread->syscall_pending)
        {
            return std::nullopt;
        }
        return record.scheduler
            ->observe_wait(*process, *thread, ticket, sched::ThreadWaitReason::udp_receive, endpoint);
    }

    [[nodiscard]] static bool current_linux_udp_wait(
        const Record& record,
        const LinuxUdpReceiveBinding& binding,
        std::optional<sched::WaitCompletion> expected = std::nullopt
    )
    {
        if (!record.scheduler || !valid_linux_udp_binding(record.identity, binding, true))
        {
            return false;
        }
        const auto cause = udp_completion(record, binding.ticket, binding.endpoint);
        return (cause == sched::WaitCompletion::none || cause == sched::WaitCompletion::ready)
               && (!expected || cause == expected);
    }

    [[nodiscard]] bool current_linux_udp_access(const Identity& identity, const LinuxUdpReceiveBinding& binding) const
    {
        const auto* record = resolve_linux_udp_receive_identity(identity);
        const auto* thread =
            record && record->scheduler ? record->scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        const auto* process = thread ? record->scheduler->find(identity.pid) : nullptr;
        if (!process || record->linux_udp_receive_binding != binding || record->scheduler->current_pid() != identity.pid
            || record->scheduler->current_thread() != thread)
        {
            return false;
        }
        const auto wait = record->scheduler->wait_snapshot(*process, *thread);
        if (wait.state != sched::ProcessState::running || wait.active)
        {
            return false;
        }
        return binding.ticket.generation
                   ? valid_linux_udp_binding(identity, binding, true)
                         && wait.observe(binding.ticket, sched::ThreadWaitReason::udp_receive, binding.endpoint)
                                == sched::WaitCompletion::ready
                   : valid_linux_udp_binding(identity, binding, false) && wait.ticket == record->linux_udp_wait
                         && thread->dispatch_count == record->linux_udp_dispatch;
    }

    void drop_linux_udp_borrow(const Identity& identity)
    {
        net::check_service_gate("SyscallOriginTable::drop_linux_udp_borrow");
        // Exact revocation/retirement refuses a nonzero count. This cannot access
        // a revoked record or an object/description on a normal or failed exit.
        auto& record = records_[identity.lease.slot];
        if (record.kind == Kind::linux_udp_receive && record.live && record.identity == identity
            && record.linux_udp_borrows)
        {
            --record.linux_udp_borrows;
            if (!record.linux_udp_borrows)
            {
                if (record.linux_udp_retire_pending)
                {
                    record = {};
                }
                else if (record.linux_udp_revoke_pending)
                {
                    record.live = false;
                    record.bound = false;
                }
            }
        }
    }

    [[nodiscard]] const Record* resolve_native_udp(const NativeUdpCapture& capture) const
    {
        net::check_service_gate("SyscallOriginTable::resolve_native_udp");
        const auto& identity = capture.identity_;
        if (capture.owner_ != this || identity.lease.pool != pool_ || identity.lease.slot >= capacity || !identity.pid
            || !identity.tid || !identity.image || !identity.capture || !identity.epoch)
        {
            return nullptr;
        }
        const auto& record = records_[identity.lease.slot];
        const auto retained = pool_->inactive_epoch(identity.lease, {identity.pid, identity.tid});
        if (!record.live || record.kind != Kind::native_udp_receive || !same_native_udp_owner(record.identity, identity)
            || !retained || retained.value() != identity.epoch)
        {
            return nullptr;
        }
        const auto* process = record.scheduler ? record.scheduler->find(identity.pid) : nullptr;
        const auto* thread = record.scheduler ? record.scheduler->find_thread(identity.pid, identity.tid) : nullptr;
        if (!process || process->resources().personality != sched::UserPersonality::native || process->departed()
            || !thread || !thread->native_active || !thread->syscall_pending || owned(*thread) != &record
            || !record.scheduler->wait_snapshot(*process, *thread).live()
            || !same_space(process->resources().native_space, record.identity.space)
            || !same_frame(thread->native_frame, record.frame))
        {
            return nullptr;
        }
        return &record;
    }

    Record* resolve_native_udp(const NativeUdpCapture& capture)
    {
        return const_cast<Record*>(static_cast<const SyscallOriginTable*>(this)->resolve_native_udp(capture));
    }

    [[nodiscard]] static bool native_udp_operation_matches(const Frame& frame, const NativeUdpReceiveRequest& operation)
    {
        const auto call = arch::execution::syscall(frame);
        const auto& a = call.arguments;
        return call.number == static_cast<uptr>(syscall::Number::recvfrom) && operation.fd >= 0
               && a[0] == static_cast<uptr>(operation.fd) && a[1] == operation.output && a[2] == operation.count
               && a[3] == operation.flags && !operation.flags && a[4] == operation.source_address
               && a[5] == operation.source_length;
    }

    [[nodiscard]] static bool valid_native_udp_binding(const Identity& identity, const NativeUdpReceiveBinding& binding)
    {
        const auto& operation = binding.operation;
        return binding.object.pool && binding.object.generation && binding.ticket.generation && binding.request
               && binding.request <= binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.description != sched::invalid_description
               && binding.endpoint && operation.fd >= 0 && !operation.flags
               && bool(operation.source_address) == bool(operation.source_length)
               && (operation.source_address ? operation.source_capacity >= sizeof(ok_sockaddr_in)
                                            : !operation.source_capacity);
    }

    [[nodiscard]] static bool current_native_udp_wait(
        const Record& record,
        const NativeUdpReceiveBinding& binding,
        NativeUdpWaitState state
    )
    {
        const auto* description =
            record.scheduler ? record.scheduler->referenced_description(binding.description) : nullptr;
        if (!description || !description->readable || description->native_udp_handle != binding.endpoint)
        {
            return false;
        }
        const auto cause = udp_completion(record, binding.ticket, binding.endpoint);
        if (state == NativeUdpWaitState::pending)
        {
            return cause == sched::WaitCompletion::none;
        }
        switch (state)
        {
            case NativeUdpWaitState::ready:
                return cause == sched::WaitCompletion::ready;
            case NativeUdpWaitState::cancelled:
                return cause == sched::WaitCompletion::cancelled;
            case NativeUdpWaitState::interrupted:
                return cause == sched::WaitCompletion::interrupted;
            default:
                return false;
        }
    }

    // Whether `ticket` is `thread`'s wait, parked for `reason` and `key` or
    // completed ready. One look under the task lock: a waker on another CPU
    // may complete it at any time.
    [[nodiscard]] static bool parked_or_ready(
        const Record& record,
        const sched::ThreadControlBlock& thread,
        sched::WaitTicket ticket,
        sched::ThreadWaitReason reason,
        u64 key
    )
    {
        const auto* process = record.scheduler->find(record.identity.pid);
        const auto observed = process ? record.scheduler->observe_wait(*process, thread, ticket, reason, key)
                                      : std::optional<sched::WaitCompletion>{};
        return observed && (*observed == sched::WaitCompletion::none || *observed == sched::WaitCompletion::ready);
    }

    [[nodiscard]] static bool current_wait(const Record& record, const PipeBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        const auto* description =
            record.scheduler ? record.scheduler->referenced_description(binding.description) : nullptr;
        if (!thread || !thread->syscall_pending || !description || !description->readable
            || description->pipe != binding.pipe)
        {
            return false;
        }
        return parked_or_ready(record, *thread, binding.ticket, sched::ThreadWaitReason::pipe_read, binding.pipe);
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const PipeBinding& binding)
    {
        return binding.object.pool && binding.ticket.generation && binding.request
               && binding.request <= binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.count && binding.count <= sched::pipe_capacity
               && binding.description != sched::invalid_description && binding.pipe != sched::invalid_description;
    }

    [[nodiscard]] static bool current_wait(const Record& record, const PipeWriteBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        const auto* description =
            record.scheduler ? record.scheduler->referenced_description(binding.description) : nullptr;
        if (!thread || !thread->syscall_pending || !description || !description->writable
            || (description->unix_write_pipe != sched::invalid_description ? description->unix_write_pipe
                                                                           : description->pipe)
                   != binding.pipe)
        {
            return false;
        }
        return parked_or_ready(record, *thread, binding.ticket, sched::ThreadWaitReason::pipe_write, binding.pipe);
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const PipeWriteBinding& binding)
    {
        return binding.object.pool && binding.ticket.generation && binding.request
               && binding.request <= binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.count
               && binding.count <= static_cast<usize>(__INTPTR_MAX__) && binding.committed <= binding.count
               && binding.description != sched::invalid_description && binding.pipe != sched::invalid_description;
    }

    [[nodiscard]] static std::optional<sched::WaitCompletion> futex_completion(
        const Record& record,
        const FutexBinding& binding
    )
    {
        const auto* process = record.scheduler ? record.scheduler->find(record.identity.pid) : nullptr;
        const auto* thread =
            process ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        if (!thread || !thread->syscall_pending)
        {
            return std::nullopt;
        }
        return record.scheduler
            ->observe_wait(*process, *thread, binding.ticket, sched::ThreadWaitReason::futex, binding.address);
    }

    [[nodiscard]] static bool current_wait(const Record& record, const FutexBinding& binding)
    {
        const auto cause = futex_completion(record, binding);
        // Initial binding retains a racing result. Restart still needs a pending wait.
        return cause == sched::WaitCompletion::none
               || (!record.bound && (cause == sched::WaitCompletion::ready || cause == sched::WaitCompletion::timeout));
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const FutexBinding& binding)
    {
        namespace hw = arch::execution;
        if (!binding.object.pool || !binding.ticket.generation || binding.ticket.owner != identity.pid
            || binding.ticket.thread != identity.tid || binding.address < hw::user_begin
            || binding.address > hw::user_end - sizeof(u32) || binding.address % sizeof(u32)
            || (futex_wait_bitset(binding.operation)
                    ? !binding.mask
                    : (binding.operation != 0 && binding.operation != 128) || binding.mask != ~u32{0}))
        {
            return false;
        }
        const auto futex = Adapter::Codec::syscall_number(abi::linux_user::Operation::futex);
        const auto time64 = Adapter::Codec::syscall_number(abi::linux_user::Operation::futex_time64);
        if ((!futex || binding.syscall != *futex) && (!time64 || binding.syscall != *time64))
        {
            return false;
        }
        return binding.timeout_address ? binding.deadline && binding.deadline_generation
                                       : !binding.deadline && !binding.deadline_generation;
    }

    template <typename Binding>
    requires(std::same_as<Binding, PtyReadBinding> || std::same_as<Binding, PtyWriteBinding>)
    [[nodiscard]] static bool current_wait(const Record& record, const Binding& binding)
    {
        constexpr bool writing = std::same_as<Binding, PtyWriteBinding>;
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        const auto* description =
            record.scheduler ? record.scheduler->referenced_description(binding.description) : nullptr;
        if (!thread || !thread->syscall_pending || !description || description->pty_endpoint != binding.endpoint
            || !(writing ? description->writable : description->readable))
        {
            return false;
        }
        return parked_or_ready(
            record,
            *thread,
            binding.ticket,
            (writing ? sched::ThreadWaitReason::pty_write : sched::ThreadWaitReason::pty_read),
            sched::SchedulerState::pty_wait_key(binding.endpoint)
        );
    }

    template <typename Binding>
    requires(std::same_as<Binding, PtyReadBinding> || std::same_as<Binding, PtyWriteBinding>)
    [[nodiscard]] static bool valid_binding(const Identity& identity, const Binding& binding)
    {
        bool shape = binding.count && binding.count <= sched::pipe_capacity;
        if constexpr (std::same_as<Binding, PtyWriteBinding>)
        {
            shape = binding.count && binding.count <= static_cast<usize>(__INTPTR_MAX__)
                    && binding.committed <= binding.count;
        }
        return shape && binding.object.pool && binding.ticket.generation && binding.request
               && binding.request <= binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.description != sched::invalid_description
               && static_cast<bool>(binding.endpoint);
    }

    [[nodiscard]] static bool current_wait(const Record& record, const ConsoleReadBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        if (!thread || !thread->syscall_pending || thread->console_wait_epoch != binding.epoch)
        {
            return false;
        }
        return parked_or_ready(record, *thread, binding.ticket, sched::ThreadWaitReason::console_read, binding.epoch);
    }

    [[nodiscard]] static bool current_wait(const Record& record, const TerminalControlBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        if (!thread || !thread->syscall_pending)
        {
            return false;
        }
        return parked_or_ready(record, *thread, binding.ticket, sched::ThreadWaitReason::job_control, binding.key);
    }

    [[nodiscard]] static bool current_wait(const Record& record, const ModuleCallBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        if (!thread || !thread->syscall_pending)
        {
            return false;
        }
        return parked_or_ready(record, *thread, binding.ticket, binding.reason, binding.key);
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const ModuleCallBinding& binding)
    {
        return binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid
               && (binding.fd >= 0 || binding.reason == sched::ThreadWaitReason::pipe_read
                   || binding.reason == sched::ThreadWaitReason::pipe_write)
               && (binding.key || binding.reason == sched::ThreadWaitReason::pipe_read
                   || binding.reason == sched::ThreadWaitReason::pipe_write);
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const TerminalControlBinding& binding)
    {
        return binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.fd >= 0
               && binding.key < sched::SchedulerState::terminal_count;
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const ConsoleReadBinding& binding)
    {
        return binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.epoch && binding.count && binding.bytes
               && (!binding.vectored || binding.count <= PipeVectors::capacity);
    }

    template <typename Binding>
    static uptr input_of(const Binding& binding)
    {
        if constexpr (requires { binding.input; })
        {
            return binding.input;
        }
        else
        {
            return 0;
        }
    }

    template <typename Binding>
    static uptr output_of(const Binding& binding)
    {
        if constexpr (requires { binding.output; })
        {
            return binding.output;
        }
        else
        {
            return 0;
        }
    }

    // The captured frame is read/readv (write/writev) of `fd`, `address` and,
    // when given, the raw third argument.
    [[nodiscard]] static bool terminal_call(
        const Frame& frame,
        bool writing,
        i32 fd,
        bool vectored,
        uptr address,
        std::optional<usize> third
    )
    {
        using abi::linux_user::Operation;
        const auto call = Adapter::Bridge::decode_call(frame, 3);
        const auto number = Adapter::Codec::syscall_number(
            writing ? (vectored ? Operation::writev : Operation::write)
                    : (vectored ? Operation::readv : Operation::read)
        );
        return call && number && call.value().number == *number && static_cast<i32>(call.value().arguments[0]) == fd
               && call.value().arguments[1] == address && (!third || call.value().arguments[2] == *third);
    }

    // A scalar PTY read keeps min(count, queue); a vector request keeps its
    // staged total (reads clamped to the queue, writes whole).
    [[nodiscard]] static bool terminal_count(const Frame& frame, bool writing, const PipeVectors& vectors, usize count)
    {
        const auto limit = writing ? static_cast<usize>(__INTPTR_MAX__) : sched::pipe_capacity;
        if (vectors.count)
        {
            const auto bytes = vectors.staged_count(limit);
            return bytes && *bytes == count;
        }
        const auto call = Adapter::Bridge::decode_call(frame, 3);
        if (!call)
        {
            return false;
        }
        const auto raw = static_cast<usize>(call.value().arguments[2]);
        return (raw < limit ? raw : limit) == count;
    }

    static bool valid_binding(const Identity& identity, const TcpBinding& binding)
    {
        return binding.object.pool && binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && binding.endpoint.generation;
    }

    static bool current_wait(const Record& record, const TcpBinding& binding)
    {
        const auto* thread = record.scheduler->find_thread(record.identity.pid, record.identity.tid);
        const auto* process = record.scheduler->find(record.identity.pid);
        if (!process || !thread || !thread->syscall_pending)
        {
            return false;
        }
        const auto cause =
            record.scheduler->observe_wait(*process, *thread, binding.ticket, sched::ThreadWaitReason::poll);
        return cause == sched::WaitCompletion::none || cause == sched::WaitCompletion::interrupted;
    }

    [[nodiscard]] static bool current_wait(const Record& record, const ChildBinding& binding)
    {
        const auto* thread =
            record.scheduler ? record.scheduler->find_thread(record.identity.pid, record.identity.tid) : nullptr;
        if (!thread || !thread->syscall_pending)
        {
            return false;
        }
        return parked_or_ready(
            record,
            *thread,
            binding.ticket,
            sched::ThreadWaitReason::child,
            child_wait_key(binding.operation)
        );
    }

    [[nodiscard]] static bool valid_binding(const Identity& identity, const ChildBinding& binding)
    {
        return binding.object.pool && binding.ticket.generation && binding.request
               && binding.request <= binding.ticket.generation && binding.ticket.owner == identity.pid
               && binding.ticket.thread == identity.tid && !binding.operation.nohang
               && child_wait_shape(binding.operation);
    }

    // The selector, group and waitid idtype agree as the Linux decoders build them.
    [[nodiscard]] static constexpr bool child_wait_shape(const ChildWaitRequest& o)
    {
        if (o.siginfo)
        {
            if (o.idtype == 3)
            {
                return o.selector > 0 && o.pidfd >= 0 && !o.group && !o.nonblock;
            }
            return o.idtype == 0   ? o.selector == -1 && !o.group
                   : o.idtype == 1 ? o.selector > 0 && !o.group
                                   : o.idtype == 2 && o.group && o.selector >= 0
                                         && (o.selector == 0 || o.group == static_cast<u32>(o.selector));
        }
        if (o.nowait || o.idtype)
        {
            return false;
        }
        if (o.selector == -1 || o.selector > 0)
        {
            return !o.group;
        }
        if (o.selector == 0)
        {
            return o.group != 0;
        }
        return o.group == static_cast<u32>(-static_cast<i64>(o.selector));
    }

    [[nodiscard]] bool current_owner(
        sched::SchedulerState* scheduler,
        const sched::ProcessResources& resources,
        const Record& record,
        Space space
    ) const
    {
        if (!scheduler || scheduler != record.scheduler)
        {
            return false;
        }
        const auto retained = pool_->inactive_epoch(record.identity.lease, {record.identity.pid, record.identity.tid});
        if (!retained || retained.value() != record.identity.epoch)
        {
            return false;
        }
        const auto* process = scheduler->find(record.identity.pid);
        const auto* thread = scheduler->find_thread(record.identity.pid, record.identity.tid);
        return process && thread && &process->resources() == &resources && thread->native_active
               && ((record.kind == Kind::linux_restart && resources.personality == sched::UserPersonality::linux)
                   || (record.kind == Kind::native_udp_receive
                       && resources.personality == sched::UserPersonality::native))
               && owned(*thread) == &record && same_space(process->resources().native_space, space)
               && same_frame(thread->native_frame, record.frame)
               && pool_->validate_inactive(thread->entry_stack, {thread->owner, thread->tid}).ok()
               && (!record.bound || whole_bound_wait(*scheduler, *process, record));
    }

    // A waker on another CPU completes the wait under the task lock alone: a
    // wait seen half completed is looked at again once that is done.
    [[nodiscard]] static bool whole_bound_wait(
        const sched::SchedulerState& scheduler,
        const sched::ProcessControlBlock& process,
        const Record& record
    )
    {
        if (current_bound_wait(record) || completed_futex_wait(record))
        {
            return true;
        }
        scheduler.settle_waits(process);
        return current_bound_wait(record) || completed_futex_wait(record);
    }

    // A FUTEX_WAIT a waker or its timeout completed keeps its binding until its
    // owner produces the result at its next dispatch (resume_futex). A sibling
    // that replaces the address space meanwhile carries the record along; the
    // wait is not current for a restart (current_bound_wait admits pending
    // futex waits only).
    [[nodiscard]] static bool completed_futex_wait(const Record& record)
    {
        if (record.kind != Kind::linux_restart || record.family != Adapter::Family::futex_wait
            || record.terminal != Terminal::none)
        {
            return false;
        }
        const auto cause = futex_completion(record, record.futex_binding);
        return cause && *cause != sched::WaitCompletion::none;
    }

    [[nodiscard]] static bool executable(const sched::ProcessResources& resources, uptr address, usize bytes)
    {
        namespace hw = arch::execution;
        if (!bytes || address < hw::user_begin || address >= hw::user_end || bytes > hw::user_end - address)
        {
            return false;
        }
        const uptr end = address + bytes;
        for (uptr page = address & ~(hw::page_size - 1); page < end; page += hw::page_size)
        {
            bool found = false;
            for (const auto& mapping : resources.vm().native_pages)
            {
                if (mapping.virtual_address == page && (mapping.flags & hw::page_execute))
                {
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                return false;
            }
        }
        return uaccess::user_range(resources.native_space, address, bytes);
    }
#ifdef OK_SYSCALL_ORIGIN_MODEL
    friend struct SyscallOriginTestAccess;
#endif
    Pool* pool_{};
    BackendCapture legacy_capture_;
    memory::LeaseTable<Record> records_{};
    // Per-CPU tagged sequences (spec 4.14): the running CPU stages and
    // observes its own thread's records, so no CPU writes another's counter.
    smp::PerCpuSequence image_sequence_{}, capture_sequence_{};
};

} // namespace ok::user::native
