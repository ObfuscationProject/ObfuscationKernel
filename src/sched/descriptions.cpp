// SchedulerState open file descriptions: allocation, descriptor install and
// close, per-process resource drain, pipes, AF_UNIX sockets and PTY descriptions.
// clang-format off: the order of these includes matters
#include "ok/fs/module_file_table.hpp"
#include "ok/user/native_signal_config.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/native_tcp_stream.hpp"
#include "ok/user/native_shared_files.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/fs/mode_policy.hpp"
#include "resource_drain.hpp"
#include "ok/smp/process_work.hpp"
#include "ok/net/service_gate.hpp"
// clang-format on
#include "../fs/inotify.hpp"
#include "../fs/path_metrics.hpp"
#include "../ipc/mqueue.hpp"
#include "ok/audio/node.hpp"
#include "ok/event/node.hpp"

namespace ok::sched
{

u32 SchedulerState::caller_uid() const
{
    const auto& current = cpu_slots_[smp::current_cpu()];
    return current.occupied() && current.process
               ? current.process->credential_word(ProcessControlBlock::CredentialWord::euid)
               : user::root_uid;
}

SchedulerState::OpenTablesUsage SchedulerState::open_tables_usage() const
{
    const OfdTableLock::Guard table(ofd_table_);
    const auto use = [](const auto& entries, const TableUse& counted)
    {
        OpenTableUsage usage{.peak = counted.peak, .refused = counted.refused};
        for (const auto& entry : entries)
        {
            usage.used += entry.used;
        }
        return usage;
    };
    return {
        .descriptions = {descriptions_.used(), description_use_.peak, description_use_.refused},
        .unix_endpoints = use(unix_endpoints_, endpoint_use_),
        .pipes = use(pipes_, pipe_use_)
    };
}

Result<i32> SchedulerState::create_pidfd(ProcessId pid, u32 target, u32 flags)
{
    auto owner = pin(target);
    if (!owner)
    {
        return Status::no_process("unknown pidfd target");
    }
    auto slot = prepare_descriptor(pid);
    if (!slot)
    {
        return slot.status();
    }
    return slot.value().publish_checked({.pid_target = target, .flags = flags}, true);
}

Result<i32> SchedulerState::create_child_events(ProcessId pid)
{
    auto slot = prepare_descriptor(pid);
    if (!slot)
    {
        return slot.status();
    }
    return slot.value().publish_checked({.child_events = true}, true);
}

Result<u16> SchedulerState::allocate_description(OpenFileDescription description, bool window_service)
{
    // The table under ofd_table, the providers under their own locks (WP7a:
    // free calls of several CPUs allocate at once).
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (description.reservation)
    {
        return Status::invalid_argument("new description cannot import prepared reservation authority");
    }
    if (description.unix_queue_references)
    {
        return Status::invalid_argument("new description cannot import UNIX queue ownership");
    }
    if (description.process_job)
    {
        return Status::invalid_argument("only job creation binds a job description");
    }
    // Each bound PTY description owns one endpoint open, so only the prepared
    // raw pair and the PTY bind calls create them.
    if (description.pty_endpoint)
    {
        return Status::invalid_argument("PTY descriptions are bound by a prepared pair or a PTY open");
    }
    if (description.unix_endpoint)
    {
        if (description.node || description.native_udp_handle || description.native_tcp_handle
            || description.native_shared_file || description.console || description.input_console)
        {
            return Status::invalid_argument("pathname UNIX description cannot combine providers");
        }
    }
    if (description.native_shared_file)
    {
        if (!shared_memory_files_ || !shared_memory_files_->valid(description.native_shared_file))
        {
            return Status::bad_descriptor("shared file description has no canonical owner");
        }
        auto metadata = shared_memory_files_->info(description.native_shared_file);
        if (!metadata || !metadata.value().description)
        {
            return Status::bad_descriptor("shared file description lost its provider hold");
        }
        if (description.node || description.native_udp_handle || description.native_tcp_handle
            || description.unix_endpoint || description.pipe != invalid_description
            || description.unix_write_pipe != invalid_description || description.console || description.input_console)
        {
            return Status::invalid_argument("shared file description cannot combine providers");
        }
    }
    if (description.desktop
        && (description.node || description.native_udp_handle || description.native_tcp_handle
            || description.native_shared_file || description.unix_endpoint || description.pipe != invalid_description
            || description.unix_write_pipe != invalid_description || description.console || description.input_console))
    {
        return Status::invalid_argument("desktop description cannot combine providers");
    }
    if (description.native_tcp_handle)
    {
        const net::ServiceScope net;
        if (!native_tcp_service_ || !native_tcp_service_->valid(description.native_tcp_handle))
        {
            return Status::bad_descriptor("TCP description has no canonical stream owner");
        }
        if (description.native_udp_handle || description.native_shared_file || description.unix_endpoint
            || description.node || description.pipe != invalid_description
            || description.unix_write_pipe != invalid_description || description.console || description.input_console)
        {
            return Status::invalid_argument("TCP description cannot combine providers");
        }
    }
    if (description.native_udp_handle && !native_udp_service_)
    {
        return Status::not_initialized("native UDP description has no endpoint owner");
    }
    // The provider owners were asked above; the table itself under ofd_table.
    const OfdTableLock::Guard table(ofd_table_);
    if (description.unix_endpoint)
    {
        const auto& endpoint = unix_endpoints_[description.unix_endpoint.slot];
        if (!endpoint.used || endpoint.generation != description.unix_endpoint.generation
            || endpoint.description != invalid_description)
        {
            return Status::bad_descriptor("pathname UNIX description has no reserved endpoint");
        }
    }
    if (description.native_shared_file || description.native_tcp_handle)
    {
        OK_PATH_COUNT(duplicate_slots);
    }
    return claim_description_locked(description, window_service);
}

Result<u16> SchedulerState::reserve_file_description(bool window_service)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    const OfdTableLock::Guard table(ofd_table_);
    static constexpr OpenFileDescription empty{};
    return claim_description_locked(empty, window_service, true);
}

Result<u16> SchedulerState::claim_description_locked(
    const OpenFileDescription& description,
    bool window_service,
    bool pinned
)
{
    smp::check_held(ofd_table_, "SchedulerState::claim_description_locked");
    OK_PATH_COUNT(description_slots);
    const auto uid = caller_uid();
    auto id = descriptions_.claim(pipe_pages_, window_service || user::is_system_uid(uid), description, uid, pinned);
    if (!id)
    {
        if (id.status().code() != StatusCode::already_exists)
        {
            ++description_use_.refused;
        }
        return id.status();
    }
    description_use_.claimed(descriptions_.used() - 1);
    if (description.unix_endpoint)
    {
        unix_endpoints_[description.unix_endpoint.slot].description = id.value();
    }
    return id;
}

namespace
{
using OfdGuard = OfdTableLock::Guard;
using PipeGuard = PipeLock::Guard;
using FilesGuard = FilesLock::Lock::Guard;

inline constexpr usize retire_batch = 32;
} // namespace

// Decide at removal, before a concurrent install can restore a name.
// The removed description pins the file through the unlocked callback.
struct SchedulerState::ClosedDescriptor
{
    i32 fd{};
    u16 id{};
    u64 record_wake{};
    ModuleFileHandle file{};

    // `at` is the descriptor's old place: closing a run of them finds the next
    // name of the same file right behind it.
    void removed(
        SchedulerState& scheduler,
        const ProcessResources& resources,
        i32 at,
        u16 description,
        OwedWakeBatch& owed
    )
    {
        fd = at;
        id = description;
        const auto* open = scheduler.open_description(id);
        // A sibling can acquire a new process lock through another descriptor
        // as soon as files drops. Never clear that lock during retirement.
        {
            const OfdGuard table(scheduler.ofd_table_);
            if (open && !scheduler.record_locks_.empty())
            {
                const auto key = lock_file_key(id, *open);
                if (scheduler.record_locks_.close(resources, key))
                {
                    record_wake = record_wait_key(key);
                    owed.owe(static_cast<u8>(ThreadWaitReason::device_read), record_wake);
                }
            }
        }
        if (!audio::lifecycle.last_close || !open || !open->module_file)
        {
            return;
        }
        const auto named = [&](i32 from, i32 end)
        {
            for (auto fd = resources.files.next_open(from); fd >= 0 && fd < end; fd = resources.files.next_open(fd + 1))
            {
                const auto* other = scheduler.open_description(resources.files.entry(fd)->description);
                if (other && other->module_file == open->module_file)
                {
                    return true;
                }
            }
            return false;
        };
        if (!named(at, static_cast<i32>(max_process_fds)) && !named(0, at))
        {
            file = open->module_file;
        }
    }

    void wake(SchedulerState& scheduler) const
    {
        if (record_wake)
        {
            scheduler.wake_waiters(ThreadWaitReason::device_read, record_wake);
        }
    }

    Status retire(SchedulerState& scheduler, ProcessResources& resources) const
    {
        if (file)
        {
            audio::lifecycle.last_close(&resources.native_space, file);
        }
        if (event::hooks.descriptor_closed)
        {
            event::hooks.descriptor_closed(resources, fd, id);
        }
        return scheduler.retire_closed_slot(resources, fd, id);
    }
};

Status PinnedDescription::reset()
{
    auto* owner = std::exchange(owner_, nullptr);
    const auto id = std::exchange(id_, invalid_description);
    open_ = nullptr;
    if (!owner || !std::exchange(referenced_, false))
    {
        return {};
    }
    return owner->release_description(id);
}

bool PinnedDescription::release_unless_last()
{
    if (!owner_ || !referenced_ || owner_->release_unless_last(id_))
    {
        owner_ = nullptr;
        open_ = nullptr;
        id_ = invalid_description;
        referenced_ = false;
        return true;
    }
    return false;
}

PinnedDescription::~PinnedDescription()
{
    // The pin may hold the last reference (a sibling closed the slot): a
    // failed provider, socket or PTY release is recorded like a close's.
    auto* owner = owner_;
    const auto id = id_;
    if (auto status = reset(); !status && owner)
    {
        owner->record_resource_failure(status, -1, id, 0, false);
    }
}

void SchedulerState::count_pipe_endpoints(const OpenFileDescription& description, int delta)
{
    smp::check_held(ofd_table_, "SchedulerState::count_pipe_endpoints");
    const auto adjust = [&](u16 pipe, bool writer)
    {
        if (pipe >= pipes_.size())
        {
            return;
        }
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& count = writer ? pipes_[pipe].writers : pipes_[pipe].readers;
        count = static_cast<u16>(count + delta);
    };
    if (description.readable)
    {
        adjust(description.pipe, false);
    }
    if (description.writable)
    {
        adjust(
            description.unix_write_pipe != invalid_description ? description.unix_write_pipe : description.pipe,
            true
        );
    }
}

// Under files, a job can only be duplicated from another installed name.
// A poll or syscall pin cannot recreate a closed controller.
static bool has_job_alias(const FileDescriptorTable& files, u16 id)
{
    for (auto fd = files.next_open(0); fd >= 0; fd = files.next_open(fd + 1))
    {
        if (files.entry(fd)->description == id)
        {
            return true;
        }
    }
    return false;
}

Status SchedulerState::install_descriptor(ProcessResources& resources, i32 fd, u16 description, bool close_on_exec)
{
    // The slot under files, the description under ofd_table.
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (auto status = resources.files.ensure(fd, pipe_pages_, &resources.files_lock); !status)
    {
        return status;
    }
    auto* slot = resources.files.entry(fd);
    if (open_description(description) == nullptr)
    {
        return Status::invalid_argument("invalid descriptor binding");
    }
    {
        const FilesGuard files(resources.files_lock.lock());
        if (slot->reservation)
        {
            return Status::busy("descriptor belongs to a prepared operation");
        }
    }
    {
        const OfdGuard table(ofd_table_);
        if (const auto* open = open_description(description); !open || open->reservation)
        {
            return Status::busy("canonical description belongs to a prepared operation");
        }
    }
    auto token = next_descriptor_token();
    if (!token)
    {
        return token.status();
    }
    // Retain first: dup2 may replace the last other reference to this description.
    if (auto status = retain_description(description); !status.ok())
    {
        return status;
    }
    FileDescriptor previous{};
    bool installed{};
    OwedWakeBatch owed{owed_wakes_};
    ClosedDescriptor closed{};
    {
        const FilesGuard files(resources.files_lock.lock());
        if (!slot->reservation
            && (!open_description(description)->process_job || has_job_alias(resources.files, description)))
        {
            installed = true;
            previous = *slot;
            resources.files.assign(
                fd,
                FileDescriptor{
                    .used = true,
                    .close_on_exec = close_on_exec,
                    .description = description,
                    .open = open_description(description),
                    .installation = token.value()
                }
            );
            if (previous.used)
            {
                closed.removed(*this, resources, fd, previous.description, owed);
            }
        }
    }
    if (!installed)
    {
        record_resource_failure(release_description(description), fd, description, 0, false);
        return Status::busy("descriptor binding changed during installation");
    }
    if (previous.used)
    {
        closed.wake(*this);
        static_cast<void>(closed.retire(*this, resources));
    }
    return Status::success();
}

Status SchedulerState::retain_description(u16 id)
{
    OK_PATH_COUNT(description_retains);
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    fs::Node* first{};
    {
        const OfdGuard table(ofd_table_);
        auto* open = open_description(id);
        if (!open)
        {
            return Status::bad_descriptor("invalid open description");
        }
        if (open->reservation)
        {
            return Status::busy("unpublished description cannot be externally retained");
        }
        if (open->references == ~usize{0})
        {
            return Status::overflow("open description reference limit exceeded");
        }
        if (open->references || !open->node)
        {
            if (!open->references++)
            {
                count_pipe_endpoints(*open, +1);
            }
            return Status::success();
        }
        first = open->node;
    }
    // The first reference of a node description retains the node, outside the
    // table lock: a provider's retain may enter its gate. A description
    // without references is reachable only by the operation that allocated
    // it, so nothing retains it meanwhile.
    if (auto status = first->retain(); !status.ok())
    {
        return status;
    }
    {
        const OfdGuard table(ofd_table_);
        auto* open = open_description(id);
        if (open && open->node == first)
        {
            if (!open->references++)
            {
                count_pipe_endpoints(*open, +1);
            }
            return Status::success();
        }
    }
    // The description changed meanwhile: give the node reference back,
    // again outside the table lock.
    smp::count_check(smp::KernelCheck::audit_repairs, "description changed during its first retain");
    record_resource_failure(first->release(), -1, id, 0, false);
    return Status::busy("open description changed during its first retain");
}

bool SchedulerState::release_unless_last(u16 id)
{
    // A queue reference cannot keep the description externally reachable.
    const OfdGuard table(ofd_table_);
    auto* open = open_description(id);
    if (!open || open->references <= 1 || open->references - 1 <= open->unix_queue_references)
    {
        return false;
    }
    --open->references;
    return true;
}

Status SchedulerState::release_description(u16 id)
{
    if (release_unless_last(id))
    {
        return {};
    }
    return release_slow(id);
}

[[gnu::noinline]] Status SchedulerState::release_slow(u16 id)
{
    // A reference that is not the last one (a pin a free syscall drops) needs
    // only ofd_table; a last release runs its unlocked phase with no
    // scheduler lock: each provider, the PTY table, the socket path and the
    // shared files under their own locks, TCP and UDP under the network
    // service gate (WP7a).
    // Locked phase: the reference, the endpoint counts and the slot.
    OpenFileDescription retired{};
    std::optional<fs::notify::Batch> notices;
    bool last{}, collect{}, quiet_fifo{};
    u16 pipe = invalid_description, unix_write_pipe = invalid_description;
    // flock keys this release unlocked; their waiters are woken below.
    std::array<u64, max_flock_entries> unlocked_keys{};
    usize unlocked = 0;
    u64 record_wake{};
    // The peers' wakes (pipe ends, PTY endpoints), owed from the change they
    // report until wake_waiters returned (spec 4.10).
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        auto* open = open_description(id);
        if (!open || !open->references)
        {
            return Status::bad_descriptor("open description has no reference to release");
        }
        --open->references;
        // With a reference outside the queues left, everything it reaches stays.
        // Only a socket reaches anything.
        collect = open->references <= open->unix_queue_references
                  && (open->unix_endpoint || open->unix_write_pipe != invalid_description);
        // Only a last reference changes what the pipes' peers see (their
        // endpoint counts): a pin or a duplicate going wakes nobody.
        if (!open->references)
        {
            pipe = open->pipe;
            if (open->unix_write_pipe != pipe)
            {
                unix_write_pipe = open->unix_write_pipe;
            }
            for (const auto index : {pipe, unix_write_pipe})
            {
                if (index < pipes_.size())
                {
                    auto& buffer = pipes_[index];
                    ++buffer.closing;
                    // Only the loss of the last peer changes FIFO readiness.
                    if (buffer.fifo && !(open->readable && buffer.readers == 1)
                        && !(open->writable && buffer.writers == 1))
                    {
                        quiet_fifo = true;
                        continue;
                    }
                    owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), index);
                    owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), index);
                }
            }
            count_pipe_endpoints(*open, -1);
            // Stdio slots are permanent, but their locks still end at zero
            // references, before a new process can attach to the same slot.
            const auto key = lock_file_key(id, *open);
            if (record_locks_.close(*open, key))
            {
                record_wake = record_wait_key(key);
                owed.owe(static_cast<u8>(ThreadWaitReason::device_read), record_wake);
            }
            if (auto& watches = descriptions_.watches(id); watches || desktop_objects_.flock_count())
            {
                OK_PATH_COUNT(desktop_purges);
                unlocked = desktop_objects_.purge_description(id, watches, unlocked_keys);
            }
            for (usize index = 0; index < unlocked; ++index)
            {
                owed.owe(static_cast<u8>(ThreadWaitReason::device_read), flock_wait_key(unlocked_keys[index]));
            }
        }
        if (!open->references && id >= 3)
        {
            // Consume the exact external edge before a fallible provider callback.
            // A callback cannot resurrect this old OFD or erase a newly reused slot.
            if (open->alias)
            {
                fs::notify::closed_file(*open, notices);
            }
            OK_PATH_COUNT(retired_copies);
            retired = *open;
            retired.alias = nullptr;
            last = true;
            descriptions_.retire(id);
            desktop_objects_.release(retired.desktop);
        }
    }
    notices.reset();
    if (record_wake)
    {
        wake_waiters(ThreadWaitReason::device_read, record_wake);
    }
    for (usize index = 0; index < unlocked; ++index)
    {
        wake_waiters(ThreadWaitReason::device_read, flock_wait_key(unlocked_keys[index]));
    }
    Status result = Status::success();
    if (last)
    {
        if (retired.desktop.kind == DesktopKind::mqueue)
        {
            mqueue::close(retired.desktop);
        }
        if (retired.desktop.kind == DesktopKind::inotify)
        {
            fs::notify::release(retired.desktop);
        }
        if (retired.process_job)
        {
            release_job_control(retired.process_job);
        }
        const auto node = retired.node;
        const auto endpoint = retired.native_udp_handle;
        const auto stream = retired.native_tcp_handle;
        const auto shared_file = retired.native_shared_file;
        const auto unix_endpoint = retired.unix_endpoint;
        const auto pty_endpoint = retired.pty_endpoint;
        if (pty_endpoint)
        {
            // One open per final release. The master's last open hangs a ptmx
            // slave up and queues SIGHUP and SIGCONT for the slave session's
            // leader (Linux tty_signal_session_leader) inside the table.
            // The PTY table and /dev/pts under tty; the hangup record and the
            // wakes after it.
            const bool master = pty_endpoint.side == private_pty::Side::master;
            const auto retired_pty = [&]
            {
                PtyNotification notice;
                const TtyLock::Guard tty(tty_lock_);
                if (pty_field_.foreground.load(std::memory_order_relaxed)
                    && pty_transport_.open_count(pty_endpoint) == 1)
                {
                    revoke_pty({static_cast<u16>(pty_endpoint.slot + 1), pty_endpoint.generation}, notice);
                }
                auto retired = pty_transport_.retire(pty_endpoint);
                if (retired)
                {
                    owe_pty(owed, pty_endpoint, private_pty::wake_all);
                }
                // Linux devpts_pty_kill: /dev/pts/N goes with the master's last open.
                if (retired && master && retired.value().master_retired)
                {
                    terminal_namespace_.remove(pty_endpoint.slot, pty_endpoint.generation);
                    remember_hangup(
                        retired.value().hangup_leader,
                        retired.value().hangup_foreground,
                        static_cast<u16>(pty_endpoint.slot + 1)
                    );
                }
                return retired;
            }();
            if (!retired_pty)
            {
                result = retired_pty.status();
            }
            else if (master && retired_pty.value().master_retired)
            {
                wake_waiters(
                    ThreadWaitReason::job_control,
                    job_control_key({static_cast<u16>(pty_endpoint.slot + 1), pty_endpoint.generation})
                );
            }
            wake_pty(pty_endpoint, private_pty::wake_all);
        }
        // Unlocked phase: provider, socket path, shared-file, TCP and UDP
        // releases run with no scheduler lock held.
        if (unix_endpoint)
        {
            result = release_unix_endpoint(unix_endpoint);
        }
        // A module file: the description's reference; the last one calls the
        // module's release with no kernel lock held (module-files.md).
        if (const auto module_file = retired.module_file)
        {
            const auto released = fs::kernel_module_files.put(module_file);
            if (result && !released)
            {
                result = released;
            }
        }
        if (node)
        {
            const auto released = node->release();
            if (result && !released)
            {
                result = released;
            }
        }
        if (shared_file)
        {
            const auto released = shared_memory_files_ ? shared_memory_files_->release_description(shared_file)
                                                       : Status::not_initialized("shared file owner is unavailable");
            if (result && !released)
            {
                result = released;
            }
        }
        std::optional<net::ServiceScope> net_service;
        if (stream || endpoint)
        {
            net_service.emplace(net::ServiceScope::Access::update);
        }
        if (stream)
        {
            const auto released = native_tcp_service_ ? native_tcp_service_->close(stream)
                                                      : Status::not_initialized("TCP endpoint owner is unavailable");
            if (result && !released)
            {
                result = released;
            }
        }
        if (endpoint)
        {
            const auto released = native_udp_service_ ? native_udp_service_->close(endpoint)
                                                      : Status::not_initialized("UDP endpoint owner is unavailable");
            if (result && !released)
            {
                result = released;
            }
        }
    }
    auto wake_and_retire = [&](u16 index)
    {
        if (index >= pipes_.size())
        {
            return;
        }
        if (!quiet_fifo)
        {
            wake_waiters(ThreadWaitReason::pipe_read, index);
            wake_waiters(ThreadWaitReason::pipe_write, index);
        }
        const auto released = finish_pipe_close(index);
        if (result && !released)
        {
            result = released;
        }
    };
    wake_and_retire(pipe);
    wake_and_retire(unix_write_pipe);
    // The rights collection walks every open description, so it runs only while
    // rights are in flight (spec 4.13) and after a release that can strand some.
    // Whether another collection runs is decided under ofd_table, inside it.
    if (collect && rights_in_flight())
    {
        const auto collected = collect_unix_rights();
        if (result && !collected)
        {
            result = collected;
        }
    }
    return result;
}

Status SchedulerState::record_lock(
    RecordLock& request,
    bool query,
    bool park,
    ProcessResources* files,
    i32 fd,
    u16 description
)
{
    OwedWakeBatch owed{owed_wakes_};
    const auto channel = record_wait_key(request.key);
    constexpr auto reason = ThreadWaitReason::device_read;
    {
        // Only classic setters require the descriptor at grant. Queries and
        // OFD locks stay with the syscall pin even across close or dup2.
        std::optional<FilesGuard> guard;
        if (files && !query && request.pid != RecordLock::ofd_pid)
        {
            guard.emplace(files->files_lock.lock());
            const auto* slot = files->files.entry(fd);
            if (!slot || !slot->used || slot->description != description)
            {
                return Status::bad_descriptor("record lock descriptor changed");
            }
        }
        const OfdGuard table(ofd_table_);
        u32 uid{};
        const auto capacity = claimable(RecordLocks::limit, RecordLocks::reserved, &uid);
        if (request.type != 2)
        {
            const auto conflict = record_locks_.conflict(request);
            if (query)
            {
                request = conflict;
                return {};
            }
            if (conflict.owner)
            {
                if (park)
                {
                    if (record_locks_.cycle(request, [&](WaitTicket t) { return wait_pending(t); }))
                    {
                        return Status::busy("record lock deadlock");
                    }
                    RecordLocks::Wait* slot = nullptr;
                    usize charged{};
                    for (auto& entry : std::span{record_locks_.waits}.first(capacity))
                    {
                        if (!entry.request.owner && !slot)
                        {
                            slot = &entry;
                        }
                        charged += entry.request.owner && entry.request.uid == uid;
                    }
                    if (!slot || (uid && charged >= locks_per_uid))
                    {
                        return Status::no_memory("record wait table full");
                    }
                    auto ticket = register_current_wait(reason, channel);
                    if (!ticket)
                    {
                        return ticket.status();
                    }
                    *slot = {ticket.value(), request};
                    slot->request.uid = uid;
                }
                return Status::would_block("conflicting record lock");
            }
        }
        owed.owe(static_cast<u8>(reason), channel);
        if (!record_locks_.replace(request, capacity, uid))
        {
            return Status::no_memory("record lock table full");
        }
    }
    wake_waiters(reason, channel);
    return {};
}

// The registration transferred its counted socket reference and packet.
// Neither the OFD table nor the queue lock may nest the network gate.
void mqueue::deliver(SchedulerState& scheduler, Cookie cookie, bool fired)
{
    if (!cookie.packet)
    {
        return;
    }
    const auto id = cookie.description;
    const PinnedDescription pin(scheduler, id, scheduler.open_description(id), true);
    const net::ServiceScope gate(net::ServiceScope::Access::update);
    auto& socket = pin->route;
    auto* packet = cookie.packet;
    socket.pool = scheduler.file_pages();
    if (socket.packets >= socket.max_packets || socket.queued + Cookie::size > socket.rcvbuf)
    {
        release_file_page(socket.pool, packet);
        socket.overflow = true;
    }
    else
    {
        packet->bytes[Cookie::size - 1] = fired ? 1 : 2;
        packet->length = Cookie::size;
        if (socket.tail)
        {
            socket.tail->next = packet;
        }
        else
        {
            socket.head = packet;
        }
        socket.tail = packet;
        ++socket.packets;
        socket.queued += Cookie::size;
    }
    socket.publish();
    scheduler.wake_waiters(ThreadWaitReason::device_read, route_wait_key(id));
}

Status SchedulerState::retire_closed_slot(ProcessResources& resources, i32 fd, u16 description)
{
    OwedWakeBatch owed{owed_wakes_};
    JobId job{};
    mqueue::Cookie cancelled{};
    bool stream{};
    u64 module{};
    {
        const OfdGuard table(ofd_table_);
        if (const auto* open = open_description(description))
        {
            if (open->desktop.kind == DesktopKind::mqueue)
            {
                const mqueue::Lock::Guard hold(mqueue::lock);
                if (auto* q = mqueue::find(open->desktop); q && q->registration.owner == &resources)
                {
                    cancelled = std::exchange(q->registration, {}).cookie;
                }
            }
            job = open->process_job;
            stream = static_cast<bool>(open->native_tcp_handle);
            if (stream || open->native_udp_handle)
            {
                request_wait_review(stream ? review_tcp : review_udp);
            }
            if (open->module_file)
            {
                module = fs::module_file_wait_key(open->module_file);
                owed.owe(static_cast<u8>(ThreadWaitReason::device_read), module);
            }
        }
    }
    mqueue::deliver(*this, cancelled, false);
    if (module)
    {
        // The slot went away even if a duplicate keeps the file alive.
        wake_waiters(ThreadWaitReason::device_read, module);
    }
    if (job)
    {
        const FilesGuard files(resources.files_lock.lock());
        if (!has_job_alias(resources.files, description))
        {
            close_job_control(job);
        }
    }
    if (native_tcp_service_ && stream)
    {
        const net::ServiceScope net;
        native_tcp_service_->descriptor_closed(&resources, fd, description);
    }
    return release_description(description);
}

std::optional<Status> SchedulerState::try_close_descriptor(
    ProcessResources& resources,
    i32 fd,
    bool resident,
    bool linux
)
{
    fs::Node* node{};
    std::optional<fs::notify::Batch> notices;
    OwedWakeBatch owed{owed_wakes_};
    ClosedDescriptor closed{};
    u16 id{};
    {
        const FilesGuard files(resources.files_lock.lock());
        auto* slot = resources.files.mutable_entry(fd);
        if (!slot || !slot->used)
        {
            return linux ? Status::bad_descriptor("bad file descriptor")
                         : Status::invalid_argument("bad file descriptor");
        }
        id = slot->description;
        const auto* open = slot->open;
        // A sole RAM reference needs neither provider teardown nor a retired OFD copy.
        if (open && open->node && open->node->ram_node() && !open->module_file && open->pipe == invalid_description
            && id >= 3 && !open->desktop && !open->native_udp_handle && !open->native_tcp_handle
            && !open->native_shared_file && !open->unix_endpoint && !open->pty_endpoint && !open->process_job)
        {
            const OfdGuard table(ofd_table_);
            if (open->references == 1 && record_locks_.empty() && !desktop_objects_.flock_count()
                && !descriptions_.watches(id))
            {
                node = open->node;
                resources.files.assign(fd, *slot, {});
                if (open->alias)
                {
                    fs::notify::closed_file(*open, notices);
                }
                descriptions_.retire(id);
            }
        }
        if (!node)
        {
            if (resident)
            {
                return {};
            }
            resources.files.assign(fd, *slot, {});
            closed.removed(*this, resources, fd, id, owed);
        }
    }
    if (node)
    {
        notices.reset();
        return node->release();
    }
    closed.wake(*this);
    return closed.retire(*this, resources);
}

Status SchedulerState::close_descriptor(ProcessResources& resources, i32 fd)
{
    return *try_close_descriptor(resources, fd, false, false);
}

Status SchedulerState::close_descriptors(ProcessResources& resources, i32 first, i32 last, bool exec)
{
    if (first < 0)
    {
        first = 0;
    }
    if (last >= static_cast<i32>(max_process_fds))
    {
        last = static_cast<i32>(max_process_fds) - 1;
    }
    Status result{};
    for (i32 cursor = first; cursor <= last;)
    {
        OwedWakeBatch owed{owed_wakes_};
        std::array<ClosedDescriptor, retire_batch> batch{};
        usize count{};
        {
            const FilesGuard files(resources.files_lock.lock());
            while (cursor <= last && count < batch.size())
            {
                const auto fd = resources.files.next_open(cursor, exec);
                if (fd < 0 || fd > last)
                {
                    cursor = last + 1;
                    break;
                }
                const auto description = resources.files.entry(fd)->description;
                resources.files.assign(fd, {});
                batch[count++].removed(*this, resources, fd, description, owed);
                cursor = fd + 1;
            }
        }
        // No wait may depend on completion of an earlier provider callback.
        const auto removed = std::span{batch}.first(count);
        for (const auto& closed : removed)
        {
            closed.wake(*this);
        }
        for (const auto& closed : removed)
        {
            const auto released = closed.retire(*this, resources);
            if (result && !released)
            {
                result = released;
            }
        }
    }
    return result;
}

Status SchedulerState::close_descriptor_range(ProcessResources& resources, i32 first, i32 last)
{
    return close_descriptors(resources, first, last, false);
}

Status SchedulerState::close_on_exec_descriptors(ProcessResources& resources)
{
    return close_descriptors(resources, 0, static_cast<i32>(max_process_fds) - 1, true);
}

// Trap capture holds mm. Copy only the provider identity, without entering a service.
SchedulerState::SocketProvider SchedulerState::socket_provider(const ProcessResources& resources, i32 fd) const
{
    const FilesGuard files(resources.files_lock.lock());
    const auto* slot = resources.files.entry(fd);
    if (!slot || !slot->used)
    {
        return SocketProvider::other;
    }
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(slot->description);
    if (!open || !open->references || open->reservation)
    {
        return SocketProvider::other;
    }
    if (open->native_tcp_handle || open->native_udp_handle)
    {
        if ((open->native_tcp_handle && open->native_udp_handle) || open->native_shared_file || open->unix_endpoint
            || open->node || open->pipe != invalid_description || open->unix_write_pipe != invalid_description
            || open->console || open->input_console || open->desktop || open->module_file || open->pty_endpoint)
        {
            return SocketProvider::other;
        }
        return open->native_tcp_handle ? SocketProvider::tcp : SocketProvider::udp;
    }
    if (open->route.socket)
    {
        return SocketProvider::route;
    }
    return unix_socket_locked(slot->description) ? SocketProvider::unix_socket : SocketProvider::other;
}

const OpenFileDescription* SchedulerState::referenced_description(u16 id) const
{
    const OfdGuard table(ofd_table_);
    const auto* open = open_description(id);
    return open && open->references ? open : nullptr;
}

PinnedDescription SchedulerState::pin_descriptor(
    ProcessResources& resources,
    i32 fd,
    bool shared,
    std::optional<u16> required,
    u64* installation
)
{
    u16 id = invalid_description;
    {
        const FilesGuard files(resources.files_lock.lock());
        const auto* slot = resources.files.entry(fd);
        if (!slot || !slot->used)
        {
            return {};
        }
        id = slot->description;
        // Another description than the one required is never referenced: its
        // release could otherwise be the last, wherever the pin is dropped.
        if (required && id != *required)
        {
            return {};
        }
        if (installation)
        {
            *installation = slot->installation;
        }
        if (!shared)
        {
            return PinnedDescription{*this, id, slot->open, false};
        }
        // ofd_table nests inside files: the slot cannot change before the
        // reference is taken.
        const OfdGuard table(ofd_table_);
        auto* open = slot->open;
        if (!open || !open->references || open->references == ~usize{0})
        {
            return {};
        }
        ++open->references;
        return PinnedDescription{*this, id, open, true};
    }
}

Result<SchedulerState::DescriptorSlot> SchedulerState::reserve_descriptor_slot(ProcessResources& resources, i32 minimum)
{
    if (minimum < 0)
    {
        return Status::invalid_argument("negative minimum descriptor");
    }
    auto token = next_descriptor_token();
    if (!token)
    {
        return token.status();
    }
    for (;;)
    {
        i32 fd;
        {
            const FilesGuard files(resources.files_lock.lock());
            fd = resources.files.lowest_free(minimum, resources.limits.descriptors());
            if (fd < 0)
            {
                return Status::process_file_limit("file descriptor table full");
            }
            if (auto* slot = resources.files.mutable_entry(fd))
            {
                resources.files.assign(fd, *slot, {.reservation = token.value()});
                return DescriptorSlot{fd, token.value()};
            }
        }
        if (auto status = resources.files.ensure(fd, pipe_pages_, &resources.files_lock); !status)
        {
            return status;
        }
    }
}

// Issue the installation token and the initial pin in the same table hold.
Result<u16> SchedulerState::reserve_open(ProcessResources& resources, DescriptorSlot& reserved, bool window_service)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    for (;;)
    {
        i32 fd;
        {
            const FilesGuard files(resources.files_lock.lock());
            fd = resources.files.lowest_free(0, resources.limits.descriptors());
            if (fd < 0)
            {
                return Status::process_file_limit("file descriptor table full");
            }
            if (auto* slot = resources.files.mutable_entry(fd))
            {
                const OfdGuard table(ofd_table_);
                if (next_unix_receive_token_ == ~u64{0})
                {
                    return Status::overflow("shared descriptor operation token exhausted");
                }
                static constexpr OpenFileDescription empty{};
                auto id = claim_description_locked(empty, window_service, true);
                if (!id)
                {
                    return id.status();
                }
                reserved = {fd, next_unix_receive_token_++};
                resources.files.assign(fd, *slot, {.reservation = reserved.token});
                return id;
            }
        }
        if (auto status = resources.files.ensure(fd, pipe_pages_, &resources.files_lock); !status)
        {
            return status;
        }
    }
}

static Status finish_open(OpenFileDescription* open, const SchedulerState::FileOpen& file, FilePages* pool)
{
    if (!open || !open->references || open->reservation || !file.node || open->node != file.node)
    {
        return Status::bad_descriptor("pending file description lost its node");
    }
    // Keep the canonical counts and the provider holds acquired during open.
    open->readable = file.readable;
    open->writable = file.writable;
    open->large_file = file.large_file;
    open->flags = file.flags;
    open->mount_id = file.mount_id;
    open->proc_inode = file.inode;
    open->control = file.control;
    // A diagnostic path must not turn an otherwise successful open into ENOMEM.
    if (!open->path.assign(file.path) && file.path.size() < path_capacity && !open->long_path)
    {
        if (auto* saved = acquire_file_page<OpenFileDescription::LongPath>(pool))
        {
            open->long_path = saved;
            open->path_pool = pool;
            for (usize i = 0; i < file.path.size(); ++i)
            {
                (*saved)[i] = file.path[i];
            }
            (*saved)[file.path.size()] = 0;
        }
    }
    return {};
}

Status SchedulerState::install_reserved_descriptor(
    ProcessResources& resources,
    DescriptorSlot& reserved,
    u16 description,
    bool close_on_exec,
    DescriptorReference reference,
    const FileOpen* opening
)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    std::optional<fs::notify::Batch> notices;
    auto* slot = resources.files.mutable_entry(reserved.fd);
    if (!reserved || !slot)
    {
        return Status::invalid_argument("invalid descriptor reservation");
    }
    OpenFileDescription* file;
    {
        const OfdGuard table(ofd_table_);
        file = open_description(description);
        if (!file || file->reservation)
        {
            return Status::busy("canonical description belongs to a prepared operation");
        }
        if (reference == DescriptorReference::transfer && !file->references)
        {
            return Status::bad_descriptor("no open description reference to transfer");
        }
        if (opening)
        {
            if (reference != DescriptorReference::transfer)
            {
                return Status::busy("opening requires a transferred reference");
            }
            if (auto status = finish_open(file, *opening, pipe_pages_); !status)
            {
                return status;
            }
        }
    }
    if (reference == DescriptorReference::retain)
    {
        if (auto status = retain_description(description); !status)
        {
            return status;
        }
    }
    {
        const FilesGuard files(resources.files_lock.lock());
        if (!slot->used && slot->reservation == reserved.token
            && (!file->process_job || has_job_alias(resources.files, description)))
        {
            if (file->alias && !file->alias->opened)
            {
                fs::notify::opened_file(*file, notices);
            }
            resources.files.assign(
                reserved.fd,
                *slot,
                FileDescriptor{
                    .used = true,
                    .close_on_exec = close_on_exec,
                    .description = description,
                    .open = file,
                    .installation = reserved.token
                }
            );
            reserved = {};
            return Status::success();
        }
    }
    if (reference == DescriptorReference::retain)
    {
        record_resource_failure(release_description(description), reserved.fd, description, 0, false);
    }
    return Status::busy("descriptor reservation was lost before publication");
}

void SchedulerState::cancel_descriptor_slot(ProcessResources& resources, DescriptorSlot& reserved)
{
    if (!reserved)
    {
        return;
    }
    const FilesGuard files(resources.files_lock.lock());
    if (auto* slot = resources.files.entry(reserved.fd); slot && !slot->used && slot->reservation == reserved.token)
    {
        resources.files.assign(reserved.fd, {});
    }
    reserved = {};
}

namespace
{
// Linux pipes have one logical slot per page. Payload stays in the packed
// ring. Plain pipes have no sender credentials or datagrams, so their range
// ends track slots (consume_writers already retires them on read), and
// packet_head holds the used length of the last slot, independent of reads.
// Zero selects the native byte ring. A full tail cannot accept a merge.
bool slot_pipe(const PipeBuffer& pipe)
{
    return (pipe.inode || pipe.fifo) && pipe.packet_head;
}

usize pipe_space(const PipeBuffer& pipe)
{
    if (!slot_pipe(pipe))
    {
        return pipe.available();
    }
    const auto tail = pipe.ranges ? pipe_capacity - pipe.packet_head : 0;
    return pipe.capacity - pipe.ranges * pipe_capacity + tail;
}

void append_slots(PipeBuffer& pipe, usize bytes, bool merge)
{
    static_assert(max_pipe_capacity / pipe_capacity <= PipeBuffer{}.writers_by_range.size());
    if (merge && pipe.ranges && bytes <= pipe_capacity - pipe.packet_head)
    {
        pipe.packet_head += bytes;
        pipe.writers_by_range[pipe.ranges - 1].end += bytes;
        return;
    }
    usize end = pipe.size;
    while (bytes)
    {
        const auto part = bytes < pipe_capacity ? bytes : pipe_capacity;
        end += part;
        pipe.writers_by_range[pipe.ranges++].end = end;
        pipe.packet_head = merge ? part : pipe_capacity;
        bytes -= part;
    }
}
} // namespace

Result<WaitTicket> SchedulerState::arm_pipe_wait(ThreadWaitReason reason, u16 pipe, usize needed)
{
    if (pipe >= pipes_.size())
    {
        return Status::invalid_argument("invalid pipe");
    }
    auto ticket = register_current_wait(reason, pipe);
    if (!ticket)
    {
        return ticket;
    }
    // Linked first. A change after this check wakes the published ticket.
    const bool ready = [&]
    {
        const PipeGuard guard(pipe_locks_[pipe]);
        const auto& buffer = pipes_[pipe];
        return !buffer.used || buffer.shut
               || (reason == ThreadWaitReason::pipe_read ? buffer.size != 0 || !buffer.writers
                                                         : pipe_space(buffer) >= needed || !buffer.readers);
    }();
    if (ready)
    {
        static_cast<void>(complete_wait(ticket.value(), WaitCompletion::ready, WakeSource::thread));
    }
    return ticket;
}

// Only a frozen exit owner can detach files before the zombie commit.
// Job aliases and terminal hangups must still follow the tree transaction.
void SchedulerState::drain_exiting_files(ProcessControlBlock& process)
{
    auto& resources = process.resources();
    if (resources.unix_receive_operations || resources.prepared_descriptor_operations)
    {
        return;
    }
    usize consumed = 0;
    {
        const smp::ProcessWork work{smp::ProcessPhase::destroy, true};
        for (i32 fd = resources.files.next_open(0); fd >= 0; fd = resources.files.next_open(fd + 1))
        {
            const auto& entry = *resources.files.entry(fd);
            const auto* open = entry.open;
            if (!open || (!(open->console || open->input_console) && (!open->node || !open->node->concurrent_io()))
                || open->process_local() || open->pty_endpoint || open->module_file || open->unix_endpoint)
            {
                continue;
            }
            const auto description = entry.description;
            const auto mount = open->mount_id;
            ++consumed;
            record_resource_failure(close_descriptor(resources, fd), fd, description, mount, false);
        }
        FileDescriptorTable detached;
        {
            const FilesGuard files(resources.files_lock.lock());
            if (!resources.files.open_count())
            {
                detached = std::move(resources.files);
            }
        }
    }
    while (consumed)
    {
        --consumed;
        count_resource_event(resource_drain_report_.descriptors_consumed);
    }
}

void SchedulerState::release_resources(ProcessResources& resources)
{
    static_cast<void>(drain_resources(resources));
}

void SchedulerState::record_resource_failure(Status status, i32 fd, u16 description, usize mount_id, bool cwd)
{
    if (status)
    {
        return;
    }
    const smp::ScopedSpinLock guard(resource_failure_lock_);
    count_resource_event(resource_drain_report_.failed_releases);
    if (resource_drain_report_.first_failure)
    {
        resource_drain_report_.first_failure = status;
        resource_drain_report_.first_failed_fd = fd;
        resource_drain_report_.first_failed_description = description;
        resource_drain_report_.first_failed_mount_id = mount_id;
        resource_drain_report_.first_failed_cwd = cwd;
    }
}

Status SchedulerState::consume_resources(ProcessResources& resources)
{
    if (resources.unix_receive_operations || resources.prepared_descriptor_operations)
    {
        return Status::busy("prepared descriptor operation still owns process resources");
    }
    Status result{};
    for (i32 fd = resources.files.next_open(0); fd >= 0; fd = resources.files.next_open(fd + 1))
    {
        const auto description = resources.files.entry(fd)->description;
        const auto* open = open_description(description);
        const auto mount_id = open ? open->mount_id : 0;
        count_resource_event(resource_drain_report_.descriptors_consumed);
        const auto released = close_descriptor(resources, fd);
        record_resource_failure(released, fd, description, mount_id, false);
        if (result && !released)
        {
            result = released;
        }
    }
    fs::Node* cwd;
    usize mount_id;
    {
        // A procfs reader can still hold a pin on the departing process.
        const FilesGuard files(resources.files_lock.lock());
        resources.files.clear();
        cwd = std::exchange(resources.cwd_node, nullptr);
        mount_id = std::exchange(resources.cwd_mount_id, 0);
        resources.cwd_path.clear();
    }
    resources.memory = {};
    resources.mappings = {};
    if (cwd)
    {
        count_resource_event(resource_drain_report_.cwd_consumed);
        const auto released = cwd->release();
        record_resource_failure(released, -1, invalid_description, mount_id, true);
        if (result && !released)
        {
            result = released;
        }
    }
    return result;
}

Status SchedulerState::drain_resources(ProcessResources& resources)
{
    if (resource_drain_report_.active)
    {
        return Status::busy("scheduler resource cleanup is already active");
    }
    resource_drain_report_.active = true;
    ResourceDrainAdmission admission{resource_drain_report_.active};
    count_resource_event(resource_drain_report_.operations);
    return consume_resources(resources);
}

bool SchedulerState::pipe_endpoint_audit(u16 pipe, bool writable) const
{
    bool found{};
    descriptions_.visit(
        [&](const auto& description)
        {
            if (description.references != 0
                && (writable && description.unix_write_pipe != invalid_description ? description.unix_write_pipe
                                                                                   : description.pipe)
                       == pipe
                && (writable ? description.writable : description.readable))
            {
                found = true;
            }
        }
    );
    return found;
}

// The caller holds the pipe lock.
bool SchedulerState::pipe_has_endpoint(u16 pipe, bool writable) const
{
    if (pipe >= pipes_.size())
    {
        return false;
    }
    const bool counted = (writable ? pipes_[pipe].writers : pipes_[pipe].readers) != 0;
    // Even locked teardown can run beside changes to the description table.
    if constexpr (smp::lock_debug_enabled)
    {
        if (ofd_table_.owned_by_current_cpu() && pipes_[pipe].used && pipe_endpoint_audit(pipe, writable) != counted)
        {
            smp::count_check(smp::KernelCheck::audit_repairs, "pipe endpoint count differs from the table");
            return !counted;
        }
    }
    return counted;
}

Result<PipeReadiness> SchedulerState::pipe_readiness(u16 pipe) const
{
    if (pipe >= pipes_.size())
    {
        return Status::bad_descriptor("invalid pipe");
    }
    const PipeGuard guard(pipe_locks_[pipe]);
    if (!pipes_[pipe].used)
    {
        return Status::bad_descriptor("invalid pipe");
    }
    return PipeReadiness{
        .buffered = pipes_[pipe].datagram && pipes_[pipe].rights_count
                        ? pipes_[pipe].rights[pipes_[pipe].packet_head].end
                        : pipes_[pipe].size,
        .available = pipe_space(pipes_[pipe]),
        .readers = !pipes_[pipe].shut && pipe_has_endpoint(pipe, false),
        .writers = !pipes_[pipe].shut && pipe_has_endpoint(pipe, true),
        .reader_generation = pipes_[pipe].reader_generation,
        .writer_generation = pipes_[pipe].writer_generation,
        .inode = pipes_[pipe].inode,
        .uid = pipes_[pipe].uid,
        .gid = pipes_[pipe].gid
    };
}

Status SchedulerState::claim_pipes(std::span<u16> claimed)
{
    const OfdGuard table(ofd_table_);
    return claim_pipes_locked(claimed);
}

Status SchedulerState::claim_pipes_locked(std::span<u16> claimed)
{
    usize found{};
    const auto limit = claimable(pipes_.size(), system_process_pipes);
    for (usize i = 0; i < limit && found != claimed.size(); ++i)
    {
        if (pipes_[i].used)
        {
            continue;
        }
        if (!pipe_rings_[i])
        {
            pipe_rings_[i] = reinterpret_cast<std::byte*>(allocate_run(1));
        }
        if (!pipe_rings_[i])
        {
            break;
        }
        claimed[found++] = static_cast<u16>(i);
    }
    if (found != claimed.size())
    {
        ++pipe_use_.refused;
        return Status::system_file_limit("pipe table full");
    }
    for (const auto pipe : claimed)
    {
        pipe_use_.claimed(pipe);
        const PipeGuard guard(pipe_locks_[pipe]);
        pipes_[pipe] = PipeBuffer{.used = true, .data = pipe_rings_[pipe]};
    }
    return {};
}

void SchedulerState::release_idle_pipe_pages()
{
    const OfdGuard table(ofd_table_);
    for (usize i = 0; i < pipes_.size(); ++i)
    {
        if (pipe_rings_[i] && !pipes_[i].used)
        {
            release_run(reinterpret_cast<uptr>(std::exchange(pipe_rings_[i], nullptr)), 1);
        }
    }
}

void SchedulerState::unclaim_pipe(u16 pipe)
{
    if (pipe >= pipes_.size())
    {
        return;
    }
    const OfdGuard table(ofd_table_);
    const PipeGuard guard(pipe_locks_[pipe]);
    if (!pipes_[pipe].closing && !pipes_[pipe].readers && !pipes_[pipe].writers && !pipes_[pipe].rights_count)
    {
        pipes_[pipe] = {};
    }
}

// A pending open counts as an endpoint. An arrival still matches if the
// peer closes before this opener next runs.
Status SchedulerState::attach_fifo(u16 id, bool nonblocking, u32 uid, u32 gid)
{
    u16 pipe = invalid_description;
    OwedWakeBatch owed{owed_wakes_};
    {
        const OfdGuard table(ofd_table_);
        auto* open = open_description(id);
        if (!open || !open->references || !open->node || open->pipe != invalid_description)
        {
            return Status::bad_descriptor("invalid FIFO open");
        }
        for (usize i = 0; i < pipes_.size(); ++i)
        {
            if (pipes_[i].fifo == open->node && (pipes_[i].readers || pipes_[i].writers))
            {
                pipe = static_cast<u16>(i);
                break;
            }
        }
        if (nonblocking && !open->readable && (pipe == invalid_description || !pipes_[pipe].readers))
        {
            return Status::no_device("FIFO has no reader");
        }
        if (pipe == invalid_description)
        {
            if (auto status = claim_pipes_locked({&pipe, 1}); !status)
            {
                return status;
            }
            auto& buffer = pipes_[pipe];
            buffer.fifo = open->node;
            buffer.packet_head = pipe_capacity;
            buffer.uid = uid;
            buffer.gid = gid;
            buffer.paged = pipe_pages_ != nullptr;
            if (buffer.paged && pipe_charge(uid) + max_pipe_capacity - pipe_capacity <= pipe_extra_budget)
            {
                buffer.capacity = max_pipe_capacity;
            }
        }
        open->pipe = pipe;
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        // Additional opens leave both readiness and the rendezvous unchanged.
        const bool first = (open->readable && !buffer.readers) || (open->writable && !buffer.writers);
        if (open->readable)
        {
            ++buffer.readers;
            ++buffer.reader_generation;
        }
        if (open->writable)
        {
            ++buffer.writers;
            ++buffer.writer_generation;
        }
        if (!buffer.writers)
        {
            open->fifo_peer_generation = buffer.writer_generation;
        }
        if (!buffer.readers)
        {
            open->fifo_peer_generation = buffer.reader_generation;
        }
        if (!first)
        {
            return {};
        }
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), pipe);
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
    }
    wake_waiters(ThreadWaitReason::pipe_read, pipe);
    wake_waiters(ThreadWaitReason::pipe_write, pipe);
    return {};
}

Status SchedulerState::finish_file_description(u16 id, const FileOpen& file)
{
    const OfdGuard table(ofd_table_);
    return finish_open(open_description(id), file, pipe_pages_);
}

fs::notify::Alias* SchedulerState::name_description(u16 id)
{
    // The caller's reference keeps the page, and nobody else knows the record.
    auto* open = open_description(id);
    open->alias = &descriptions_.alias(id);
    open->alias->reset();
    open->alias->slot = id;
    return open->alias;
}

void SchedulerState::discard_description(u16 id)
{
    static_cast<void>(discard_description(id, {}));
}

bool SchedulerState::discard_description(u16 id, net::TcpStreamHandle expected)
{
    const OfdGuard table(ofd_table_);
    auto* open = open_description(id);
    if (id < 3 || !open || open->references || open->reservation || (expected && open->native_tcp_handle != expected))
    {
        return false;
    }
    descriptions_.retire(id);
    return true;
}

// Capacity charges move only under ofd_table. A page straddling the
// circular end can cost one more frame than the nominal byte charge.
usize SchedulerState::pipe_charge(u32 uid) const
{
    usize total{};
    for (const auto& pipe : pipes_)
    {
        if (pipe.used && pipe.uid == uid)
        {
            total += pipe.capacity - pipe_capacity;
        }
    }
    return total;
}

Result<usize> SchedulerState::pipe_size(u16 pipe, std::optional<u32> requested)
{
    if (pipe >= pipes_.size())
    {
        return Status::bad_descriptor("invalid pipe");
    }
    OwedWakeBatch owed{owed_wakes_};
    usize capacity = pipe_capacity;
    {
        const OfdGuard table(ofd_table_);
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        if (!buffer.used || (!buffer.inode && !buffer.fifo))
        {
            return Status::bad_descriptor("not an ordinary pipe");
        }
        if (!requested)
        {
            return buffer.capacity;
        }
        if (*requested > 0x80000000u)
        {
            return Status::invalid_argument("pipe size overflow");
        }
        if (*requested > max_pipe_capacity)
        {
            return Status::permission("pipe size limit");
        }
        while (capacity < *requested)
        {
            capacity *= 2;
        }
        if (capacity < buffer.size || (slot_pipe(buffer) && capacity < buffer.ranges * pipe_capacity))
        {
            return Status::busy("pipe data does not fit the requested capacity");
        }
        if (capacity > buffer.capacity
            && (!buffer.paged || pipe_charge(buffer.uid) + capacity - buffer.capacity > pipe_extra_budget))
        {
            return Status::permission("pipe page budget");
        }
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
        buffer.capacity = capacity;
    }
    wake_waiters(ThreadWaitReason::pipe_write, pipe);
    return capacity;
}

Status SchedulerState::prepare_pipe_pages(PipeBuffer& buffer, usize count)
{
    if (!buffer.paged)
    {
        return {};
    }
    for (usize offset = 0; offset < count;)
    {
        const auto index = buffer.position(buffer.size + offset);
        const auto page = index / pipe_capacity;
        if (page && !buffer.pages[page - 1])
        {
            auto frame = pipe_pages_->allocate_object_run(1, pipe_capacity, false);
            if (!frame)
            {
                trim_pipe_pages(buffer);
                return frame.status();
            }
            buffer.pages[page - 1] = frame.value();
            ++buffer.extra_pages;
        }
        offset += pipe_capacity - index % pipe_capacity;
    }
    return {};
}

void SchedulerState::trim_pipe_pages(PipeBuffer& buffer)
{
    if (!buffer.paged)
    {
        return;
    }
    if (!buffer.size)
    {
        buffer.head = 0;
    }
    if (!buffer.extra_pages)
    {
        return;
    }
#ifdef OK_NET_POINT
    OK_NET_POINT(page_scans, 1);
#endif
    for (usize i = 0; i < buffer.pages.size(); ++i)
    {
        auto& address = buffer.pages[i];
        if (!address)
        {
            continue;
        }
        const auto base = (i + 1) * pipe_capacity;
        if (buffer.size
            && (buffer.head / pipe_capacity == i + 1
                || (base + max_pipe_capacity - buffer.head) % max_pipe_capacity < buffer.size))
        {
            continue;
        }
        if (auto status = pipe_pages_->release_object_run(address, 1); !status)
        {
            static_cast<void>(pipe_pages_->quarantine_object_run(address, 1));
        }
        address = 0;
        --buffer.extra_pages;
    }
}

// Neither end may close while the other is still an uncounted reservation.
Status SchedulerState::install_endpoints(
    ProcessResources& resources,
    std::span<DescriptorSlot> slots,
    std::span<const u16> descriptions,
    bool close_on_exec
)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (slots.size() != descriptions.size())
    {
        return Status::invalid_argument("endpoint reservation count mismatch");
    }
    const FilesGuard files(resources.files_lock.lock());
    const OfdGuard table(ofd_table_);
    for (const auto& slot : slots)
    {
        const auto* target = resources.files.entry(slot.fd);
        if (!slot || !target || target->used || target->reservation != slot.token)
        {
            return Status::busy("endpoint descriptor reservation was lost");
        }
    }
    for (usize i = 0; i < slots.size(); ++i)
    {
        auto& open = *open_description(descriptions[i]);
        open.references = 1;
        count_pipe_endpoints(open, +1);
        auto& slot = slots[i];
        resources.files.assign(
            slot.fd,
            FileDescriptor{
                .used = true,
                .close_on_exec = close_on_exec,
                .description = descriptions[i],
                .open = &open,
                .installation = slot.token
            }
        );
        slot = {};
    }
    return {};
}

Result<std::array<i32, 2>> SchedulerState::create_pipe(
    ProcessResources& resources,
    bool close_on_exec,
    u32 status_flags,
    u32 uid,
    u32 gid
)
{
    if (status_flags & 0x3u)
    {
        return Status::invalid_argument("pipe status flags contain an access mode");
    }
    // Global pipe/file resources precede descriptor-slot admission, as in
    // Linux create_pipe_files followed by get_unused_fd_flags. No state is
    // published until every bounded capacity check succeeds.
    {
        const OfdGuard table(ofd_table_);
        if (descriptions_.available(user::is_system_uid(caller_uid())) < 2)
        {
            return Status::system_file_limit("pipe needs two open descriptions");
        }
    }
    std::array<u16, 1> pipe{invalid_description};
    if (auto status = claim_pipes(pipe); !status)
    {
        return status;
    }
    {
        const OfdGuard table(ofd_table_);
        const PipeGuard guard(pipe_locks_[pipe[0]]);
        auto& buffer = pipes_[pipe[0]];
        buffer.inode = next_pipe_inode_++;
        if (resources.personality == UserPersonality::linux)
        {
            buffer.packet_head = pipe_capacity;
        }
        buffer.uid = uid;
        buffer.gid = gid;
        buffer.paged = pipe_pages_ != nullptr;
        if (buffer.paged && pipe_charge(uid) + max_pipe_capacity - pipe_capacity <= pipe_extra_budget)
        {
            buffer.capacity = max_pipe_capacity;
        }
    }
    std::array<DescriptorSlot, 2> slots{};
    for (auto& slot : slots)
    {
        auto reserved = reserve_descriptor_slot(resources);
        if (!reserved)
        {
            for (auto& taken : slots)
            {
                cancel_descriptor_slot(resources, taken);
            }
            unclaim_pipe(pipe[0]);
            return reserved.status().code() == StatusCode::process_file_limit
                       ? Status::process_file_limit("pipe needs two free descriptors")
                       : reserved.status();
        }
        slot = reserved.value();
    }
    const std::array<i32, 2> fds{slots[0].fd, slots[1].fd};
    auto reader = allocate_description(
        OpenFileDescription{.used = true, .readable = true, .flags = status_flags, .pipe = pipe[0]}
    );
    auto writer = allocate_description(
        OpenFileDescription{.used = true, .writable = true, .flags = status_flags | 1u, .pipe = pipe[0]}
    );
    if (!reader || !writer)
    {
        if (reader)
        {
            discard_description(reader.value());
        }
        if (writer)
        {
            discard_description(writer.value());
        }
        for (auto& taken : slots)
        {
            cancel_descriptor_slot(resources, taken);
        }
        unclaim_pipe(pipe[0]);
        return !reader ? reader.status() : writer.status();
    }
    if (auto status = install_endpoints(resources, slots, std::array{reader.value(), writer.value()}, close_on_exec);
        !status)
    {
        discard_description(reader.value());
        discard_description(writer.value());
        for (auto& taken : slots)
        {
            cancel_descriptor_slot(resources, taken);
        }
        unclaim_pipe(pipe[0]);
        return status;
    }
    return fds;
}

Result<std::array<i32, 2>> SchedulerState::create_unix_socketpair(
    ProcessResources& resources,
    bool close_on_exec,
    u32 status_flags,
    UnixPeerCredentials credentials,
    bool datagram
)
{
    if (status_flags & 0x3u)
    {
        return Status::invalid_argument("socket status flags contain an access mode");
    }
    {
        const OfdGuard table(ofd_table_);
        if (descriptions_.available(user::is_system_uid(caller_uid())) < 2)
        {
            return Status::system_file_limit("socket pair needs two open descriptions");
        }
    }
    std::array<u16, 2> buffers{invalid_description, invalid_description};
    if (auto status = claim_pipes(buffers); !status)
    {
        return Status::system_file_limit("socket pair needs two stream buffers");
    }
    std::array<UnixEndpointHandle, 2> handles{};
    const auto unclaim = [&]
    {
        for (auto handle : handles)
        {
            if (handle)
            {
                static_cast<void>(release_unix_endpoint(handle));
            }
        }
        unclaim_pipe(buffers[0]);
        unclaim_pipe(buffers[1]);
    };
    if (datagram)
    {
        for (auto& handle : handles)
        {
            auto claimed = reserve_unix_endpoint();
            if (!claimed)
            {
                unclaim();
                return claimed.status();
            }
            handle = claimed.value();
        }
        const OfdGuard table(ofd_table_);
        for (usize i = 0; i < 2; ++i)
        {
            unix_endpoints_[handles[i].slot].destination = handles[1 - i];
            const PipeGuard guard(pipe_locks_[buffers[i]]);
            pipes_[buffers[i]].datagram = true;
        }
    }
    std::array<DescriptorSlot, 2> slots{};
    for (auto& slot : slots)
    {
        auto reserved = reserve_descriptor_slot(resources);
        if (!reserved)
        {
            for (auto& taken : slots)
            {
                cancel_descriptor_slot(resources, taken);
            }
            unclaim();
            return reserved.status().code() == StatusCode::process_file_limit
                       ? Status::process_file_limit("socket pair needs two free descriptors")
                       : reserved.status();
        }
        slot = reserved.value();
    }
    const std::array<i32, 2> fds{slots[0].fd, slots[1].fd};
    auto first = allocate_description(
        OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = true,
            .flags = 2u | status_flags,
            .pipe = buffers[0],
            .unix_write_pipe = datagram ? invalid_description : buffers[1],
            .unix_datagram = datagram,
            .pair_credentials = credentials,
            .unix_endpoint = handles[0]
        }
    );
    auto second = allocate_description(
        OpenFileDescription{
            .used = true,
            .readable = true,
            .writable = true,
            .flags = 2u | status_flags,
            .pipe = buffers[1],
            .unix_write_pipe = datagram ? invalid_description : buffers[0],
            .unix_datagram = datagram,
            .pair_credentials = credentials,
            .unix_endpoint = handles[1]
        }
    );
    if (!first || !second)
    {
        if (first)
        {
            discard_description(first.value());
        }
        if (second)
        {
            discard_description(second.value());
        }
        for (auto& taken : slots)
        {
            cancel_descriptor_slot(resources, taken);
        }
        unclaim();
        return !first ? first.status() : second.status();
    }
    if (auto status = install_endpoints(resources, slots, std::array{first.value(), second.value()}, close_on_exec);
        !status)
    {
        discard_description(first.value());
        discard_description(second.value());
        for (auto& taken : slots)
        {
            cancel_descriptor_slot(resources, taken);
        }
        unclaim();
        return status;
    }
    return fds;
}

Result<usize> SchedulerState::read_pipe(u16 pipe, std::span<std::byte> out, bool nonblocking, bool reserve)
{
    return read_pipe_data(pipe, out, nonblocking, reserve, true);
}

Result<usize> SchedulerState::read_pipe_data(
    u16 pipe,
    std::span<std::byte> out,
    bool nonblocking,
    bool reserve,
    bool rights
)
{
    if (pipe >= pipes_.size())
    {
        return Status::invalid_argument("invalid pipe");
    }
    UnixRightsRecord detached{};
    usize count{};
    bool wake_writers{};
    // The writers' wake, owed from the dequeue until wake_waiters returned
    // (spec 4.10).
    OwedWakeBatch owed{owed_wakes_};
    {
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        if (!buffer.used || buffer.datagram)
        {
            return Status::invalid_argument("invalid pipe");
        }
        if (out.empty())
        {
            return usize{0};
        }
        if (buffer.splice_read)
        {
            return Status::would_block("pipe head reserved");
        }
        if (buffer.size == 0)
        {
            if (buffer.shut || !pipe_has_endpoint(pipe, true))
            {
                return usize{0};
            }
            // A1: armed under the pipe lock that guards the emptiness.
            if (!nonblocking)
            {
                static_cast<void>(block_current(ThreadWaitReason::pipe_read, pipe));
            }
            return Status::would_block("pipe has no buffered data");
        }
        if (buffer.revision == ~u64{0})
        {
            return Status::overflow("stream revision cannot wrap");
        }
        u16 record = invalid_description;
        count = unix_read_count(pipe, out.size(), record);
        // Releasing a queued right can invoke a provider. Leave it for dispatch.
        if (!rights && record != invalid_description)
        {
            return Status::would_block("stream read needs rights retirement");
        }
        buffer.transfer(0, out.first(count));
        if (reserve)
        {
            // The provider may fail or accept only a prefix outside the pipe lock.
            buffer.splice_read = count != 0;
            return count;
        }
        // Reading a pipe that already had a spare slot is not a new
        // EPOLLOUT edge. UNIX streams and native byte rings wake as before.
        wake_writers = !slot_pipe(buffer) || pipe_space(buffer) < pipe_capacity;
        detached = consume_unix_bytes_locked(pipe, count, record);
        if (wake_writers)
        {
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
        }
    }
    if (wake_writers)
    {
        wake_waiters(ThreadWaitReason::pipe_write, pipe);
    }
    if (detached.used)
    {
        record_resource_failure(release_unix_record(detached), -1, invalid_description, 0, false);
    }
    return count;
}

void SchedulerState::finish_splice(u16 pipe, usize consumed)
{
    OwedWakeBatch owed{owed_wakes_};
    {
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        if (!buffer.splice_read)
        {
            return;
        }
        buffer.splice_read = false;
        // Only plain pipe ends can reserve a prefix.
        consume_unix_bytes_locked(pipe, consumed, invalid_description);
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), pipe);
        if (consumed)
        {
            owed.owe(static_cast<u8>(ThreadWaitReason::pipe_write), pipe);
        }
    }
    wake_waiters(ThreadWaitReason::pipe_read, pipe);
    if (consumed)
    {
        wake_waiters(ThreadWaitReason::pipe_write, pipe);
    }
}

Result<usize> SchedulerState::write_pipe(
    u16 pipe,
    std::span<const std::byte> in,
    bool nonblocking,
    bool atomic_request,
    UnixPeerCredentials sender
)
{
    const bool atomic = atomic_request && in.size() <= pipe_capacity;
    auto result = write_pipe_fragment(pipe, in, atomic, sender);
    if (!result && result.status().code() == StatusCode::would_block && !nonblocking)
    {
        static_cast<void>(arm_pipe_wait(ThreadWaitReason::pipe_write, pipe, atomic ? in.size() : 1));
    }
    return result;
}

Result<usize> SchedulerState::write_pipe_fragment(
    u16 pipe,
    std::span<const std::byte> in,
    bool atomic_request,
    UnixPeerCredentials sender
)
{
    if (pipe >= pipes_.size())
    {
        return Status::invalid_argument("invalid pipe");
    }
    usize count{};
    OwedWakeBatch owed{owed_wakes_};
    {
        const PipeGuard guard(pipe_locks_[pipe]);
        auto& buffer = pipes_[pipe];
        if (!buffer.used || buffer.datagram)
        {
            return Status::invalid_argument("invalid pipe");
        }
        if (in.empty())
        {
            return usize{0};
        }
        if (buffer.shut || !pipe_has_endpoint(pipe, false))
        {
            return Status::broken_pipe("pipe has no readers");
        }
        if (buffer.revision == ~u64{0})
        {
            return Status::overflow("stream revision cannot wrap");
        }
        auto available = pipe_space(buffer);
        // Copies from files always need fresh slots. A short write either
        // fits entirely in the tail or starts a new slot.
        if (slot_pipe(buffer) && (!atomic_request || in.size() > available % pipe_capacity))
        {
            available -= available % pipe_capacity;
        }
        if (available == 0 || (atomic_request && in.size() > available))
        {
            return Status::would_block("pipe buffer is full");
        }
        count = in.size() < available ? in.size() : available;
        if (auto status = prepare_pipe_pages(buffer, count); !status)
        {
            return status;
        }
        if (slot_pipe(buffer))
        {
            append_slots(buffer, count, atomic_request);
        }
        else if (!buffer.mark_writer(sender, count))
        {
            return Status::would_block("UNIX sender table full");
        }
        buffer.transfer(buffer.size, in.first(count));
        buffer.size += count;
        owed.owe(static_cast<u8>(ThreadWaitReason::pipe_read), pipe);
    }
    // A2: the data is visible under the pipe lock before the channel is woken,
    // and the wake is owed from there (spec 4.10).
    wake_waiters(ThreadWaitReason::pipe_read, pipe);
    return count;
}

Result<u8> SchedulerState::enqueue_pty_text(
    private_pty::Handle master,
    u64 generation,
    std::span<const std::byte> text,
    OwedWakeBatch& owed
)
{
    smp::check_held(tty_lock_, "SchedulerState::enqueue_pty_text");
    const TerminalRef ref{static_cast<u16>(master.slot + 1), master.generation};
    // Every change of the recipient has cleared the watch before it happened.
    if (generation != pty_field_.generation || ref != pty_field_.terminal
        || !pty_field_.foreground.load(std::memory_order_relaxed))
    {
        return Status::no_device("PTY recipient changed");
    }
    auto result = pty_transport_.write_text(master, text);
    if (!result)
    {
        return result.status();
    }
    const auto wakes = result.value().change.wakes;
    owe_pty(owed, master, wakes);
    return wakes;
}

// clang-format off: the order of these includes matters
#include "unix_rights.inc"
#include "unix_path.inc"
#include "descriptor_reservation.inc"
#include "pty_pair.inc"
#include "terminal_open.inc"
#include "desktop.inc"
// clang-format on

} // namespace ok::sched
