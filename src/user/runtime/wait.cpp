// poll/select readiness waits and wait4 child waits.
#include <ok/abi/linux_desktop.hpp>
#include <ok/net/tcp_stream_poll.hpp>
#include "ok/abi/linux_dispatch.hpp"
#include "ok/abi/linux_usage.hpp"
#include "ok/smp/hotplug.hpp"
#include "private.hpp"
#include "wait_scan.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
Result<u64> sample_epoll_timers(sched::SchedulerState& scheduler, u16 instance, u32 generation)
{
    u64 deadline{};
    for (bool wall : {false, true})
    {
        // A due timer updates its shared deadline under ofd_table.
        for (usize i = 0; i < sched::max_timerfd_objects; ++i)
        {
            auto head = scheduler.epoll_timer(instance, generation, wall);
            if (!head.handle)
            {
                break;
            }
            auto now = timerfd_sample(scheduler, head.description);
            if (!now)
            {
                return now.status();
            }
            const auto current = scheduler.timerfd_readiness(head.description, now.value(), head.handle);
            if (!current)
            {
                continue;
            }
            const auto next = current.value().next;
            if (next && (!deadline || next < deadline))
            {
                deadline = next;
            }
            if (next && scheduler.epoll_timer(instance, generation, wall).handle == head.handle)
            {
                break;
            }
        }
    }
    return deadline;
}

constinit PollObjects poll_objects{page_pool, sched::max_user_threads};
WaitTable<PollWaitIndex> poll_waits{};

SyscallOrigins::ChildBinding child_origin_binding(memory::ObjectHandle object, const ChildWait& wait)
{
    return {object, wait.ticket, wait.request, wait.operation};
}

constinit ChildWaitObjects child_wait_objects{page_pool, child_wait_capacity};
WaitTable<PollWaitIndex> child_waits{};

[[maybe_unused]] memory::ObjectHandle poll_object(sched::ProcessId pid, sched::ThreadId tid)
{
    for (const auto& entry : poll_waits)
    {
        if (entry.pid == pid && entry.tid == tid)
        {
            return entry.object;
        }
    }
    return {};
}

u64 poll_syscall_number(const hw::UserFrame& frame, const PollWait& wait)
{
    using Bridge = lu::NativeBridge<lu::configured_native_profile()>;
    using Codec = lu::Codec<lu::configured_native_profile()>;
    const auto call = Bridge::decode_call(frame, 0);
    if (!call)
    {
        return 0;
    }
    auto is = [&](lu::Operation operation)
    {
        const auto number = Codec::syscall_number(operation);
        return number && *number == call.value().number;
    };
    if (wait.epoll)
    {
        using Desktop = lu::DesktopCodec<lu::configured_native_profile()>;
        const auto number = call.value().number;
        using Numbers = lu::LinuxNumbers<lu::configured_native_profile()>;
        return number != lu::unavailable_number
                       && (number == Desktop::epoll_wait || number == Desktop::epoll_pwait
                           || number == Numbers::epoll_pwait2)
                   ? number
                   : 0;
    }
    if (wait.tcp_endpoint.generation)
    {
        using Socketcall = TcpSocketcall<lu::configured_native_profile()>;
        const auto frame_copy = Bridge::snapshot(frame);
        const auto route = Socketcall::route(frame_copy);
        const auto operation = route.call != lu::TcpCall::none
                                   ? route.call
                                   : lu::TcpAcceptCall<lu::configured_native_profile()>::route(frame_copy).operation;
        // x86_64 read needs a nonzero tag because zero means no signal route.
        const u64 tag = call.value().number ? call.value().number : u64{1} << 32;
        return operation == wait.transfer.request.operation ? tag : 0;
    }
    const bool matches = wait.select_sets
                             ? is(lu::Operation::select) || is(lu::Operation::_newselect) || is(lu::Operation::pselect6)
                                   || is(lu::Operation::pselect6_time64)
                             : is(lu::Operation::poll) || is(lu::Operation::ppoll) || is(lu::Operation::ppoll_time64);
    return matches ? call.value().number : 0;
}

namespace
{
void emit_poll_arm(const PollWait& wait)
{
#if defined(OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE) && defined(OK_ENABLE_TEST_POINTS)
    if (!wait.syscall)
    {
        return;
    }
    emit("OK_NATIVE_POLL_ARM pid=");
    emit_number(wait.pid);
    emit(" tid=");
    emit_number(wait.tid);
    emit(" wait=");
    emit_number(wait.ticket.generation);
    emit(" pc=");
    emit_number(wait.resume);
    emit(" syscall=");
    emit_number(wait.syscall);
    emit(wait.select_sets ? " kind=select" : " kind=poll");
    emit(" count=");
    emit_number(wait.count);
    emit(" deadline=");
    emit_number(wait.timeout.deadline());
    emit(" live=");
    emit_number(poll_objects.accounting().live_objects);
    emit("\n");
#else
    static_cast<void>(wait);
#endif
}
} // namespace

static void release_poll_targets(Kernel& kernel, const PollWait& wait)
{
    if (wait.epoll)
    {
        return;
    }
    for (usize i = 0; i < wait.count; ++i)
    {
        if (wait.descriptions[i] != sched::invalid_description)
        {
            if (auto status = kernel.scheduler().release_description(wait.descriptions[i]); !status)
            {
                runtime_failure = status;
            }
        }
    }
}

void cancel_poll(Kernel& kernel, memory::ObjectHandle object, std::string_view reason, i64 result)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    auto found = poll_objects.resolve(object);
    if (!found)
    {
        runtime_failure = found.status();
        return;
    }
    const auto& wait = *found.value();
#if defined(OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE) && defined(OK_ENABLE_TEST_POINTS)
    const auto syscall = wait.syscall;
    const auto pid = wait.pid, tid = wait.tid;
    const auto generation = wait.ticket.generation;
#endif
    const auto* owner_thread = unlink_wait_index(kernel, poll_waits, wait, object);
    if (wait.tcp_endpoint.generation)
    {
        syscall_origins.retire_binding(
            owner_thread,
            SyscallOrigins::TcpBinding{object, wait.ticket, wait.tcp_endpoint}
        );
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (auto* owner = kernel.scheduler().find_thread(wait.pid, wait.tid))
    {
        poll_signal_masks.complete(*owner, object, wait.ticket, false);
    }
#endif
    if (wait.ticket.generation)
    {
        static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
    }
    // Owner unlink (spec 4.3): the channels the poll watched drop its entries.
    if (owner_thread && owner_thread->wait_links.count)
    {
        if (auto* process = kernel.scheduler().find(wait.pid);
            process && !kernel.scheduler().wait_snapshot(*process, *owner_thread).active)
        {
            kernel.scheduler().release_wait_links(*process, *owner_thread);
        }
    }
    release_poll_targets(kernel, wait);
    if (wait.epoll)
    {
        if (auto status = kernel.scheduler().release_description(wait.epoll_description); !status)
        {
            runtime_failure = status;
        }
    }
    if (auto status = poll_objects.destroy(object); !status)
    {
        runtime_failure = status;
    }
    if (auto status = poll_objects.trim_empty_pages(); !status)
    {
        runtime_failure = status;
    }
#if defined(OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE) && defined(OK_ENABLE_TEST_POINTS)
    if (syscall)
    {
        emit("OK_NATIVE_POLL_RETIRE pid=");
        emit_number(pid);
        emit(" tid=");
        emit_number(tid);
        emit(" wait=");
        emit_number(generation);
        emit(" reason=");
        emit(reason);
        emit(" result=");
        if (result < 0)
        {
            emit("-");
            emit_number(static_cast<u64>(-(result + 1)) + 1);
        }
        else
        {
            emit_number(static_cast<u64>(result));
        }
        emit(" live=");
        emit_number(poll_objects.accounting().live_objects);
        emit("\n");
    }
#else
    static_cast<void>(reason);
    static_cast<void>(result);
#endif
}

void cancel_poll(Kernel& kernel, sched::ProcessId pid)
{
    for (const auto& entry : poll_waits)
    {
        if (entry.pid == pid)
        {
            cancel_poll(kernel, entry.object);
        }
    }
}

static bool tcp_installed(const sched::ProcessControlBlock& process, const PollWait& wait)
{
    return process.resources().installed(wait.fds[0].fd, wait.descriptions[0], wait.installation);
}

// Ownership only, like the pipe and PTY prunes: drops a poll whose owner is
// gone or whose wait was replaced. Readiness and timeouts are not evaluated
// here; wakes and deadlines complete a poll and its owner settles it.
void prune_poll_waits(Kernel& kernel)
{
    for (const auto& entry : wait_scan(poll_objects, poll_waits))
    {
        if (!entry.pid)
        {
            continue;
        }
        const auto object = entry.object;
        auto resolved = poll_objects.resolve(object);
        if (!resolved)
        {
            runtime_failure = resolved.status();
            continue;
        }
        const auto& wait = *resolved.value();
        const auto* process = kernel.scheduler().find(wait.pid);
        const auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
        const auto cause =
            process && thread
                ? kernel.scheduler().observe_wait(*process, *thread, wait.ticket, sched::ThreadWaitReason::poll)
                : std::nullopt;
        if (!cause || !thread->native_active)
        {
            cancel_poll(kernel, object);
        }
        else if (
            wait.tcp_endpoint.generation && *cause == sched::WaitCompletion::none && !tcp_installed(*process, wait)
        )
        {
            // A pin keeps the stream alive, but a close need not change its readiness.
            static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
        }
    }
}

namespace
{
constexpr ChildWaitRequest any_exit{.selector = -1, .nohang = true};

// One wait channel a poll links (spec 4.3 poll_channels).
struct PollChannel
{
    sched::ThreadWaitReason reason{};
    u64 key{};
    u32 next{};
};

// Ordinary polls stay inline. A nested scan owns its scratch pages only
// until the channels have been linked or their wake stamps sampled.
class PollChannels final : private NonCopyable
{
    struct Page
    {
        Page* next;
        std::array<PollChannel, (4096 - sizeof(PollChannel)) / sizeof(PollChannel)> entries;
    };

    static_assert(sizeof(Page) <= 4096);

public:
    ~PollChannels()
    {
        while (first_)
        {
            auto* page = first_;
            first_ = page->next;
            if (auto status = page_pool.release_object_run(reinterpret_cast<uptr>(page), 1); !status)
            {
                runtime_failure = status;
            }
        }
    }

    const PollChannel& operator[](usize index) const
    {
        if (index < local_.size())
        {
            return local_[index];
        }
        index -= local_.size();
        auto* page = first_;
        while (index >= page->entries.size())
        {
            index -= page->entries.size();
            page = page->next;
        }
        return page->entries[index];
    }

    Status add(sched::ThreadWaitReason reason, u64 key)
    {
        auto& head = heads_[sched::WaitChannels::bucket_of(static_cast<u8>(reason), key)];
        for (auto at = head; at; at = (*this)[at - 1].next)
        {
            const auto& entry = (*this)[at - 1];
            if (entry.reason == reason && entry.key == key)
            {
                return {};
            }
        }
        if (count_ < local_.size())
        {
            local_[count_] = {reason, key, head};
            head = static_cast<u32>(++count_);
            return {};
        }
        if (!last_ || used_ == last_->entries.size())
        {
            const auto run = page_pool.allocate_object_run(1, 4096, false);
            if (!run)
            {
                return Status::no_memory("poll channel collection exhausted");
            }
            auto* page = ::new (reinterpret_cast<void*>(run.value())) Page{};
            if (last_)
            {
                last_->next = page;
            }
            else
            {
                first_ = page;
            }
            last_ = page;
            used_ = 0;
        }
        last_->entries[used_++] = {reason, key, head};
        head = static_cast<u32>(++count_);
        return {};
    }

    usize size() const
    {
        return count_;
    }

private:
    std::array<u32, sched::wait_hash_buckets> heads_{};
    std::array<PollChannel, 8> local_{};
    Page *first_{}, *last_{};
    usize count_{}, used_{};
};

struct ChannelWalk
{
    Status status{};
    bool unwatched{};
    bool unaudited{}; // A module file is watched (module-files.md).

    struct Instance
    {
        u16 description{};
        u32 generation{}, revision{};
    };

    std::array<Instance, sched::max_epoll_objects> instances{};
    usize instance_count{};

    [[nodiscard]] bool known(u32 generation) const
    {
        for (usize i = 0; i < instance_count; ++i)
        {
            if (instances[i].generation == generation)
            {
                return true;
            }
        }
        return false;
    }

    void remember(u16 description, u32 generation, u32 revision)
    {
        if (known(generation))
        {
            return;
        }
        if (instance_count == instances.size())
        {
            status = Status::overflow("poll instance tracking exhausted");
            return;
        }
        instances[instance_count++] = {description, generation, revision};
    }
};

struct ChannelScan : ChannelWalk
{
    PollChannels channels{};

    void add(sched::ThreadWaitReason reason, u64 key)
    {
        if (status)
        {
            status = channels.add(reason, key);
        }
    }
};

// A repeated channel cannot change the maximum. Sample as we walk.
struct EdgeScan : ChannelWalk
{
    sched::SchedulerState& scheduler;
    std::optional<u32> latest{};

    void add(sched::ThreadWaitReason reason, u64 key)
    {
        const auto wake = scheduler.wake_sequence(reason, key);
        if (!latest || scheduler.wake_follows(wake, *latest))
        {
            latest = wake;
        }
    }
};

// The channels whose wakes cover every readiness source poll_ready consults
// for the watched descriptors: pipe and UNIX stream buffers (read side,
// write side, their peers' closes), a UNIX listener's accept queue, PTY
// endpoints, the console input, UDP sockets and shared transmit credit,
// TCP streams (their wait pass), eventfd
// counters, timerfd settings (plus the timer's next expiration as a
// deadline) and an epoll instance with the channels of what it watches.
// Regular files, memfds and console output are always ready and need none.
// A source without a channel sets `unwatched` and that poll re-evaluates on
// a timer: a TCP stream with no endpoint yet (always ready unless only
// exceptional conditions are selected), a signalfd, or a description kind no
// channel serves.
#ifdef OK_TIMERFD_POLL_MODEL
void (*during_nested_links)(){};
void (*after_epoll_batch)(){};
#endif
void description_channels(
    Kernel& kernel,
    const PollWait& wait,
    u16 id,
    u16 requested,
    std::derived_from<ChannelWalk> auto& scan,
    usize depth,
    sched::EpollTicket ticket = {}
)
{
    using Reason = sched::ThreadWaitReason;
    auto& scheduler = kernel.scheduler();
    if (!scan.status)
    {
        return;
    }
    auto& unwatched = scan.unwatched;
    const auto description = scheduler.poll_source(id, ticket);
    if (!description)
    {
        return;
    }
    // Nested registrations use the epoll mask even under select or MIPS poll.
    const auto write_normal = depth ? 0x100 : wait.write_normal;
    const bool output = (requested & (OK_POLLOUT | write_normal)) != 0;
    const auto read_normal = depth ? 0x40 : wait.read_normal;
    if (description->pid_target)
    {
        // Nonparents receive no child wake. Use the bounded poll rescan.
        unwatched = true;
    }
    else if (description->process_local())
    {
        if (requested & (OK_POLLIN | read_normal))
        {
            const auto job = description->process_job;
            scan.add(job ? Reason::job_empty : Reason::child, job ? job : child_wait_key(any_exit));
        }
    }
    else if (description->module_file)
    {
        // The module wakes the file's channel (native_module_file_wake).
        scan.add(Reason::device_read, module_file_wait_key(description->module_file));
        scan.unaudited = true;
    }
    else if (description->route_socket)
    {
        scan.add(Reason::device_read, sched::route_wait_key(id));
    }
    else if (description->native_tcp_handle)
    {
        const net::ServiceScope net;
        if (const auto key = kernel.native_tcp_waits().poll_channel(description->native_tcp_handle))
        {
            scan.add(Reason::tcp_stream, *key);
        }
        else
        {
            unwatched = true;
        }
    }
    else if (description->native_udp_handle)
    {
        scan.add(Reason::udp_receive, udp_poll_channel(description->native_udp_handle));
        if (output && description->writable)
        {
            scan.add(Reason::udp_receive, udp_credit_channel);
        }
    }
    else if (description->pty_endpoint)
    {
        const auto key = sched::SchedulerState::pty_wait_key(description->pty_endpoint);
        scan.add(Reason::pty_read, key);
        if (output)
        {
            scan.add(Reason::pty_write, key);
        }
    }
    else if (description->native_shared_file)
    {
    }
    else if (description->desktop)
    {
        const auto handle = description->desktop;
        if (handle.kind == sched::DesktopKind::eventfd)
        {
            scan.add(Reason::device_read, sched::eventfd_wait_key(handle));
        }
        else if (handle.kind == sched::DesktopKind::mqueue)
        {
            if (requested & (OK_POLLIN | read_normal))
            {
                scan.add(Reason::device_read, sched::mqueue_wait_key(handle, false));
            }
            if (output)
            {
                scan.add(Reason::device_read, sched::mqueue_wait_key(handle, true));
            }
        }
        else if (handle.kind == sched::DesktopKind::inotify)
        {
            scan.add(Reason::device_read, sched::inotify_wait_key(handle));
        }
        else if (handle.kind == sched::DesktopKind::timerfd)
        {
            scan.add(Reason::device_read, sched::timerfd_wait_key(handle));
        }
        else if (handle.kind == sched::DesktopKind::epoll && scan.known(handle.generation))
        {
            // Its channels are in the set. Duplicates must not multiply the walk per level.
        }
        else if (handle.kind == sched::DesktopKind::epoll && depth < sched::max_epoll_depth)
        {
            scan.add(Reason::device_read, sched::epoll_wait_key(handle));
            sched::EpollCursor cursor{.more = true, .scan_only = true, .generation = handle.generation};
            while (cursor.more && scan.status)
            {
                sched::EpollSnapshot entries{};
                auto listed = scheduler.epoll_registrations(id, entries, &cursor);
                if (!listed)
                {
                    scan.status = listed.status();
                    break;
                }
                scan.remember(id, handle.generation, entries.revision());
#ifdef OK_TIMERFD_POLL_MODEL
                if (depth && during_nested_links)
                {
                    std::exchange(during_nested_links, nullptr)();
                }
#endif
                for (usize i = 0; i < listed.value(); ++i)
                {
                    description_channels(
                        kernel,
                        wait,
                        entries[i].description,
                        static_cast<u16>(entries[i].events & 0x23c7u),
                        scan,
                        depth + 1,
                        entries.ticket(i)
                    );
                }
            }
        }
        else
        {
            unwatched = true; // A signalfd, or nesting past the limit.
        }
    }
    else if (description->unix_endpoint)
    {
        const auto state = scheduler.unix_socket_readiness(id);
        if (state && state.value().incoming != sched::invalid_description)
        {
            scan.add(Reason::pipe_read, state.value().incoming);
            scan.add(Reason::pipe_write, state.value().outgoing);
        }
        else
        {
            scan.add(Reason::pipe_read, sched::SchedulerState::unix_listener_wait_key(id));
        }
    }
    else if (description->pipe != sched::invalid_description)
    {
        if (description->readable)
        {
            scan.add(Reason::pipe_read, description->pipe);
        }
        if (description->writable)
        {
            scan.add(
                Reason::pipe_write,
                description->unix_write_pipe != sched::invalid_description ? description->unix_write_pipe
                                                                           : description->pipe
            );
        }
    }
    else if (description->input_console)
    {
        scan.add(Reason::console_read, wait.console_epoch);
    }
    else if (const auto key = display_node_wait_key(description->display))
    {
        scan.add(Reason::device_read, key);
    }
    else if (description->console || description->node)
    {
    }
    else
    {
        unwatched = true;
    }
}

usize poll_channels(Kernel& kernel, const PollWait& wait, ChannelScan& scan)
{
    if (wait.epoll)
    {
        description_channels(kernel, wait, wait.epoll_description, OK_POLLIN, scan, 0);
        return scan.channels.size();
    }
    for (usize i = 0; i < wait.count; ++i)
    {
        const auto id = wait.descriptions[i];
        if (wait.fds[i].fd < 0 || id == sched::invalid_description)
        {
            continue;
        }
        description_channels(kernel, wait, id, static_cast<u16>(wait.fds[i].events), scan, wait.nesting);
    }
    return scan.channels.size();
}

// EPOLLET: the wake stamp of a registration's target, sampled before its
// readiness check. Bit 63 marks a target whose readiness no channel covers;
// such an entry reports while ready (level), as a stamp cannot follow it.
Result<u64> edge_stamp(Kernel& kernel, const PollWait& wait, usize index)
{
    const auto id = wait.descriptions[index];
    EdgeScan scan{{}, kernel.scheduler()};
    description_channels(
        kernel,
        wait,
        id,
        static_cast<u16>(wait.fds[index].events),
        scan,
        wait.nesting,
        wait.reports[index].ticket
    );
    if (!scan.status)
    {
        return scan.status;
    }
    return scan.unwatched || !scan.latest ? sched::epoll_edge_valid : *scan.latest;
}

// The stamp an earlier edge-triggered registration of the same nested epoll
// instance took in this pass. Its scan channels are the same for each alias.
std::optional<u64> nested_stamp(const PollWait& wait, usize index)
{
    const auto id = wait.descriptions[index];
    for (usize i = 0; i < index; ++i)
    {
        if (wait.descriptions[i] == id && (wait.reports[i].events & 0x80000000u) && wait.fds[i].fd >= 0)
        {
            return wait.reports[i].stamp_now;
        }
    }
    return {};
}

// How soon a poll some of whose sources have no channel re-evaluates.
constexpr u64 poll_retry_ns = 10'000'000;

} // namespace

#ifdef OK_TIMERFD_POLL_MODEL
void (*before_poll_links)(Kernel&){};
#endif

// Arms a poll's wait (spec 4.3 A3): registers it, links every watched
// channel, then checks readiness again. A waker sets its condition before it
// scans its bucket, and the poll linked before it checked: either the check
// sees the condition or the waker sees the entry. Returns the ready count
// of that check (non-zero: the caller completes the poll now and cancels the
// wait), or 0 once the wait is armed with its timeout.
Result<usize> arm_poll(
    Kernel& kernel,
    sched::ThreadControlBlock& thread,
    memory::ObjectHandle object,
    PollWait& wait,
    bool rearm,
    bool resumed = false
)
{
    const SignalHold signal_hold; // Signal state (WP7b).
    auto& scheduler = kernel.scheduler();
    auto registration = scheduler.register_current_wait(sched::ThreadWaitReason::poll, 0);
    if (!registration)
    {
        return registration.status();
    }
    const auto previous = wait.ticket;
    wait.ticket = registration.value();
    if (wait.linux_events && !wait.epoll && !wait.select_sets && !wait.tcp_endpoint.generation)
    {
        wait.continue_generation = scheduler.wait_snapshot(*scheduler.find(wait.pid), thread).continue_generation;
    }
    if (wait.tcp_endpoint.generation && wait.transfer.request.linux)
    {
        const auto* process = scheduler.find(wait.pid);
        const auto origin = syscall_origins.identity(*process, thread);
        const SyscallOrigins::TcpBinding binding{object, wait.ticket, wait.tcp_endpoint};
        const bool bound = rearm && !resumed ? syscall_origins.rearm(
                                                   origin,
                                                   thread.native_frame,
                                                   SyscallOrigins::TcpBinding{object, previous, wait.tcp_endpoint},
                                                   binding
                                               )
                                             : syscall_origins.bind(origin, thread.native_frame, binding);
        if (!bound)
        {
            return Status::fault("TCP wait lost its syscall capture");
        }
    }
#ifdef OK_PRIVATE_POLL_MASK
    if (!rearm && !poll_signal_masks.bind(thread, object, wait.ticket))
    {
        return Status::invalid_argument("poll signal mask is not admitted");
    }
    if (rearm)
    {
        poll_signal_masks.rebind(thread, object, previous, wait.ticket);
    }
#else
    static_cast<void>(thread);
    static_cast<void>(object);
    static_cast<void>(previous);
    static_cast<void>(rearm);
#endif
    {
        ChannelScan scan{};
        const usize count = poll_channels(kernel, wait, scan);
        const auto& channels = scan.channels;
        if (!scan.status)
        {
            if (!wait.epoll || scan.status.code() != StatusCode::no_memory)
            {
                return scan.status;
            }
            scan.unwatched = true;
        }
#ifdef OK_TIMERFD_POLL_MODEL
        if (before_poll_links)
        {
            before_poll_links(kernel);
        }
#endif
        for (usize i = 0; i < count; ++i)
        {
            if (!scheduler.watch_channel(wait.ticket, channels[i].reason, channels[i].key))
            {
                if (!wait.epoll)
                {
                    return Status::no_memory("poll channel storage exhausted");
                }
                scan.unwatched = true;
                break;
            }
        }
        // A control wake before the links can leave a quiet new target unlinked.
        for (usize i = 0; i < scan.instance_count; ++i)
        {
            const auto& instance = scan.instances[i];
            if (instance.revision != scheduler.epoll_revision(instance.description))
            {
                static_cast<void>(scheduler.complete_wait(wait.ticket, sched::WaitCompletion::ready));
                break;
            }
        }
        wait.unwatched = scan.unwatched;
        wait.unaudited = scan.unaudited;
    }
    // Recheck after linking. A ready result needs no timer, and the
    // earliest retry wins a tie with the caller's timeout.
    auto ready = poll_ready(kernel, wait);
    if (!ready || ready.value())
    {
        return ready;
    }
    u64 retry = wait.timer_deadline;
    if (wait.unwatched)
    {
        // An epoll arm short of channel storage also needs bounded rechecks.
        if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus)
        {
            smp::detail::owner_add(smp::evidence_cpus[cpu].poll_retries);
        }
        const auto now = arch::monotonic_nanoseconds();
        if (!now && wait.epoll)
        {
            return now.status();
        }
        if (now)
        {
            const auto next = now.value() > ~u64{0} - poll_retry_ns ? ~u64{0} : now.value() + poll_retry_ns;
            if (!retry || next < retry)
            {
                retry = next;
            }
        }
    }
    if (wait.timeout.armed() && (!retry || wait.timeout.deadline() < retry))
    {
        static_cast<void>(scheduler.arm_wait_deadline(wait.ticket, wait.timeout.deadline()));
    }
    else if (
        retry && !scheduler.arm_wait_deadline(wait.ticket, retry, sched::DeadlineAction::retry) && wait.epoll
        && scheduler.wait_pending(wait.ticket)
    )
    {
        return Status::no_memory("epoll retry unavailable");
    }
    return ready;
}

template <posix::ReadinessPolicy Policy>
Result<posix::DescriptorReadiness> source_readiness(
    Kernel& kernel,
    sched::ProcessId pid,
    u16 id,
    posix::ReadyEvents requested,
    const sched::PollSource* description,
    bool epoll
)
{
    if (!description)
    {
        return posix::DescriptorReadiness{.events = posix::ReadyEvents::invalid};
    }
    if (description->flags & posix::o_PATH)
    {
        return posix::DescriptorReadiness{.events = posix::ReadyEvents::invalid};
    }
    if (description->pid_target)
    {
        using Events = posix::ReadyEvents;
        auto target = kernel.scheduler().pin(description->pid_target);
        if (!target)
        {
            return posix::DescriptorReadiness{.events = (requested & Events::readable) | Events::hangup};
        }
        const sched::TaskGuard task{*target.slot()};
        return posix::DescriptorReadiness{.events = target->departed() ? requested & Events::readable : Events::none};
    }
    if (description->process_local())
    {
        using Events = posix::ReadyEvents;
        const bool ready = (requested & Events::readable) != Events::none
                           && (description->process_job ? !kernel.scheduler().job_status(description->process_job).live
                                                        : child_wait_probe(kernel, pid, any_exit) > 0);
        return posix::DescriptorReadiness{.events = ready ? Events::readable : Events::none};
    }
    if (description->route_socket)
    {
        using Events = posix::ReadyEvents;
        const auto events = static_cast<Events>(description->route_ready);
        return posix::DescriptorReadiness{
            .events = (requested & (Events::writable | events)) | (events & Events::error)
        };
    }
    if (!description->native_tcp_handle && !description->native_udp_handle)
    {
        // Linux sockets and pipes can use the snapshot already taken
        // under ofd_table. Only a pinned node permits a metadata lookup.
        if (epoll || (Policy == posix::ReadinessPolicy::linux && !description->node))
        {
            return kernel.posix().epoll_readiness(id, *description, requested);
        }
        return kernel.posix().poll_description<Policy>(id, requested);
    }
    // Socket state belongs to the network services (net/service_gate.hpp).
    const net::ServiceScope net;
    if (description->native_tcp_handle)
    {
        return net::native_tcp_descriptor_readiness(kernel.native_tcp(), description->native_tcp_handle, requested);
    }
    const auto joined = kernel.native_udp_executor().readiness(kernel.native_udp(), description->native_udp_handle);
    return net::native_udp_descriptor_readiness(joined, description->readable, description->writable, requested);
}

template <posix::ReadinessPolicy Policy>
Result<posix::DescriptorReadiness> retained_description_readiness(
    Kernel& kernel,
    sched::ProcessId pid,
    u16 id,
    posix::ReadyEvents requested
)
{
    const auto source = kernel.scheduler().poll_source(id);
    return source_readiness<Policy>(kernel, pid, id, requested, source ? &*source : nullptr, false);
}

Result<posix::DescriptorReadiness> watched_description_readiness(
    Kernel& kernel,
    sched::ProcessId pid,
    u16 id,
    const sched::PollSource& source,
    posix::ReadyEvents requested
)
{
    if (source.desktop && !(source.flags & posix::o_PATH))
    {
        // No signalfd or epoll instance comes here, so no thread is asked for.
        std::optional<sched::SchedulerState::TimerfdReadiness> timer;
        const auto events = desktop_events(kernel, pid, {}, id, source.desktop, timer);
        return posix::DescriptorReadiness{.events = static_cast<posix::ReadyEvents>(events)};
    }
    u16 events{};
    if (module_file_poll_events(kernel, pid, source.module_file, events)
        || display_poll_events(pid, source.display, static_cast<u16>(requested), events))
    {
        return posix::DescriptorReadiness{.events = static_cast<posix::ReadyEvents>(events)};
    }
    return source_readiness<posix::ReadinessPolicy::linux>(kernel, pid, id, requested, &source, true);
}

namespace
{
Status load_epoll(Kernel& kernel, PollWait& wait, sched::EpollCursor& cursor)
{
    if (!cursor.after)
    {
        auto deadline = sample_epoll_timers(kernel.scheduler(), wait.epoll_description, cursor.generation);
        if (!deadline)
        {
            return deadline.status();
        }
        wait.watch_timer(deadline.value());
    }
    sched::EpollSnapshot entries{};
    auto listed = kernel.scheduler().epoll_registrations(wait.epoll_description, entries, &cursor);
    if (!listed)
    {
        return listed.status();
    }
#ifdef OK_TIMERFD_POLL_MODEL
    if (after_epoll_batch)
    {
        std::exchange(after_epoll_batch, nullptr)();
    }
#endif
    wait.count = listed.value();
    for (usize i = 0; i < wait.count; ++i)
    {
        wait.registration(i, entries[i]);
        wait.reports[i].ticket = entries.ticket(i);
    }
    return {};
}

// Keep the nested scratch frame out of ordinary polls.
[[gnu::noinline]] Result<u16> nested_epoll_events(
    Kernel& kernel,
    PollWait& outer,
    u16 id,
    bool& timer,
    u32 generation = 0
);

// A desktop descriptor's readiness: an epoll instance by its registrations
// (nested_epoll_events), the others by desktop.cpp.
Result<bool> desktop_readiness(
    Kernel& kernel,
    PollWait& wait,
    usize index,
    const sched::PollSource* description,
    u16& events,
    bool& timer
)
{
    const auto id = wait.descriptions[index];
    if (!description->desktop)
    {
        if (description->pipe == sched::invalid_description || description->node || description->unix_endpoint
            || description->unix_write_pipe != sched::invalid_description || description->pty_endpoint
            || description->module_file || (description->flags & posix::o_PATH))
        {
            return false;
        }
        // Plain pipes have no module, display or network poll provider.
        constexpr auto both = posix::ReadyEvents::readable | posix::ReadyEvents::writable;
        auto state = wait.epoll || wait.linux_events
                         ? kernel.posix().epoll_readiness(id, *description, both)
                         : kernel.posix().poll_description<posix::ReadinessPolicy::native>(id, both);
        if (!state)
        {
            return state.status();
        }
        events = static_cast<u16>(state.value().events);
        return true;
    }
    if (description->desktop.kind == sched::DesktopKind::epoll)
    {
        auto& results = *wait.nested;
        const auto generation = description->desktop.generation;
        if (const auto* known = results.find(generation))
        {
            events = known->events;
            timer = known->timer;
        }
        else
        {
            const auto nested = nested_epoll_events(kernel, wait, id, timer, generation);
            if (!nested)
            {
                return nested.status();
            }
            events = nested.value();
            if (results.count < results.entries.size())
            {
                results.entries[results.count++] = {generation, events, timer};
            }
        }
        // The nested check may have accounted a lazy expiry: the revision
        // stands beside the latest wake.
        if (wait.epoll && !(wait.reports[index].stamp_now & sched::epoll_edge_valid))
        {
            const u64 edges = kernel.scheduler().epoll_edges(id);
            wait.reports[index].stamp_now |= (edges & 0x7fffffffu) << 32;
        }
        return true;
    }
    timer = description->desktop.kind == sched::DesktopKind::timerfd;
    return desktop_poll_events(kernel, wait, index, description->desktop, events);
}

Result<usize> poll_batch(Kernel& kernel, PollWait& wait);

Result<usize> epoll_batches(Kernel& kernel, PollWait& wait)
{
    do
    {
        if (auto status = load_epoll(kernel, wait, wait.cursor); !status)
        {
            return status;
        }
        auto ready = poll_batch(kernel, wait);
        if (!ready || ready.value())
        {
            return ready;
        }
    } while (wait.cursor.more);
    wait.count = 0;
    return usize{0};
}
} // namespace

Result<usize> poll_ready(Kernel& kernel, PollWait& wait)
{
    if (!wait.nesting)
    {
        wait.results.count = 0;
        wait.nested = &wait.results;
        wait.timer_deadline = 0;
    }
    if (wait.epoll && !wait.nesting)
    {
        wait.cursor = {.delivery = true};
        return epoll_batches(kernel, wait);
    }
    return poll_batch(kernel, wait);
}

namespace
{
u16 requested_events(u16 mask, const auto& poll)
{
    u16 events = mask & static_cast<u16>(posix::ReadyEvents::read_hangup);
    if (mask & (OK_POLLIN | poll.read_normal))
    {
        events |= OK_POLLIN;
    }
    if (mask & (OK_POLLOUT | poll.write_normal))
    {
        events |= OK_POLLOUT;
    }
    return events;
}

bool write_revents(const hw::AddressSpace& space, uptr record, u16 value, bool big_endian)
{
    const std::array<u8, 2> bytes{
        static_cast<u8>(value >> (big_endian ? 8 : 0)),
        static_cast<u8>(value >> (big_endian ? 0 : 8))
    };
    return uaccess::copy_to_user(space, record + offsetof(ok_pollfd, revents), bytes.data(), bytes.size()).ok();
}

Result<usize> poll_batch(Kernel& kernel, PollWait& wait)
{
    if (wait.tcp_endpoint.generation && wait.transfer.request.operation != lu::TcpCall::connect)
    {
        const net::ServiceScope net;
        const auto* process = kernel.scheduler().find(wait.pid);
        if (!process || !tcp_installed(*process, wait))
        {
            return usize{1};
        }
        const auto ready = kernel.native_tcp().endpoints().readiness(wait.tcp_endpoint);
        if (!ready || ready.value().error)
        {
            return usize{1};
        }
        const auto& io = wait.transfer;
        if (io.accepting())
        {
            return usize{ready.value().accept_count != 0};
        }
        const auto state = kernel.native_tcp().endpoints().state(wait.tcp_endpoint);
        if (!state)
        {
            return usize{1};
        }
        const auto& t = state.value().transport;
        if (t.state == net::tcp::State::closed || t.state == net::tcp::State::time_wait)
        {
            return usize{1};
        }
        if (io.send)
        {
            return usize{t.write_shutdown || ready.value().writable_bytes != 0};
        }
        return usize{t.eof || io.peek_displaced(t.receive_consumed) || t.receive_buffered > (io.peek ? io.done : 0)};
    }
    if (wait.tcp_endpoint.generation)
    {
        const net::ServiceScope net;
        const auto* description = kernel.scheduler().open_description(wait.descriptions[0]);
        if (!description)
        {
            return usize{1};
        }
        // A stale attempt must reach complete_connect to report its own error.
        auto ready = kernel.native_tcp().readiness(description->native_tcp_handle);
        return usize{
            !ready || ready.value().handle != wait.tcp_endpoint || ready.value().terminal
            || ready.value().connect_complete
        };
    }
    usize count = 0;
    if (wait.select_sets)
    {
        wait.ready_sets = {};
    }
    usize timers = 0;
    // Sample channel stamps before checking readiness.
    if (wait.epoll)
    {
        for (usize i = 0; i < wait.count; ++i)
        {
            wait.reports[i].stamp_now = sched::epoll_edge_valid;
            wait.reports[i].timer = false;
            if (wait.reports[i].ticket.scan && (wait.reports[i].events & 0x80000000u) && wait.fds[i].fd >= 0
                && wait.descriptions[i] != sched::invalid_description)
            {
                const auto source = kernel.scheduler().poll_source(wait.descriptions[i], wait.reports[i].ticket);
                if (!source || source->desktop.kind == sched::DesktopKind::timerfd)
                {
                    // A timer's readiness sample also supplies its expiration stamp.
                    continue;
                }
                if (source->desktop.kind == sched::DesktopKind::epoll)
                {
                    if (const auto same = nested_stamp(wait, i))
                    {
                        wait.reports[i].stamp_now = *same;
                        continue;
                    }
                }
                auto stamp = edge_stamp(kernel, wait, i);
                if (!stamp)
                {
                    return stamp.status();
                }
                wait.reports[i].stamp_now = stamp.value();
            }
        }
    }
    wait.ready_source = sched::WakeSource::thread;
    // Readable console input or socket data came from that device's events.
    const auto device_ready = [&](interrupt::EventSource source)
    {
        if (wait.ready_source == sched::WakeSource::thread)
        {
            wait.ready_source = interrupt::event_wake_source(source);
        }
    };
    for (usize i = 0; i < wait.count; ++i)
    {
        auto& entry = wait.fds[i];
        entry.revents = 0;
        if (entry.fd < 0)
        {
            continue;
        }
        if (wait.descriptions[i] == sched::invalid_description)
        {
            entry.revents = OK_POLLNVAL;
        }
        else
        {
            const auto requested = static_cast<u16>(entry.events);
            const auto canonical = requested_events(requested, wait);
            bool timer = false;
            u16 desktop_events{};
#ifdef OK_SERVICE_POINT
            OK_SERVICE_POINT(descriptions);
#endif
            const auto ticket = wait.epoll ? wait.reports[i].ticket : sched::EpollTicket{};
            const auto source = kernel.scheduler().poll_source(wait.descriptions[i], ticket);
            if (!source)
            {
                if (wait.epoll)
                {
                    continue;
                }
                return Status::bad_descriptor("retained poll source lost");
            }
            if (wait.epoll)
            {
                wait.reports[i].timerfd = source->desktop.kind == sched::DesktopKind::timerfd;
            }
            const auto desktop = desktop_readiness(kernel, wait, i, &*source, desktop_events, timer);
            if (!desktop)
            {
                if (wait.epoll && !kernel.scheduler().epoll_current(ticket))
                {
                    continue;
                }
                return desktop.status();
            }
            if (desktop.value())
            {
                u16 result = desktop_events & (OK_POLLERR | OK_POLLHUP);
                if (desktop_events & OK_POLLIN)
                {
                    result |= requested & (OK_POLLIN | wait.read_normal);
                }
                if (desktop_events & OK_POLLOUT)
                {
                    result |= requested & (OK_POLLOUT | wait.write_normal);
                }
                entry.revents = static_cast<i16>(result);
                if (timer && (result & (OK_POLLIN | wait.read_normal)))
                {
                    ++timers;
                    if (wait.epoll)
                    {
                        wait.reports[i].timer = true;
                    }
                }
                if (wait.select_sets)
                {
                    const auto bit = static_cast<usize>(entry.fd);
                    if ((result & (OK_POLLIN | OK_POLLHUP | OK_POLLERR)) && (wait.sets.interests[0].test(bit)))
                    {
                        wait.ready_sets[0].set(bit);
                        ++count;
                    }
                    if ((result & (OK_POLLOUT | OK_POLLERR)) && (wait.sets.interests[1].test(bit)))
                    {
                        wait.ready_sets[1].set(bit);
                        ++count;
                    }
                }
                else
                {
                    count += entry.revents != 0;
                }
                continue;
            }
            if (u16 module_events{}; module_file_poll_events(kernel, wait.pid, source->module_file, module_events))
            {
                // A module file: its module's poll answers (module_files.cpp).
                u16 result = module_events & (OK_POLLERR | OK_POLLHUP);
                if (module_events & OK_POLLIN)
                {
                    result |= requested & (OK_POLLIN | wait.read_normal);
                }
                if (module_events & OK_POLLOUT)
                {
                    result |= requested & (OK_POLLOUT | wait.write_normal);
                }
                entry.revents = static_cast<i16>(result);
                if (wait.select_sets)
                {
                    const auto bit = static_cast<usize>(entry.fd);
                    if ((result & (OK_POLLIN | OK_POLLHUP | OK_POLLERR)) && (wait.sets.interests[0].test(bit)))
                    {
                        wait.ready_sets[0].set(bit);
                        ++count;
                    }
                    if ((result & (OK_POLLOUT | OK_POLLERR)) && (wait.sets.interests[1].test(bit)))
                    {
                        wait.ready_sets[1].set(bit);
                        ++count;
                    }
                }
                else
                {
                    count += entry.revents != 0;
                }
                continue;
            }
            if (u16 device_events{}; display_poll_events(wait.pid, source->display, canonical, device_events))
            {
                // Display, input and seat nodes: seat0 answers (display.cpp).
                if (device_events & OK_POLLIN)
                {
                    device_ready(interrupt::EventSource::input);
                }
                u16 result = device_events & (OK_POLLERR | OK_POLLHUP);
                if (device_events & OK_POLLIN)
                {
                    result |= requested & (OK_POLLIN | wait.read_normal);
                }
                entry.revents = static_cast<i16>(result);
                if (wait.select_sets)
                {
                    const auto bit = static_cast<usize>(entry.fd);
                    if ((result & (OK_POLLIN | OK_POLLHUP | OK_POLLERR)) && (wait.sets.interests[0].test(bit)))
                    {
                        wait.ready_sets[0].set(bit);
                        ++count;
                    }
                    if ((result & OK_POLLERR) && (wait.sets.interests[1].test(bit)))
                    {
                        wait.ready_sets[1].set(bit);
                        ++count;
                    }
                }
                else
                {
                    count += entry.revents != 0;
                }
                continue;
            }
            auto ready = wait.linux_events ? source_readiness<posix::ReadinessPolicy::linux>(
                                                 kernel,
                                                 wait.pid,
                                                 wait.descriptions[i],
                                                 static_cast<posix::ReadyEvents>(canonical),
                                                 &*source,
                                                 wait.epoll
                                             )
                                           : source_readiness<posix::ReadinessPolicy::native>(
                                                 kernel,
                                                 wait.pid,
                                                 wait.descriptions[i],
                                                 static_cast<posix::ReadyEvents>(canonical),
                                                 &*source,
                                                 wait.epoll
                                             );
            if (!ready)
            {
                if (wait.epoll && !kernel.scheduler().epoll_current(ticket))
                {
                    continue;
                }
                return ready.status();
            }
            u16 events = static_cast<u16>(ready.value().events);
            if (ready.value().console_input)
            {
                // Linux n_tty_poll has no job-control check: a background
                // member sees readiness and is gated when it reads.
                if (!wait.console_epoch || !kernel.scheduler().console_authorized(wait.pid, wait.console_epoch))
                {
                    events |= OK_POLLERR | OK_POLLHUP;
                }
                else if ((canonical & OK_POLLIN) && kernel.scheduler().console_readable(wait.pid, wait.console_epoch))
                {
                    events |= OK_POLLIN;
                    device_ready(interrupt::EventSource::console);
                }
            }
            else if (events & OK_POLLIN)
            {
                if (source->native_udp_handle || source->native_tcp_handle)
                {
                    device_ready(interrupt::EventSource::network);
                }
            }
            entry.revents =
                static_cast<i16>(reported_events(events, requested, wait.read_normal, wait.write_normal, wait.epoll));
        }
        if (wait.select_sets)
        {
            const auto events = static_cast<u16>(entry.revents);
            if (events & OK_POLLNVAL)
            {
                return Status::bad_descriptor("select description lost");
            }
            const auto bit = static_cast<usize>(entry.fd);
            // Current providers have no priority source. HUP/ERR never imply
            // exceptional data. Priority support also needs canonical event
            // admission and folding before a future provider can supply it.
            const std::array<bool, 3> ready{
                bool(events & (OK_POLLIN | OK_POLLHUP | OK_POLLERR)),
                bool(events & (OK_POLLOUT | OK_POLLERR)),
                bool(events & 0x2)
            };
            for (usize set = 0; set < ready.size(); ++set)
            {
                if (ready[set] && (wait.sets.interests[set].test(bit)))
                {
                    wait.ready_sets[set].set(bit);
                    ++count;
                }
            }
        }
        else
        {
            count += entry.revents != 0;
        }
    }
    // EPOLLET: a ready entry whose target saw no wake since its last report
    // stays quiet (Linux queues an edge-triggered item only on a wakeup).
    if (wait.epoll)
    {
        for (usize i = 0; i < wait.count; ++i)
        {
            const auto& report = wait.reports[i];
            if (wait.fds[i].revents && !kernel.scheduler().epoll_current(report.ticket))
            {
                // A probe may have crossed a close, DEL or MOD.
                wait.fds[i].revents = 0;
                --count;
                timers -= report.timer;
                continue;
            }
            if (!report.ticket.scan)
            {
                if (!wait.fds[i].revents)
                {
                    kernel.scheduler()
                        .epoll_finish(wait.epoll_description, report.ticket, report.edge, false, false, 0);
                }
                continue;
            }
            const u64 last = report.edge, now = report.stamp_now;
            if (!(wait.reports[i].events & 0x80000000u) || !wait.fds[i].revents || (now & sched::epoll_edge_valid)
                || !(last & sched::epoll_edge_valid))
            {
                continue;
            }
            const bool expiries = report.timerfd;
            const bool woken =
                !expiries && kernel.scheduler().wake_follows(static_cast<u32>(now), static_cast<u32>(last));
            // A timerfd's stamp is its expiration total, any other one a
            // wake serial with a nested instance's revision above it.
            const bool advanced =
                expiries ? last != (sched::epoll_edge_valid | now) : ((last ^ now) & ~sched::epoll_edge_valid) >> 32;
            if (!woken && !advanced)
            {
                wait.fds[i].revents = 0;
                --count;
                timers -= wait.reports[i].timer;
            }
            else if (!woken && !wait.reports[i].timer)
            {
                // No channel of the set moved: an expiry in it is the edge,
                // whatever else in the set is still ready.
                ++timers;
            }
        }
    }
    // A simultaneous channel report still needs the ordinary wake audit.
    if (count && count == timers)
    {
        wait.ready_source = sched::WakeSource::timer;
    }
    return count;
}

// An epoll instance polled as a descriptor (or watched by another instance)
// is readable while one of its registrations would report: its
// registrations are evaluated as an epoll_wait of their own, one level
// deeper (Linux ep_eventpoll_poll). EPOLL_CTL_ADD keeps every chain within
// max_epoll_depth.
Result<u16> nested_epoll_events(Kernel& kernel, PollWait& outer, u16 id, bool& timer, u32 generation)
{
    if (outer.nesting >= sched::max_epoll_depth)
    {
        return 0;
    }
    // Bound the scratch space across all levels, each with eight inline reports.
    static_assert(sizeof(PollWait) * sched::max_epoll_depth <= 15 * 1024);
    PollWait inner{};
    inner.pid = outer.pid;
    inner.tid = outer.tid;
    inner.console_epoch = outer.console_epoch;
    inner.read_normal = 0x40;
    inner.write_normal = 0x100;
    inner.linux_events = true;
    inner.epoll = true;
    inner.epoll_description = id;
    inner.nesting = static_cast<u8>(outer.nesting + 1);
    inner.nested = outer.nested;
    sched::EpollCursor cursor{.more = true, .delivery = true, .generation = generation};
    Result<u16> result{u16{0}};
    while (cursor.more)
    {
        if (auto status = load_epoll(kernel, inner, cursor); !status)
        {
            result = status;
            break;
        }
        auto ready = poll_ready(kernel, inner);
        outer.watch_timer(inner.timer_deadline);
        if (!ready)
        {
            result = ready.status();
            break;
        }
        if (ready.value())
        {
            result = static_cast<u16>(OK_POLLIN);
            timer = inner.ready_source == sched::WakeSource::timer;
            if (!timer)
            {
                break;
            }
        }
    }
    return result;
}

// The kernel lock serializes a wait's readiness pass and report with other
// waiters. Commit each record only after its complete copy reached the caller.
i64 poll_result(Kernel& kernel, const hw::AddressSpace& space, PollWait& wait, usize ready)
{
    if (!wait.epoll)
    {
        return poll_output(space, wait) ? static_cast<i64>(ready) : -14;
    }
    usize written = 0;
    while (ready)
    {
        for (usize i = 0; i < wait.count && written < wait.epoll_capacity; ++i)
        {
            const auto events = epoll_mask(wait.fds[i].revents, wait.reports[i].events);
            if (!events)
            {
                continue;
            }
            // The first record was admitted by poll_batch. User copy may retire later ones.
            if (written && !kernel.scheduler().epoll_current(wait.reports[i].ticket))
            {
                --ready;
                continue;
            }
            const auto record = epoll_record(
                events,
                wait.reports[i].data,
                wait.epoll_data_offset,
                wait.big_endian != (std::endian::native == std::endian::big)
            );
            if (!uaccess::copy_to_user(
                    space,
                    wait.output + written * wait.epoll_record,
                    record.data(),
                    wait.epoll_record
                ))
            {
                if (!written)
                {
                    return -14;
                }
                break;
            }
            ++written;
            const auto& report = wait.reports[i];
            kernel.scheduler().epoll_finish(
                wait.epoll_description,
                report.ticket,
                report.edge,
                true,
                written == wait.epoll_capacity && (ready > 1 || wait.cursor.more),
                report.stamp_now
            );
            --ready;
        }
        if (ready || written == wait.epoll_capacity || !wait.cursor.more)
        {
            break;
        }
        auto batch = epoll_batches(kernel, wait);
        if (!batch)
        {
            return written ? static_cast<i64>(written) : error(batch.status());
        }
        ready = batch.value();
    }
    return static_cast<i64>(written);
}
} // namespace

bool poll_output(const hw::AddressSpace& space, const PollWait& wait)
{
    if (wait.select_sets)
    {
        if (!wait.sets.count)
        {
            return true;
        }
        for (usize set = 0; set < wait.sets.output.size(); ++set)
        {
            if (!wait.sets.output[set])
            {
                continue;
            }
            std::array<u8, SelectMask::bytes> bytes{};
            const usize width = wait.sets.word_bytes;
            const usize words = (wait.sets.count + 8 * width - 1) / (8 * width);
            for (usize i = 0; i < words * width; ++i)
            {
                const usize byte = wait.big_endian ? width - 1 - i % width : i % width;
                bytes[i] = wait.ready_sets[set].byte(i / width * width + byte);
            }
            if (!uaccess::copy_to_user(space, wait.sets.output[set], bytes.data(), words * width))
            {
                return false;
            }
        }
        return true;
    }
#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_POLL_OUTPUT_MODEL))
    // One resident page can receive every revents without rewriting the
    // caller's interests. A miss leaves the recovering copy path intact.
    if (wait.count > 1 && wait.count <= 16
        && wait.count * sizeof(ok_pollfd) <= hw::page_size - wait.output % hw::page_size)
    {
        std::array<u16, 16> results;
        for (usize i = 0; i < wait.count; ++i)
        {
            const auto value = static_cast<u16>(wait.fds[i].revents);
            results[i] = wait.big_endian ? std::byteswap(value) : value;
        }
        if (hw::write_poll_results(space, wait.output, {results.data(), wait.count}))
        {
            return true;
        }
    }
#endif
    if (!wait.linux_events && !uaccess::user_range(space, wait.output, wait.count * sizeof(ok_pollfd), true))
    {
        return false;
    }
    for (usize i = 0; i < wait.count; ++i)
    {
        const auto value = static_cast<u16>(wait.fds[i].revents);
        if (!write_revents(space, wait.output + i * sizeof(ok_pollfd), value, wait.big_endian))
        {
            return false;
        }
    }
    return true;
}

memory::ObjectHandle child_wait_object(sched::ProcessId pid, sched::ThreadId tid)
{
    for (const auto& entry : child_waits)
    {
        if (entry.pid == pid && entry.tid == tid)
        {
            return entry.object;
        }
    }
    return {};
}

namespace
{
bool child_wait_output_valid(const sched::ProcessControlBlock& process, const ChildWaitRequest& request)
{
    return !request.output
               ? true
               : uaccess::user_range(process.resources().native_space, request.output, request.siginfo ? 128 : 4, true);
}
} // namespace

i64 child_wait_probe(Kernel& kernel, sched::ProcessId pid, const ChildWaitRequest& request, ChildWaitReport* report)
{
    const auto* parent = kernel.scheduler().find(pid);
    if (!parent)
    {
        return -3;
    }
    if (!child_wait_output_valid(*parent, request))
    {
        return -14;
    }
    bool eligible = false;
    for (auto id : parent->children())
    {
        if (!request.group && request.selector != -1 && id != static_cast<u32>(request.selector))
        {
            continue;
        }
        const auto* child = kernel.scheduler().find(id);
        if (!child || child->parent_pid() != pid)
        {
            continue;
        }
        // A group selector compares the child's group now, not at call time.
        if (request.group && child->process_group_id() != request.group)
        {
            continue;
        }
        const bool dead = child->departed();
        // Linux wait_task_zombie: without WEXITED a zombie is skipped and
        // leaves ECHILD in place; it can never become reportable.
        if (dead && !request.exited)
        {
            continue;
        }
        eligible = true;
        const auto& job = child->job_control();
        ChildWaitReport kind{};
        if (dead)
        {
            kind = ChildWaitReport::exited;
        }
        else if (request.stopped && job.stopped && job.stop_report)
        {
            kind = ChildWaitReport::stopped;
        }
        else if (request.continued && job.continue_report)
        {
            kind = ChildWaitReport::continued;
        }
        else
        {
            continue;
        }
        if (report)
        {
            *report = kind;
        }
        return static_cast<i64>(id);
    }
    return !eligible ? -10 : request.nohang ? 0 : -11;
}

namespace
{
void emit_child_wait(const ChildWait& wait, std::string_view outcome, i64 result = -11)
{
#ifdef OK_ENABLE_TEST_POINTS
    emit("OK_NATIVE_CHILD_WAIT pid=");
    emit_number(wait.pid);
    emit(" tid=");
    emit_number(wait.tid);
    emit(" request=");
    emit_number(wait.request);
    emit(" wait=");
    emit_number(wait.ticket.generation);
    emit(" selector=");
    emit_number(static_cast<u32>(wait.operation.selector));
    emit(" output=");
    emit_number(wait.operation.output);
    emit(wait.operation.siginfo ? " format=siginfo" : " format=status");
    emit(" outcome=");
    emit(outcome);
    emit(" result=");
    if (result < 0)
    {
        emit("-");
        emit_number(u64{0} - static_cast<u64>(result));
    }
    else
    {
        emit_number(static_cast<u64>(result));
    }
    emit(" live=");
    emit_number(child_wait_objects.accounting().live_objects);
    emit("\n");
#else
    static_cast<void>(wait);
    static_cast<void>(outcome);
    static_cast<void>(result);
#endif
}
} // namespace

void cancel_child_wait(Kernel& kernel, memory::ObjectHandle object, std::string_view outcome, i64 result)
{
    auto resolved = child_wait_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return;
    }
    const auto wait = *resolved.value();
    const auto* owner = unlink_wait_index(kernel, child_waits, wait, object);
    syscall_origins.retire_binding(owner, child_origin_binding(object, wait));
    // A stale object's retirement cannot cancel a newer wait on this thread.
    if (wait.ticket.generation)
    {
        static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
    }
    if (auto status = child_wait_objects.destroy(object); !status)
    {
        runtime_failure = status;
    }
    if (auto status = child_wait_objects.trim_empty_pages(); !status)
    {
        runtime_failure = status;
    }
    if (wait.ticket.generation)
    {
        emit_child_wait(wait, outcome, result);
    }
}

void cancel_child_wait(Kernel& kernel, sched::ProcessId pid)
{
    for (const auto& entry : child_waits)
    {
        if (entry.pid == pid)
        {
            cancel_child_wait(kernel, entry.object);
        }
    }
}

void prune_child_waits(Kernel& kernel)
{
    for (const auto& entry : wait_scan(child_wait_objects, child_waits))
    {
        if (!entry.pid)
        {
            continue;
        }
        const auto object = entry.object;
        const auto resolved = child_wait_objects.resolve(object);
        if (!resolved)
        {
            runtime_failure = resolved.status();
            continue;
        }
        const auto& wait = *resolved.value();
        const auto* process = kernel.scheduler().find(wait.pid);
        const auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
        const auto cause = process && thread ? kernel.scheduler().observe_wait(
                                                   *process,
                                                   *thread,
                                                   wait.ticket,
                                                   sched::ThreadWaitReason::child,
                                                   child_wait_key(wait.operation)
                                               )
                                             : std::nullopt;
        if (!cause || !thread->native_active || !thread->syscall_pending)
        {
            cancel_child_wait(kernel, object);
            continue;
        }
        if (*cause == sched::WaitCompletion::none && child_wait_probe(kernel, wait.pid, wait.operation) != -11)
        {
            static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
        }
    }
}

namespace
{
// A stop, continue or termination signal in the waiting parent's numbering.
u32 child_wait_signal(const sched::ProcessControlBlock& child, const sched::ProcessControlBlock* parent, u32 signal)
{
    if (!parent)
    {
        return signal;
    }
    const auto translated = job::translate(
        private_job_numbering(child.resources().personality),
        private_job_numbering(parent->resources().personality),
        signal
    );
    return translated ? translated : signal;
}

i64 complete_child_wait(
    Kernel& kernel,
    sched::ProcessId pid,
    const ChildWaitRequest& request,
    i64 ready,
    ChildWaitReport report
)
{
    if (ready < 0)
    {
        return ready;
    }
    sched::CpuUsage usage{};
    std::array<u8, 128> bytes{};
    auto field = [&](usize offset, u32 value)
    {
        for (usize i = 0; i < 4; ++i)
        {
            bytes[offset + i] = static_cast<u8>(value >> (8 * (request.big_endian ? 3 - i : i)));
        }
    };
    if (ready > 0)
    {
        const auto* child = kernel.scheduler().find(static_cast<sched::ProcessId>(ready));
        if (!child || child->parent_pid() != pid)
        {
            return -10;
        }
        const auto* waiter = kernel.scheduler().find(pid);
        if (request.usage)
        {
            usage = kernel.scheduler().cpu_usage(*child, 0);
            usage += kernel.scheduler().cpu_usage(*child, -1);
        }
        const u32 uid = child->credentials().uid;
        // CLD_EXITED 1, CLD_KILLED 2, CLD_DUMPED 3, CLD_STOPPED 5, CLD_CONTINUED 6.
        u32 status{}, code{}, value{};
        if (report == ChildWaitReport::exited)
        {
            status = child->wait_status();
            const u32 signal = child_wait_signal(*child, waiter, status & 0x7fU);
            if (status & 0x7fU)
            {
                status = (status & ~0x7fU) | signal;
            }
            code = (status & 0x7fU) ? ((status & 0x80U) ? 3U : 2U) : 1U;
            value = (status & 0x7fU) ? signal : ((status >> 8) & 0xffU);
        }
        else if (report == ChildWaitReport::stopped)
        {
            value = child_wait_signal(*child, waiter, child->job_control().stop_signal);
            status = (value << 8) | 0x7fU;
            code = 5;
        }
        else
        {
            value = waiter ? private_job_numbering(waiter->resources().personality).cont : 18U;
            status = 0xffffU;
            code = 6;
        }
        if (request.siginfo)
        {
            // The union after the three codes has the word's alignment.
            const usize payload = request.word_bytes == 8 ? 16 : 12;
            field(0, request.child_signal);
            field(request.siginfo_code, code);
            field(payload, static_cast<u32>(ready));
            field(payload + 4, uid);
            field(payload + 8, value);
        }
        else
        {
            field(0, status);
        }
        // WNOWAIT leaves the report in place.
        if (!request.nowait && report != ChildWaitReport::exited)
        {
            kernel.scheduler().consume_job_report(
                static_cast<sched::ProcessId>(ready),
                report == ChildWaitReport::stopped
            );
        }
        else if (!request.nowait)
        {
            // Reaping compacts canonical process storage. Re-find the parent for
            // output; a checked copy failure is reported even after consumption.
            auto reaped = kernel.scheduler().wait_process(pid, static_cast<sched::ProcessId>(ready));
            if (!reaped)
            {
                return error(reaped.status());
            }
        }
    }
    const auto* parent = kernel.scheduler().find(pid);
    if (!parent)
    {
        return -3;
    }
    if (request.output && (request.siginfo || ready))
    {
        if (!uaccess::copy_to_user(
                parent->resources().native_space,
                request.output,
                bytes.data(),
                request.siginfo ? 128 : 4
            ))
        {
            return -14;
        }
    }
    if (ready && request.usage)
    {
        if (request.word_bytes != 4 && request.word_bytes != 8)
        {
            return -22;
        }
        abi::linux_user::UsageRecord record{{}, request.word_bytes, request.big_endian};
        record.usage(usage);
        if (!uaccess::copy_to_user(
                parent->resources().native_space,
                request.usage,
                record.bytes.data(),
                18 * record.width
            ))
        {
            return -14;
        }
    }
    return request.siginfo ? 0 : ready;
}
} // namespace

i64 resume_child_wait(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete)
{
    auto resolved = child_wait_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
    if (!thread || thread->wait_registration.ticket() != wait.ticket || thread->wait_registration.active()
        || thread->wait_registration.completion() != sched::WaitCompletion::ready)
    {
        cancel_child_wait(kernel, object);
        return -125;
    }
    ChildWaitReport report{};
    const auto ready = child_wait_probe(kernel, wait.pid, wait.operation, &report);
    if (ready == -11)
    {
        // A different waiter may have reaped the wake's child while another
        // eligible child remains. Re-arm the same copied request exactly once.
        const auto before = child_origin_binding(object, wait);
        auto registration =
            kernel.scheduler().register_current_wait(sched::ThreadWaitReason::child, child_wait_key(wait.operation));
        if (!registration)
        {
            const auto result = error(registration.status());
            cancel_child_wait(kernel, object);
            return result;
        }
        wait.ticket = registration.value();
        const auto origin = syscall_origins.identity(process, *thread);
        if (origin.capture
            && !syscall_origins.rearm(origin, thread->native_frame, before, child_origin_binding(object, wait)))
        {
            syscall_origins.revoke(*thread);
        }
        emit_child_wait(wait, "rearm");
        complete = false;
        return -11;
    }
    const auto pid = wait.pid;
    const auto request = wait.operation;
    cancel_child_wait(kernel, object, "complete", ready);
    return complete_child_wait(kernel, pid, request, ready, report);
}

namespace
{
i64 start_child_wait(Kernel& kernel, sched::ProcessId pid, const ChildWaitRequest& request, bool& complete)
{
    auto* process = kernel.scheduler().find(pid);
    auto* thread = kernel.scheduler().current_thread();
    if (!process || !thread || thread->owner != pid || thread->state != sched::ProcessState::running)
    {
        return -22;
    }
    if (const auto previous = thread_wait_object(child_waits, *thread); previous.pool)
    {
        return resume_child_wait(kernel, *process, previous, complete);
    }
    ChildWaitReport report{};
    const auto ready = child_wait_probe(kernel, pid, request, &report);
    if (ready != -11)
    {
        return complete_child_wait(kernel, pid, request, ready, report);
    }
    if (request.nonblock)
    {
        return -11;
    }
    PollWaitIndex* slot = lease_wait_slot(child_waits, *thread);
    if (!slot)
    {
        return -12;
    }
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return error(status);
    }
#endif
    const auto allocated = child_wait_objects.create();
    if (!allocated)
    {
        return error(allocated.status());
    }
    const auto object = allocated.value();
    auto resolved = child_wait_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    wait.pid = pid;
    wait.tid = thread->tid;
    wait.operation = request;
    const auto ticket =
        kernel.scheduler().register_current_wait(sched::ThreadWaitReason::child, child_wait_key(request));
    if (!ticket)
    {
        cancel_child_wait(kernel, object);
        return error(ticket.status());
    }
    wait.ticket = ticket.value();
    wait.request = wait.ticket.generation;
    *slot = {pid, wait.tid, object};
    child_waits.mark(slot->index, true);
    const auto origin = syscall_origins.identity(*process, *thread);
    if (syscall_origins.live(origin)
        && !syscall_origins.bind(origin, thread->native_frame, child_origin_binding(object, wait)))
    {
        syscall_origins.revoke(*thread);
    }
    emit_child_wait(wait, "arm");
    complete = false;
    return -11;
}
} // namespace
} // namespace runtime_detail

bool finish_poll_timeout(const hw::AddressSpace& space, const PollTimeoutOutput& output, u64 now, bool resident)
{
    if (!output.address || (output.field_bytes != 4 && output.field_bytes != 8))
    {
        return true;
    }
    constexpr i64 second = 1000000000;
    i64 seconds = output.end.seconds - static_cast<i64>(now / second);
    i64 nanos = output.end.nanoseconds - static_cast<i64>(now % second);
    if (nanos < 0)
    {
        --seconds;
        nanos += second;
    }
    if (seconds < 0)
    {
        seconds = nanos = 0;
    }
    std::array<u8, 16> bytes{};
    for (usize field = 0; field < 2; ++field)
    {
        const u64 value =
            static_cast<u64>(field ? (output.format == PollTimeoutFormat::timeval ? nanos / 1000 : nanos) : seconds);
        for (usize i = 0; i < output.field_bytes; ++i)
        {
            bytes[field * output.field_bytes + i] =
                static_cast<u8>(value >> (8 * (output.big_endian ? output.field_bytes - 1 - i : i)));
        }
    }
    // Linux poll_select_finish ignores timeout copyout failure when there is no
    // signal restart. It must never replace the descriptor operation's result.
    const usize size = output.field_bytes * 2;
    return (resident ? hw::copy_to_user(space, output.address, bytes.data(), size)
                     : uaccess::copy_to_user(space, output.address, bytes.data(), size))
        .ok();
}

i64 begin_poll_signal_mask(Kernel& kernel, sched::ProcessId pid, sched::SignalMask requested)
{
    const SignalHold signal_hold; // Signal state (WP7b).
#ifdef OK_PRIVATE_POLL_MASK
    auto* process = kernel.scheduler().find(pid);
    auto* thread = kernel.scheduler().current_thread();
    if (!process || !thread || thread->owner != pid || kernel.scheduler().current_pid() != pid
        || thread->state != sched::ProcessState::running || !thread->native_active
        || process->resources().personality != Personality::linux || !validate_entry_stack(entry_stacks, *thread))
    {
        return -22;
    }
    if (signal_waits.find(*thread))
    {
        return -22;
    }
    return poll_signal_masks.begin(*thread, requested) ? 0 : -22;
#else
    static_cast<void>(kernel);
    static_cast<void>(pid);
    static_cast<void>(requested);
    return -38;
#endif
}

void finish_poll_signal_mask(Kernel& kernel, sched::ProcessId pid, bool complete)
{
    const SignalHold signal_hold; // Signal state (WP7b).
#ifdef OK_PRIVATE_POLL_MASK
    auto* thread = kernel.scheduler().current_thread();
    if (complete && thread && thread->owner == pid)
    {
        poll_signal_masks.restore(*thread);
    }
#else
    static_cast<void>(kernel);
    static_cast<void>(pid);
    static_cast<void>(complete);
#endif
}

static void prepare_epoll(PollWait& wait, const EpollOutput& layout)
{
    wait.epoll = true;
    wait.epoll_description = layout.epoll;
    wait.epoll_capacity = layout.capacity;
    wait.epoll_record = layout.record_bytes;
    wait.epoll_data_offset = layout.data_offset;
}

static i64 begin_readiness_wait(
    Kernel& kernel,
    sched::ProcessId pid,
    const PollRequest& request,
    bool& complete,
    const SelectSets* sets = nullptr,
    net::tcp::Handle connect = {},
    const TcpTransfer* transfer = nullptr,
    const TcpOriginalDescription* original = nullptr,
    sched::PinnedDescription* instance = nullptr
)
{
    auto* process = kernel.scheduler().find(pid);
    auto* current = kernel.scheduler().current_thread();
    if (!process || !current || current->owner != pid || current->state != sched::ProcessState::running
        || kernel.scheduler().current_pid() != pid)
    {
        return -22;
    }
    auto& space = process->resources().native_space;
    auto finish = [&](i64 result)
    {
        if (request.timeout_output.address)
        {
            if (auto now = arch::monotonic_nanoseconds(); now)
            {
                finish_poll_timeout(space, request.timeout_output, now.value());
            }
        }
        return result;
    };
    if (request.size() > sched::max_process_fds)
    {
        return finish(-22);
    }
    if (request.epoll.epoll != sched::invalid_description
        && (request.size() || !request.epoll.capacity || request.epoll.record_bytes > 16
            || request.epoll.data_offset + 8u > request.epoll.record_bytes))
    {
        return finish(-22);
    }
    if (thread_wait_entry(poll_waits, *current))
    {
        return finish(-22);
    }
    // An epoll set can acquire a locked target while it is watched.
    const bool check_targets = !original && smp::in_kernel_free();
    if (check_targets && request.epoll.epoll != sched::invalid_description && smp::request_locked_retry())
    {
        return 0;
    }
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return finish(error(status));
    }
#endif
    // Probe with local buffers. Only a park needs a published owner's storage.
    PollWait probe;
    auto* wait = &probe;
    memory::ObjectHandle object{};
    wait->pid = pid;
    wait->tid = current->tid;
    wait->console_epoch = process->console_epoch();
    wait->output = request.output;

    wait->timeout_output = request.timeout_output;
    wait->big_endian = request.big_endian;
    wait->read_normal = request.read_normal;
    wait->write_normal = request.write_normal;
    wait->linux_events = request.linux_events;

    wait->tcp_endpoint = connect;
    if (connect.generation)
    {
        if (transfer)
        {
            ::new (&wait->transfer) TcpTransfer(*transfer);
        }
        else
        {
            ::new (&wait->transfer)
                TcpTransfer{{lu::TcpCall::connect, process->resources().personality == Personality::linux}};
        }
    }
    if (sets)
    {
        wait->select(*sets);
    }
    auto done = [&](i64 result)
    {
        if (object.pool)
        {
            cancel_poll(kernel, object);
        }
        else
        {
            release_poll_targets(kernel, *wait);
            if (wait->epoll)
            {
                if (auto status = kernel.scheduler().release_description(wait->epoll_description); !status)
                {
                    runtime_failure = status;
                }
            }
        }
        return finish(result);
    };
    if (request.epoll.epoll != sched::invalid_description)
    {
        if (instance && instance->id() == request.epoll.epoll)
        {
            // Transfer the fd lookup's pin to the probe or parked owner.
            static_cast<void>(instance->take_reference());
        }
        else if (const auto status = kernel.scheduler().retain_description(request.epoll.epoll); !status)
        {
            return done(error(status));
        }
        prepare_epoll(*wait, request.epoll);
    }
    if (!wait->reserve(request.size()))
    {
        return done(-12);
    }
    for (usize i = 0; i < request.size(); ++i)
    {
        wait->fds[i] = request.at(i);
        if (!sets && !connect.generation && wait->fds[i].fd < 0)
        {
            wait->descriptions[i] = sched::invalid_description;
            ++wait->count;
            continue;
        }
        auto pin = kernel.scheduler().pin_descriptor(
            process->resources(),
            wait->fds[i].fd,
            true,
            {},
            connect.generation ? &wait->installation : nullptr
        );
        if (const auto* open = pin.get();
            check_targets && open
            && (open->pid_target || open->process_local() || open->console || open->input_console
                || open->desktop.kind == sched::DesktopKind::epoll
                || (open->node && open->node->display_node().kind != fs::DisplayNodeKind::none))
            && smp::request_locked_retry())
        {
            release_poll_targets(kernel, *wait);
            return 0;
        }
        if (sets && !pin)
        {
            return done(-9);
        }
        // A close and reinstall may have preserved both the fd and the stream.
        if (original && (!pin || !original->matches(pid, wait->fds[i].fd)))
        {
            return done(-9);
        }
        wait->descriptions[i] = pin.take_reference();
        ++wait->count;
    }
    // A data or accept attempt already tested the stream under the same gate.
    auto ready = transfer ? Result<usize>{usize{0}} : poll_ready(kernel, *wait);
    if (!ready)
    {
        return done(error(ready.status()));
    }
    auto output = [&](usize count)
    {
        if (transfer)
        {
            return transfer->done ? static_cast<i64>(transfer->done) : i64{-11};
        }
        if (connect.generation)
        {
            return TcpImmediateRuntime::complete_connect(
                kernel,
                *wait,
                count != 0,
                process->resources().personality == Personality::linux
            );
        }
        return poll_result(kernel, space, *wait, count);
    };
    if (ready.value() || request.immediate)
    {
        return done(output(ready.value()));
    }
    if (request.timed)
    {
        auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return done(error(now.status()));
        }
        auto timeout = request.timeout;
        if (connect.generation && !request.absolute)
        {
            const u64 remaining = ~u64{0} - now.value();
            const i64 seconds = remaining / 1000000000, nanos = remaining % 1000000000;
            if (timeout.seconds > seconds || (timeout.seconds == seconds && timeout.nanoseconds > nanos))
            {
                timeout = {seconds, nanos};
            }
        }
        auto armed = wait->timeout.arm(now.value(), timeout.seconds, timeout.nanoseconds, request.absolute);
        if (!armed)
        {
            return done(error(armed.status()));
        }
        if (wait->timeout.complete(now.value(), armed.value()))
        {
            return done(output(0));
        }
    }
    auto* entry = lease_wait_slot(poll_waits, *current);
    if (!entry)
    {
        return done(-12);
    }
    auto allocated = poll_objects.create(std::move(probe));
    if (!allocated)
    {
        return done(error(allocated.status()));
    }
    auto resolved = poll_objects.resolve(allocated.value());
    if (!resolved)
    {
        runtime_failure = resolved.status();
        static_cast<void>(poll_objects.destroy(allocated.value()));
        return done(error(resolved.status()));
    }
    object = allocated.value();
    wait = resolved.value();
    wait->nested = &wait->results;
    auto armed = arm_poll(kernel, *current, object, *wait, false);
    if (!armed)
    {
        return done(armed.status().code() == StatusCode::invalid_argument ? -22 : error(armed.status()));
    }
    // Ready between the first check and the links: complete now.
    if (armed.value() && transfer)
    {
        static_cast<void>(kernel.scheduler().complete_wait(wait->ticket, sched::WaitCompletion::ready));
    }
    else if (armed.value())
    {
        return done(output(armed.value()));
    }
    if (process->resources().personality == Personality::linux && (wait->select_sets || wait->linux_events))
    {
        wait->syscall = poll_syscall_number(current->native_frame, *wait);
        wait->resume = current->native_frame.pc;
    }
    // Published only once armed, as the pipe, PTY and child waits are: since
    // WP7a a free poll arms without the kernel lock while housekeeping's
    // prune_poll_waits runs under it on another CPU, and a published entry
    // whose ticket is not yet the thread's looks replaced to the prune, which
    // would cancel the poll under its arm (freeing the object and dropping the
    // channel link the arm just made: a lost wake).
    *entry = {pid, current->tid, object};
    poll_waits.mark(entry->index, true);
    emit_poll_arm(*wait);
    complete = false;
    return 0;
}

Status runtime_detail::begin_tcp_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    i32 fd,
    const TcpOriginalDescription& original,
    net::tcp::Handle endpoint,
    u64 timeout,
    const TcpTransfer* transfer
)
{
    const ok_pollfd entry{fd, static_cast<i16>(!transfer ? 0 : transfer->send ? OK_POLLOUT : OK_POLLIN), 0};
    PollRequest request{};
    request.descriptors = {&entry, 1};
    request.linux_events = true;
    request.timed = timeout != 0;
    request.timeout = {static_cast<i64>(timeout / 1000000), static_cast<i64>((timeout % 1000000) * 1000)};
    bool complete = true;
    const auto result =
        begin_readiness_wait(kernel, process.pid(), request, complete, nullptr, endpoint, transfer, &original);
    if (!complete)
    {
        return {};
    }
    // Admission can fail before there is a poll object to retire the capture.
    syscall_origins.revoke(thread);
    thread.syscall_pending = false;
    const auto value = transfer && transfer->done ? static_cast<i64>(transfer->done) : result;
    return process.resources().personality == Personality::linux
               ? set_linux_udp_result(process, thread.native_frame, value)
               : set_result(process, thread.native_frame, result);
}

i64 begin_child_wait(Kernel& kernel, sched::ProcessId pid, const ChildWaitRequest& request, bool& complete)
{
    return start_child_wait(kernel, pid, request, complete);
}

i64 runtime_detail::begin_epoll(
    Kernel& kernel,
    sched::ProcessId pid,
    const PollRequest& request,
    bool& complete,
    sched::PinnedDescription& pin
)
{
    return begin_readiness_wait(kernel, pid, request, complete, nullptr, {}, nullptr, nullptr, &pin);
}

i64 begin_poll(Kernel& kernel, sched::ProcessId pid, const PollRequest& request, bool& complete)
{
    return begin_readiness_wait(kernel, pid, request, complete);
}

i64 begin_select(Kernel& kernel, sched::ProcessId pid, const SelectRequest& request, bool& complete)
{
    auto* process = kernel.scheduler().find(pid);
    if (!process || process->record_count() == 0 || kernel.scheduler().current_pid() != pid
        || request.sets.count > sched::max_process_fds
        || (request.sets.word_bytes != 4 && request.sets.word_bytes != 8))
    {
        return -22;
    }
    for (const auto& mask : request.sets.interests)
    {
        if (!mask.valid(request.sets.count))
        {
            return -22;
        }
    }
    auto finish = [&](i64 result)
    {
        if (request.readiness.timeout_output.address)
        {
            if (auto now = arch::monotonic_nanoseconds(); now)
            {
                finish_poll_timeout(process->resources().native_space, request.readiness.timeout_output, now.value());
            }
        }
        return result;
    };
    sched::FileBuffer<ok_pollfd, sched::descriptor_ceiling, 16> descriptors;
    usize count = 0;
    const auto& sets = request.sets.interests;
    for (usize fd = 0; fd < request.sets.count; ++fd)
    {
        if (!sets[0].test(fd) && !sets[1].test(fd) && !sets[2].test(fd))
        {
            continue;
        }
        if (!descriptors.ensure(kernel.scheduler().file_pages(), count + 1))
        {
            return finish(-12);
        }
        descriptors[count++] = {
            static_cast<i32>(fd),
            static_cast<i16>((sets[0].test(fd) ? OK_POLLIN : 0) | (sets[1].test(fd) ? OK_POLLOUT : 0)),
            0
        };
    }
    auto readiness = request.readiness;
    readiness.input = &descriptors;
    readiness.input_count = count;
    readiness.linux_events = true;
    readiness.read_normal = readiness.write_normal = 0;
    return begin_readiness_wait(kernel, pid, readiness, complete, &request.sets);
}

inline namespace runtime_detail
{
namespace
{
// resume_poll (spec 4.4): the owner re-runs poll_ready after its wait
// completed. Readiness or the timeout produces the result; otherwise the
// readiness that woke it was consumed by a peer meanwhile and the poll
// re-arms (Linux do_poll), which is a documented change from completing on
// the wake. A wait cancelled or interrupted some other way drops the object
// and the call is dispatched again, as before.
std::optional<i64> resume_poll(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    memory::ObjectHandle object,
    bool& complete
)
{
    auto resolved = poll_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    const auto completion = thread.wait_registration.completion();
    if (wait.pid != process.pid() || wait.tid != thread.tid || thread.wait_registration.active()
        || thread.wait_registration.ticket() != wait.ticket)
    {
        cancel_poll(kernel, object);
        return std::nullopt;
    }
    auto& space = process.resources().native_space;
    const auto now = arch::monotonic_nanoseconds();
    const bool interrupted = completion != sched::WaitCompletion::ready && completion != sched::WaitCompletion::timeout;
    if (wait.tcp_endpoint.generation)
    {
        const SignalHold signals;
        const net::ServiceScope net{net::ServiceScope::Access::update};
        auto finish = [&](i64 result) -> std::optional<i64>
        {
            if (result < 0 && wait.transfer.done)
            {
                result = static_cast<i64>(wait.transfer.done);
            }
            if (wait.transfer.request.linux)
            {
                // A resumed copy publishes under its original guard. Timeouts,
                // connect and cancellations have no active copy guard.
                if (thread.syscall_pending)
                {
                    thread.syscall_pending = false;
                    if (auto status = set_linux_udp_result(process, thread.native_frame, result); !status)
                    {
                        runtime_failure = status;
                    }
                }
                complete = false;
            }
            cancel_poll(kernel, object, "socket", result);
            return result;
        };
        if (interrupted)
        {
            return finish(-4);
        }
        if (!now)
        {
            return finish(error(now.status()));
        }
        if (!tcp_installed(process, wait))
        {
            return finish(-9);
        }
        const auto ready = poll_ready(kernel, wait);
        if (!ready)
        {
            return finish(error(ready.status()));
        }
        const bool expired = wait.timeout.armed() && now.value() >= wait.timeout.deadline();
        const bool connect = wait.transfer.request.operation == lu::TcpCall::connect;
        bool resumed = false;
        if (connect && (ready.value() || expired))
        {
            return finish(
                TcpImmediateRuntime::complete_connect(kernel, wait, ready.value(), wait.transfer.request.linux)
            );
        }
        if (!connect && ready.value())
        {
            auto result = tcp_immediate_runtime.resume_transfer(kernel, process, thread, object, wait);
            if (result)
            {
                return finish(*result);
            }
            resumed = true;
        }
        if (expired)
        {
            return finish(-11);
        }
        // The gate covers the attempt and link. A competing accept may have
        // taken the only child before this thread ran, so rearm the loser.
        auto armed = arm_poll(kernel, thread, object, wait, true, resumed);
        if (!armed)
        {
            return finish(error(armed.status()));
        }
        if (armed.value())
        {
            static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready));
        }
        complete = false;
        return 0;
    }
    if (interrupted || !now)
    {
        cancel_poll(kernel, object);
        if (interrupted)
        {
            return std::nullopt;
        }
        return error(now.status());
    }
    const bool expired = wait.timeout.armed() && now.value() >= wait.timeout.deadline();
    if (expired)
    {
        display_poll_timeout(kernel, now.value());
    }
    auto ready = poll_ready(kernel, wait);
    if (ready && ready.value() == 0 && !expired)
    {
        ready = arm_poll(kernel, thread, object, wait, true);
        if (ready && !ready.value())
        {
            complete = false;
            return 0;
        }
    }
    const i64 result = ready ? poll_result(kernel, space, wait, ready.value()) : error(ready.status());
    finish_poll_timeout(space, wait.timeout_output, now.value());
    cancel_poll(kernel, object, !ready ? "error" : ready.value() ? "ready" : "timeout", result);
    return result;
}

// Deadline sleep (spec 4.4): a timed-out wait returns 0. Any other end of
// the wait (a cancel) drops the deadline and dispatches the call again.
std::optional<i64> resume_sleep(sched::ThreadControlBlock& thread)
{
    const bool timed_out = thread.wait_registration.completion() == sched::WaitCompletion::timeout;
    thread.native_deadline.cancel();
    if (!timed_out)
    {
        return std::nullopt;
    }
    return 0;
}
} // namespace

std::optional<i64> resume_owned_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
)
{
    if (thread.wait_registration.active())
    {
        return std::nullopt;
    }
    if (const auto object = thread_wait_object(poll_waits, thread); object.pool)
    {
        return resume_poll(kernel, process, thread, object, complete);
    }
    if (const auto object = thread_wait_object(futex_waits, thread); object.pool)
    {
        return resume_futex(kernel, process, thread, object);
    }
    if (thread.native_deadline.armed())
    {
        return resume_sleep(thread);
    }
    if (free_hotplug_result(thread))
    {
        return cpu_control_resume(thread);
    }
    return std::nullopt;
}

bool free_owned_wait(const sched::ThreadControlBlock& thread)
{
    return !thread.wait_registration.active()
           && (thread_wait_object(futex_waits, thread).pool || thread.native_deadline.armed()
               || free_hotplug_result(thread));
}

// A cpuN/online write whose request the CPU 0 service finished (WP7b): its
// result waits in the writer's own record, consumed once by ticket.
bool free_hotplug_result(const sched::ThreadControlBlock& thread)
{
    return thread.syscall_pending && thread.entry_stack.pool && smp::hotplug::finished(thread.entry_stack.slot);
}

std::optional<i64> resume_free_wait(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread
)
{
    if (thread.wait_registration.active())
    {
        return std::nullopt;
    }
    if (const auto object = thread_wait_object(futex_waits, thread); object.pool)
    {
        return resume_futex(kernel, process, thread, object);
    }
    if (thread.native_deadline.armed())
    {
        return resume_sleep(thread);
    }
    if (free_hotplug_result(thread))
    {
        return cpu_control_resume(thread);
    }
    return std::nullopt;
}

namespace
{
// Whether some producer still owes a wake to a channel of `wait` (spec
// 4.10): a pipe, UNIX, PTY or console producer marked the channel under the
// condition's lock and has not returned from wake_waiters yet; a UDP or TCP
// slot moved and the network pass has not visited it yet (its change flag,
// read under the network service gate like the readiness itself).
bool poll_wake_owed(Kernel& kernel, const PollWait& wait)
{
    using Reason = sched::ThreadWaitReason;
    ChannelScan scan{};
    const usize count = poll_channels(kernel, wait, scan);
    if (!scan.status)
    {
        return true; // An incomplete audit cannot establish a missed wake.
    }
    const auto& channels = scan.channels;
    auto& scheduler = kernel.scheduler();
    sched::OwedWakes::reader_fence();
    for (usize i = 0; i < count; ++i)
    {
        const auto& channel = channels[i];
        if (channel.reason == Reason::udp_receive)
        {
            const net::ServiceScope net;
            if (kernel.native_udp().changed_slot(static_cast<usize>(channel.key))
                || udp_executor_wake_owed(kernel, channel.key == udp_credit_channel))
            {
                return true;
            }
        }
        else if (channel.reason == Reason::tcp_stream)
        {
            const net::ServiceScope net;
            if (kernel.native_tcp_waits().wake_owed(channel.key))
            {
                return true;
            }
        }
        else if (scheduler.wake_owed(channel.reason, channel.key))
        {
            return true;
        }
    }
    return false;
}
} // namespace

void audit_probed_poll(Kernel& kernel, sched::ThreadRef chosen)
{
    auto* thread = kernel.scheduler().current_thread();
    const auto* process = kernel.scheduler().find(chosen.pid);
    if (!thread || !process)
    {
        return;
    }
    const auto observed = kernel.scheduler().wait_snapshot(*process, *thread);
    if (observed.tid != chosen.tid || observed.state != sched::ProcessState::blocked
        || observed.reason != sched::ThreadWaitReason::poll || !observed.active)
    {
        return;
    }
    const auto object = thread_wait_object(poll_waits, *thread);
    if (!object.pool)
    {
        return;
    }
    auto resolved = poll_objects.resolve(object);
    if (!resolved
        || observed.observe(resolved.value()->ticket, sched::ThreadWaitReason::poll, 0) != sched::WaitCompletion::none)
    {
        return;
    }
    auto& wait = *resolved.value();
    // A source with no channel entry is re-evaluated by its retry timer, not
    // woken: readiness there is no missing wake.
    if (wait.unwatched)
    {
        return;
    }
    // Module code owes no wake marks: its commit is invisible to the audit.
    if (wait.unaudited)
    {
        return;
    }
    const auto ready = poll_ready(kernel, wait);
    // An incomplete probe says nothing about the owner's live links.
    if (!ready || !ready.value())
    {
        return;
    }
    // Readiness can cross a timerfd retry after housekeeping sampled the heap.
    if (wait.ready_source == sched::WakeSource::timer)
    {
        const auto end = kernel.scheduler().deadline_of(wait.ticket.index);
        if (const auto now = arch::monotonic_nanoseconds(); now && end <= now.value())
        {
            static_cast<void>(
                kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready, sched::WakeSource::timer)
            );
            return;
        }
    }
    // Exact (spec 4.10). A producer marks the channel (or its change flag
    // stands) from before its commit is visible until its wake_waiters
    // returned. While some producer owes a channel of this wait its wake, the
    // verdict waits: the wait stays parked like an unready one, and either
    // that wake completes it or a later probe, after the mark settled, finds
    // it still pending and counts it. With no wake owed, readiness that the
    // read above saw came from a producer whose wake already returned without
    // completing this wait: a lost wake, counted when this completion is the
    // one that ends the wait (a wake that beat it is no loss).
    if (poll_wake_owed(kernel, wait))
    {
        return;
    }
    if (kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready, wait.ready_source))
    {
        smp::count_check(smp::KernelCheck::poll_audit_ready, "poll audit: readiness without a wake");
    }
}
} // namespace runtime_detail
} // namespace ok::user::native
