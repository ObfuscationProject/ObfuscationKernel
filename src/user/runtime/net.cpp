// Native and Linux UDP receive owners, TCP immediate operations and UDP socket calls.
#include "batch.hpp"
#include "ok/net/socket_io.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
static_assert(std::is_nothrow_copy_constructible_v<NativeUdpReceiveWait>);
static_assert(std::is_nothrow_destructible_v<NativeUdpReceiveWait>);
constinit NativeUdpReceiveObjects native_udp_receive_objects{page_pool, native_udp_receive_capacity};
WaitTable<PollWaitIndex> native_udp_receive_waits{};

namespace
{
// Receive waiters of each UDP socket (native and Linux), woken by
// notify_udp_receives when the socket's readiness moved. A full queue switches
// to re-evaluating every waiter on every pass, the behaviour before queues.
constexpr usize udp_queue_capacity = 16;

// Entries can outlive a registration. Only the scheduler tests liveness.
struct UdpReceiveQueue
{
    std::array<sched::WaitTicket, udp_queue_capacity> tickets{};

    template <class Visit>
    void notify(sched::SchedulerState& scheduler, Visit&& visit)
    {
        for (auto& ticket : tickets)
        {
            if (ticket.generation && (!scheduler.wait_pending(ticket) || visit(ticket)))
            {
                ticket = {};
            }
        }
    }

    Status enlist(sched::SchedulerState& scheduler, sched::WaitTicket ticket)
    {
        for (const auto& queued : tickets)
        {
            if (queued == ticket)
            {
                return Status::already_exists("UDP wait already queued");
            }
        }
        notify(scheduler, [](sched::WaitTicket) { return false; });
        for (auto& slot : tickets)
        {
            if (!slot.generation)
            {
                slot = ticket;
                return {};
            }
        }
        return Status::overflow("UDP receive queue full");
    }
};

std::array<UdpReceiveQueue, net::NativeUdpService::socket_capacity> udp_receive_queues{};
// Count reservations too, across allocation callbacks.
usize native_receivers{}, linux_receivers{};
bool udp_receive_rescan{};
u64 udp_credit_seen{};
bool udp_executor_failed_seen{};
UdpWaitCounters udp_wait_counters{};

UdpReceiveQueue& udp_receive_queue(u32 endpoint)
{
    const u32 index = endpoint & 0xffu;
    return udp_receive_queues[index && index <= udp_receive_queues.size() ? index - 1 : 0];
}
} // namespace

namespace
{
void enlist_udp_receive(Kernel& kernel, sched::WaitTicket ticket, u32 endpoint)
{
    if (!kernel.scheduler().wait_pending(ticket))
    {
        return;
    }
    const auto status = udp_receive_queue(endpoint).enlist(kernel.scheduler(), ticket);
    if (status)
    {
        ++udp_wait_counters.queued;
    }
    else if (status.code() != StatusCode::already_exists)
    {
        udp_receive_rescan = true;
        ++udp_wait_counters.unqueued;
    }
}
} // namespace

using LinuxUdpReceiveAdmissionToken = LinuxUdpReceiveAdmission<lu::configured_native_profile()>;
using LinuxUdpReceiveTransferCoordinator = LinuxUdpReceiveCoordinator<lu::configured_native_profile()>;
static_assert(!std::is_copy_constructible_v<LinuxUdpReceiveWait>);
static_assert(std::is_nothrow_move_constructible_v<LinuxUdpReceiveWait>);
static_assert(std::is_nothrow_destructible_v<LinuxUdpReceiveWait>);

namespace
{
constexpr usize linux_udp_receive_capacity = LinuxUdpReceiveStore::limit;
} // namespace

using LinuxUdpReceiveLayout = LinuxUdpReceiveStore::Layout;
using LinuxUdpReceiveObjects = LinuxUdpReceiveStore::Objects;
constinit LinuxUdpReceiveStore linux_udp_receive_store{syscall_origins, page_pool};

namespace
{

Status native_udp_receive_invariant(Status status)
{
    if (runtime_failure)
    {
        runtime_failure = status;
    }
    started = false;
    return status;
}
} // namespace

memory::ObjectHandle native_udp_receive_object(const sched::ThreadControlBlock& thread)
{
    const net::ServiceScope net_service;
    return native_receivers ? thread_wait_object(native_udp_receive_waits, thread) : memory::ObjectHandle{};
}

memory::ObjectHandle native_udp_receive_object(sched::ProcessId pid, sched::ThreadId tid)
{
    const net::ServiceScope net_service;
    if (!native_receivers)
    {
        return {};
    }
    for (const auto& entry : native_udp_receive_waits)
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
PollWaitIndex* native_udp_receive_member(memory::ObjectHandle object)
{
    for (auto& entry : native_udp_receive_waits)
    {
        if (entry.pid && entry.object == object)
        {
            return &entry;
        }
    }
    return nullptr;
}

void retire_native_udp_receive(Kernel& kernel, memory::ObjectHandle object)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    if (!object.pool)
    {
        return;
    }
    if (object.pool != &native_udp_receive_objects)
    {
        static_cast<void>(native_udp_receive_invariant(Status::fault("foreign UDP receive object")));
        return;
    }
    auto* member = native_udp_receive_member(object);
    if (!member)
    {
        return; // Exact membership was already taken; never resolve a reused slot.
    }
    auto resolved = native_udp_receive_objects.resolve(object);
    if (!resolved)
    {
        static_cast<void>(native_udp_receive_invariant(resolved.status()));
        return;
    }
    auto& owned = *resolved.value();
    if (owned.pid != member->pid || owned.tid != member->tid || owned.phase == NativeUdpOwnerPhase::taken)
    {
        static_cast<void>(native_udp_receive_invariant(Status::fault("UDP receive membership changed")));
        return;
    }
    const NativeUdpReceiveWait detached = owned;
    owned.phase = NativeUdpOwnerPhase::taken;
    owned.ticket = {};
    owned.retained_description = sched::invalid_description;
    owned.origin_binding.reset();
    native_udp_receive_waits.mark(member->index, false);
    *member = {};
    --native_receivers;
    // All release edges are consumed locally before any fallible/callback boundary.
    if (detached.origin_binding)
    {
        syscall_origins.retire_native_udp(detached.capture, *detached.origin_binding);
    }
    if (detached.ticket.generation)
    {
        static_cast<void>(kernel.scheduler().complete_wait(detached.ticket, sched::WaitCompletion::cancelled));
    }
    Status failure{};
    if (auto status = native_udp_receive_objects.destroy(object); !status)
    {
        failure = status;
    }
    if (auto status = native_udp_receive_objects.trim_empty_pages(); !status && failure)
    {
        failure = status;
    }
    if (detached.retained_description != sched::invalid_description)
    {
        if (auto status = kernel.scheduler().release_description(detached.retained_description); !status && failure)
        {
            failure = status;
        }
    }
    if (!failure)
    {
        static_cast<void>(native_udp_receive_invariant(failure));
    }
}
} // namespace

void retire_native_udp_receives(Kernel& kernel, sched::ProcessId pid, std::optional<sched::ThreadId> tid)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    for (const auto& entry : native_udp_receive_waits)
    {
        if (entry.pid == pid && (!tid || entry.tid == *tid))
        {
            retire_native_udp_receive(kernel, entry.object);
        }
    }
}

Status prepare_native_udp_receives_for_exec(sched::ProcessId pid)
{
    // The membership checks of retire_native_udp_receive, made while exec can
    // still be refused; a breach stops the runtime there as it does here.
    for (const auto& entry : native_udp_receive_waits)
    {
        if (entry.pid != pid || !entry.object.pool)
        {
            continue;
        }
        if (entry.object.pool != &native_udp_receive_objects)
        {
            return native_udp_receive_invariant(Status::fault("foreign UDP receive object"));
        }
        auto resolved = native_udp_receive_objects.resolve(entry.object);
        if (!resolved)
        {
            return native_udp_receive_invariant(resolved.status());
        }
        const auto& owned = *resolved.value();
        if (owned.pid != entry.pid || owned.tid != entry.tid || owned.phase == NativeUdpOwnerPhase::taken)
        {
            return native_udp_receive_invariant(Status::fault("UDP receive membership changed"));
        }
    }
    return Status::success();
}

Status retire_native_udp_receives_for_exec(Kernel& kernel, sched::ProcessId pid)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    // Called after scheduler commit while every old entry lease remains escrowed.
    retire_native_udp_receives(kernel, pid);
    return runtime_failure;
}

namespace
{
// A stale handle keeps the IPv4 record size; its peek fails first.
bool native_udp_ipv6(Kernel& kernel, u32 endpoint)
{
    const auto family = kernel.native_udp().family(endpoint);
    return family && family.value() == net::Family::ipv6;
}

usize native_udp_name_size(Kernel& kernel, u32 endpoint)
{
    return native_udp_ipv6(kernel, endpoint) ? sizeof(ok_sockaddr_in6) : sizeof(ok_sockaddr_in);
}

Result<usize> copy_native_udp_datagram(
    Kernel& kernel,
    const hw::AddressSpace& space,
    u32 endpoint,
    const SyscallOrigins::NativeUdpReceiveRequest& operation,
    bool* local = nullptr
)
{
    const usize name_size = operation.source_address ? native_udp_name_size(kernel, endpoint) : 0;
    if (operation.flags || (!!operation.source_address != !!operation.source_length)
        || (operation.source_address ? operation.source_capacity < name_size : operation.source_capacity != 0))
    {
        return Status::invalid_argument("invalid copied native UDP receive request");
    }
    const auto received = kernel.native_udp().receive_front(endpoint);
    if (!received)
    {
        if (received.status().code() == StatusCode::would_block)
        {
            if (auto status = kernel.native_udp_executor().status(); !status)
            {
                return status;
            }
        }
        return received.status();
    }
    const usize copied =
        operation.count < received.value().payload.size() ? operation.count : received.value().payload.size();
    // Preflight every effective destination before publishing any output.
    if ((copied && !uaccess::user_range(space, operation.output, copied, true))
        || (operation.source_address
            && (!uaccess::user_range(space, operation.source_address, name_size, true)
                || !uaccess::user_range(space, operation.source_length, sizeof(u32), true))))
    {
        return Status::fault("native UDP receive output is not writable");
    }
    if (copied && !uaccess::copy_to_user(space, operation.output, received.value().payload.data(), copied))
    {
        return Status::fault("native UDP payload publication failed");
    }
    if (operation.source_address && received.value().source.v6())
    {
        ok_sockaddr_in6 source{};
        source.family = OK_AF_INET6;
        source.port_be[0] = static_cast<u8>(received.value().source_port >> 8);
        source.port_be[1] = static_cast<u8>(received.value().source_port);
        for (usize at = 0; at < 16; ++at)
        {
            source.address[at] = received.value().source[at];
        }
        source.scope_id = net::wire::link_local(received.value().source.ipv6()) ? 1u : 0u;
        constexpr u32 actual = sizeof(source);
        if (!uaccess::copy_to_user(space, operation.source_address, &source, sizeof(source))
            || !uaccess::copy_to_user(space, operation.source_length, &actual, sizeof(actual)))
        {
            return Status::fault("native UDP source publication failed");
        }
    }
    else if (operation.source_address)
    {
        ok_sockaddr_in source{};
        source.family = OK_AF_INET;
        source.port_be[0] = static_cast<u8>(received.value().source_port >> 8);
        source.port_be[1] = static_cast<u8>(received.value().source_port);
        for (usize at = 0; at < 4; ++at)
        {
            source.address[at] = received.value().source[at];
        }
        constexpr u32 actual = sizeof(source);
        if (!uaccess::copy_to_user(space, operation.source_address, &source, sizeof(source))
            || !uaccess::copy_to_user(space, operation.source_length, &actual, sizeof(actual)))
        {
            return Status::fault("native UDP source publication failed");
        }
    }
    if (auto status = kernel.native_udp().consume(endpoint); !status)
    {
        return status;
    }
    if (local)
    {
        *local = received.value().destination.loopback();
    }
    return copied;
}

SyscallOrigins::NativeUdpReceiveBinding native_udp_receive_binding(
    memory::ObjectHandle object,
    const NativeUdpReceiveWait& wait
)
{
    return {object, wait.ticket, wait.request, wait.retained_description, wait.endpoint, wait.operation};
}

// A receive wait made ready by a queued datagram is credited to the link.
sched::WakeSource udp_wake_source(const Result<net::NativeUdpReceiveReadiness>& ready)
{
    return ready && ready.value().receive.readable() ? interrupt::event_wake_source(interrupt::EventSource::network)
                                                     : sched::WakeSource::thread;
}

Status native_udp_receive_post_arm(Kernel& kernel, const NativeUdpReceiveWait& wait)
{
    const auto ready = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    if (!ready || !ready.value().may_receive_wait(wait.observed_receive))
    {
        if (!kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready, udp_wake_source(ready)))
        {
            return native_udp_receive_invariant(Status::fault("UDP receive post-arm ticket changed"));
        }
        return {};
    }
    enlist_udp_receive(kernel, wait.ticket, wait.endpoint);
    return {};
}

// Completes a native receive wait whose condition no longer allows waiting.
Result<bool> evaluate_native_udp_receive(Kernel& kernel, const NativeUdpReceiveWait& wait)
{
    ++udp_wait_counters.evaluated;
    const auto ready = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    const auto* description = kernel.scheduler().open_description(wait.retained_description);
    if (ready && description && !(description->flags & posix::o_NONBLOCK)
        && ready.value().may_receive_wait(wait.observed_receive))
    {
        return false;
    }
    if (!kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::ready, udp_wake_source(ready)))
    {
        return native_udp_receive_invariant(Status::fault("UDP receive scan lost its exact ticket"));
    }
    return true;
}

i64 begin_native_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    sched::PinnedDescription& pin,
    const SyscallOrigins::NativeUdpReceiveRequest& operation,
    bool& complete,
    bool& local
)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    const auto* description = pin.get();
    if (!description || !description->readable || !description->native_udp_handle)
    {
        return -9;
    }
    const u32 endpoint = description->native_udp_handle;
    const auto immediate =
        copy_native_udp_datagram(kernel, process.resources().native_space, endpoint, operation, &local);
    if (immediate || immediate.status().code() != StatusCode::would_block || (description->flags & posix::o_NONBLOCK))
    {
        return immediate ? static_cast<i64>(immediate.value()) : error(immediate.status());
    }
    if (native_udp_receive_object(thread).pool)
    {
        return error(native_udp_receive_invariant(Status::fault("duplicate UDP receive owner")));
    }
    const auto captured = syscall_origins.native_udp_capture(process, thread);
    if (!captured)
    {
        return error(captured.status());
    }
    PollWaitIndex* slot = lease_wait_slot(native_udp_receive_waits, thread);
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
    *slot = {process.pid(), thread.tid, {}};
    ++native_receivers;
    const auto created =
        native_udp_receive_objects.create(process.pid(), thread.tid, captured.value(), operation, endpoint);
    if (!created)
    {
        *slot = {};
        --native_receivers;
        return error(created.status());
    }
    const auto object = created.value();
    slot->object = object; // Staged ownership is discoverable before any fallible step.
    native_udp_receive_waits.mark(slot->index, true);
    auto resolved = native_udp_receive_objects.resolve(object);
    if (!resolved)
    {
        return error(native_udp_receive_invariant(resolved.status()));
    }
    auto& wait = *resolved.value();
    auto fail = [&](Status status)
    {
        retire_native_udp_receive(kernel, object);
        return error(status);
    };
    const auto snapshot = kernel.native_udp_executor().readiness(kernel.native_udp(), endpoint);
    if (!snapshot)
    {
        return fail(snapshot.status());
    }
    wait.observed_receive = snapshot.value().receive.sequence;
    wait.observed_executor = snapshot.value().executor.readiness_sequence;
    if (!snapshot.value().may_receive_wait(wait.observed_receive))
    {
        retire_native_udp_receive(kernel, object);
        if (!runtime_failure)
        {
            return error(runtime_failure);
        }
        const auto received =
            copy_native_udp_datagram(kernel, process.resources().native_space, endpoint, operation, &local);
        return received ? static_cast<i64>(received.value()) : error(received.status());
    }
    wait.retained_description = pin.take_reference();
    const auto registration = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::udp_receive, endpoint);
    if (!registration)
    {
        return fail(registration.status());
    }
    wait.ticket = registration.value();
    wait.request = wait.ticket.generation;
    const auto binding = native_udp_receive_binding(object, wait);
    if (auto status = syscall_origins.bind_native_udp(wait.capture, thread.native_frame, binding); !status)
    {
        return fail(status);
    }
    wait.origin_binding = binding;
    wait.phase = NativeUdpOwnerPhase::published;
    if (auto status = native_udp_receive_post_arm(kernel, wait); !status)
    {
        return fail(status);
    }
    complete = false;
    return -11;
}
} // namespace

i64 resume_native_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    memory::ObjectHandle object,
    bool& complete
)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service{net::ServiceScope::Access::update};
    auto* member = native_udp_receive_member(object);
    auto resolved = member ? native_udp_receive_objects.resolve(object)
                           : Result<NativeUdpReceiveWait*>{Status::fault("UDP receive resume lost membership")};
    if (!resolved)
    {
        return error(native_udp_receive_invariant(resolved.status()));
    }
    auto& wait = *resolved.value();
    auto finish_result = [&](i64 result)
    {
        retire_native_udp_receive(kernel, object);
        return result;
    };
    auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
    if (process.pid() != wait.pid || member->pid != wait.pid || member->tid != wait.tid
        || wait.phase != NativeUdpOwnerPhase::published || !wait.origin_binding || !thread
        || kernel.scheduler().current_thread() != thread || thread->wait_registration.ticket() != wait.ticket
        || thread->wait_registration.active())
    {
        return finish_result(-125);
    }
    using State = SyscallOrigins::NativeUdpWaitState;
    const auto cause = thread->wait_registration.completion();
    const auto state = cause == sched::WaitCompletion::ready         ? std::optional<State>{State::ready}
                       : cause == sched::WaitCompletion::cancelled   ? std::optional<State>{State::cancelled}
                       : cause == sched::WaitCompletion::interrupted ? std::optional<State>{State::interrupted}
                                                                     : std::nullopt;
    if (!state
        || !syscall_origins.validate_native_udp(wait.capture, thread->native_frame, *wait.origin_binding, *state))
    {
        return finish_result(-125);
    }
    if (*state == State::cancelled)
    {
        return finish_result(-125);
    }
    if (*state == State::interrupted)
    {
        return finish_result(-4);
    }
    const auto received =
        copy_native_udp_datagram(kernel, process.resources().native_space, wait.endpoint, wait.operation);
    const auto* description = kernel.scheduler().open_description(wait.retained_description);
    if (received || received.status().code() != StatusCode::would_block || !description
        || (description->flags & posix::o_NONBLOCK))
    {
        return finish_result(received ? static_cast<i64>(received.value()) : error(received.status()));
    }
    const auto snapshot = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    if (!snapshot)
    {
        return finish_result(error(snapshot.status()));
    }
    wait.observed_receive = snapshot.value().receive.sequence;
    wait.observed_executor = snapshot.value().executor.readiness_sequence;
    if (!snapshot.value().may_receive_wait(wait.observed_receive))
    {
        return finish_result(-5);
    }
    const auto registration =
        kernel.scheduler().register_current_wait(sched::ThreadWaitReason::udp_receive, wait.endpoint);
    if (!registration)
    {
        return finish_result(error(registration.status()));
    }
    wait.ticket = registration.value(); // Teardown owns the new ticket even if origin rearm fails.
    auto after = *wait.origin_binding;
    after.ticket = wait.ticket;
    if (auto status = syscall_origins.rearm_native_udp(wait.capture, thread->native_frame, *wait.origin_binding, after);
        !status)
    {
        return finish_result(error(status));
    }
    wait.origin_binding = after;
    if (auto status = native_udp_receive_post_arm(kernel, wait); !status)
    {
        return finish_result(error(status));
    }
    complete = false;
    return -11;
}

Status scan_native_udp_receives(Kernel& kernel)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    // Waiters of sockets whose readiness moved are woken first; the scan then
    // keeps ownership, capture and descriptor checks.
    if (auto status = notify_udp_receives(kernel); !status)
    {
        return status;
    }
    if (!native_receivers)
    {
        return {};
    }
    for (const auto& entry : native_udp_receive_waits)
    {
        if (!entry.pid)
        {
            continue;
        }
        const auto object = entry.object;
        auto resolved = native_udp_receive_objects.resolve(object);
        if (!resolved)
        {
            return native_udp_receive_invariant(resolved.status());
        }
        auto& wait = *resolved.value();
        if (wait.pid != entry.pid || wait.tid != entry.tid || wait.phase != NativeUdpOwnerPhase::published
            || !wait.origin_binding)
        {
            return native_udp_receive_invariant(Status::fault("UDP receive scan found an unfinished owner"));
        }
        const auto* process = kernel.scheduler().find(wait.pid);
        const auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
        const auto snapshot = process && thread ? kernel.scheduler().wait_snapshot(*process, *thread)
                                                : sched::SchedulerState::WaitSnapshot{};
        if (!snapshot.live() || !thread->native_active || !thread->syscall_pending || snapshot.ticket != wait.ticket)
        {
            retire_native_udp_receive(kernel, object);
            if (!runtime_failure)
            {
                return runtime_failure;
            }
            continue;
        }
        using State = SyscallOrigins::NativeUdpWaitState;
        if (!snapshot.active)
        {
            const auto cause = snapshot.completion;
            const auto state = cause == sched::WaitCompletion::ready         ? std::optional<State>{State::ready}
                               : cause == sched::WaitCompletion::cancelled   ? std::optional<State>{State::cancelled}
                               : cause == sched::WaitCompletion::interrupted ? std::optional<State>{State::interrupted}
                                                                             : std::nullopt;
            if (!state
                || !syscall_origins
                        .validate_native_udp(wait.capture, thread->native_frame, *wait.origin_binding, *state))
            {
                retire_native_udp_receive(kernel, object);
                return native_udp_receive_invariant(Status::fault("UDP receive completed capture changed"));
            }
        }
        else if (!syscall_origins
                      .validate_native_udp(wait.capture, thread->native_frame, *wait.origin_binding, State::pending))
        {
            retire_native_udp_receive(kernel, object);
            return native_udp_receive_invariant(Status::fault("UDP receive pending capture changed"));
        }
        else
        {
            // Readiness is the queue's business (notify_udp_receives); a pass
            // still notices a description that became nonblocking or closed.
            const auto* description = kernel.scheduler().open_description(wait.retained_description);
            if (udp_receive_rescan || !description || (description->flags & posix::o_NONBLOCK))
            {
                if (auto evaluated = evaluate_native_udp_receive(kernel, wait); !evaluated)
                {
                    retire_native_udp_receive(kernel, object);
                    return evaluated.status();
                }
            }
        }
        if (!runtime_failure)
        {
            return runtime_failure;
        }
    }
    return {};
}

namespace
{
// One operation scratch per CPU on the profiles that run several (spec
// 4.13); its busy_ guard stays an assertion against same-CPU re-entry.
#if defined(OK_ARCH_SMP_START)
smp::PerCpu<linux_udp::OperationScratch> linux_udp_operation_scratch;

linux_udp::OperationScratch& linux_udp_operations()
{
    return linux_udp_operation_scratch.get(smp::current_cpu());
}
#else
linux_udp::OperationScratch linux_udp_operation_scratch;

linux_udp::OperationScratch& linux_udp_operations()
{
    return linux_udp_operation_scratch;
}
#endif
} // namespace

i64 dispatch_batch(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& complete
)
{
    return batch_messages<lu::configured_native_profile()>(kernel, process, thread, linux_udp_operations(), complete);
}

// UDP errors are already target-numbered. Generic bootstrap translation would
// change MIPS ENOTSOCK (95) into EOPNOTSUPP (122).
template <lu::Profile Target>
Status encode_linux_udp_target_result(hw::UserFrame& frame, i64 result)
{
    if (result < -4095)
    {
        return Status::invalid_argument("Linux UDP result is outside the target errno range");
    }
    const u32 target_error = result < 0 ? static_cast<u32>(-result) : 0;
    return lu::NativeBridge<Target>::encode_return(frame, {target_error ? 0 : static_cast<u64>(result), target_error});
}

Status set_linux_udp_result(const sched::ProcessControlBlock& process, hw::UserFrame& frame, i64 result)
{
    syscall_origins.revoke_frame(process, frame);
    if (auto status = encode_linux_udp_target_result<lu::configured_native_profile()>(frame, result); !status)
    {
        return status;
    }
#ifdef OK_PRIVATE_MIPS64_N64_SIGNAL
    return private_n64_completion(process, frame, result);
#elif defined(OK_PRIVATE_PPC32_SIGNAL)
    return private_ppc_completion(process, frame, result);
#else
    return Status::success();
#endif
}

bool linux_udp_frame(Kernel& kernel, const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    return linux_udp_immediate_operation_for_call<lu::configured_native_profile()>(
               thread.native_frame,
               kernel.scheduler(),
               process
           )
           != LinuxUdpImmediateOperation::none;
}

namespace
{

Result<LinuxUdpReceiveBegin> begin_linux_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    LinuxUdpImmediateAccess<lu::configured_native_profile()>& access,
    linux_udp::OriginalUdpDescription& original,
    LinuxUdpReceiveAdmissionToken&& admission
);
} // namespace

// Keep the normal service pass for overflow, executor transitions and errors.
static Status settle_local_udp(Kernel& kernel, net::ServiceScope& service, bool* local = nullptr)
{
    if (udp_receive_rescan || udp_executor_wake_owed(kernel, true) || !kernel.native_udp().status())
    {
        return {};
    }
    if (kernel.native_udp().changes_pending())
    {
        if (auto status = notify_udp_receives(kernel); !status)
        {
            return status;
        }
    }
    if (!kernel.native_udp().changes_pending() && !native_receivers && !linux_receivers)
    {
        service.settled();
        if (local)
        {
            *local = true;
        }
    }
    return {};
}

// No wait, recovery or provider callback may outlive this backend frame.
// A miss before moving data leaves the full captured call in charge.
static std::optional<i64> local_tcp(
    Kernel& kernel,
    const hw::AddressSpace& space,
    net::TcpStreamHandle handle,
    bool send,
    uptr address,
    usize size
)
{
    auto& tcp = kernel.native_tcp();
    auto& table = tcp.endpoints();
    const auto stream = tcp.transfer_endpoint(handle);
    if (!stream || !stream.value() || stream.value()->kind != net::tcp::HandleKind::connection || tcp.pending_closes()
        || table.prepared() || table.next_deadline() != ~u64{0})
    {
        return {};
    }
    const auto endpoint = *stream.value();
    const auto state = table.transfer_state(endpoint);
    if (!state)
    {
        return {};
    }
    const auto& t = state.value();
    if (!t.local || t.terminal || t.error_pending || t.state != net::tcp::State::established
        || (send ? t.write_shutdown || size > t.send_capacity - t.send_buffered : size > t.receive_buffered))
    {
        return {};
    }
    const auto moved =
        send ? table.transfer<true>(
                   endpoint,
                   size,
                   0,
                   false,
                   [&](std::span<std::byte> first, std::span<std::byte> tail)
                   {
                       auto result = hw::copy_from_user(space, first.data(), address, first.size());
                       return result && !tail.empty()
                                  ? hw::copy_from_user(space, tail.data(), address + first.size(), tail.size())
                                  : result;
                   }
               )
             : table.transfer<false>(
                   endpoint,
                   size,
                   0,
                   false,
                   [&](net::wire::Bytes first, net::wire::Bytes tail)
                   {
                       auto result = hw::copy_to_user(space, address, first.data(), first.size());
                       return result && !tail.empty()
                                  ? hw::copy_to_user(space, address + first.size(), tail.data(), tail.size())
                                  : result;
                   }
               );
    if (!moved || !moved.value())
    {
        return {};
    }
    auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer) { return kernel.native_tcp_iss(local, peer); };
    const auto pumped = table.loopback(tcp.now(), iss);
    if (auto status = kernel.native_tcp_waits().notify_changed(); !status)
    {
        fail_runtime(status);
    }
    if (!pumped || table.next_deadline() != ~u64{0} || tcp.pending_closes())
    {
        const net::ServiceScope changed{net::ServiceScope::Access::update};
    }
#ifdef OK_NET_POINT
    OK_NET_POINT(local_tcp, 1);
#endif
    return static_cast<i64>(moved.value());
}

static std::optional<i64> local_udp(
    Kernel& kernel,
    const hw::AddressSpace& space,
    u32 endpoint,
    bool send,
    uptr address,
    usize size,
    uptr name,
    u64 length
)
{
    constexpr auto profile = lu::configured_native_profile();
    auto& udp = kernel.native_udp();
    const auto ready = udp.readiness(endpoint);
    if (!ready || ready.value().terminal || ready.value().error || !kernel.native_udp_executor().status())
    {
        return {};
    }
    i64 result{};
    if (send)
    {
        const auto binding = udp.binding(endpoint);
        if (!binding || !binding.value().bound || !binding.value().address.v4())
        {
            return {};
        }
        net::IpAddress destination;
        u16 port;
        if (name)
        {
            std::array<u8, 16> bytes;
            if (length != bytes.size() || !hw::copy_from_user(space, bytes.data(), name, bytes.size()))
            {
                return {};
            }
            const auto peer = lu::UdpWire<profile>::decode_address(bytes);
            if (!peer || peer.value().family != lu::UdpConstants<profile>::af_inet)
            {
                return {};
            }
            destination = peer.value().address;
            port = peer.value().port;
        }
        else
        {
            const auto peer = udp.peer(endpoint);
            if (!peer || !peer.value().associated)
            {
                return {};
            }
            destination = peer.value().address;
            port = peer.value().port;
        }
        if (!port || !destination.loopback())
        {
            return {};
        }
        net::NativeUdpService::Transfer::Buffer fallback;
        net::NativeUdpService::Transfer transfer{udp, fallback};
        if (!hw::copy_from_user(space, transfer.send_buffer().data(), address, size))
        {
            return {};
        }
        const auto built = transfer.send(endpoint, destination, port, size, {});
        result = built                                         ? static_cast<i64>(size)
                 : built.status().code() == StatusCode::denied ? linux_udp_receive_errno<profile>(lu::UdpErrno::e_acces)
                                                               : linux_udp_receive_status<profile>(built.status());
    }
    else
    {
        const auto packet = udp.peek(endpoint);
        if (!packet || !packet.value().destination.loopback() || !hw::user_range(space, address, size, true))
        {
            return {};
        }
        const auto data = packet.value().payload;
        const auto count = data.size() < size ? data.size() : size;
        if (count && !hw::copy_to_user(space, address, data.data(), count))
        {
            return {};
        }
        if (auto status = udp.consume(endpoint); !status)
        {
            fail_runtime(status);
        }
        result = static_cast<i64>(count);
    }
    net::ServiceScope changed{net::ServiceScope::Access::update};
    if (auto status = settle_local_udp(kernel, changed); !status)
    {
        fail_runtime(status);
    }
#ifdef OK_NET_POINT
    OK_NET_POINT(local_udp, 1);
#endif
    return result;
}

std::optional<i64> RepeatContext::repeat_socket(lu::TcpCall operation, u16 description)
{
    using Call = lu::TcpCall;
    constexpr auto profile = lu::configured_native_profile();
    using Bridge = lu::NativeBridge<profile>;
#if !defined(OK_KERNEL_FREESTANDING)
#ifdef OK_NET_COPY_CALLBACK
    if (OK_NET_COPY_CALLBACK())
#endif
    {
        return {};
    }
#endif
    auto& process = *slot.process;
    const auto fd = Bridge::argument<0>(frame);
    const auto address = static_cast<uptr>(Bridge::argument<1>(frame));
    const auto size = static_cast<usize>(Bridge::argument<2>(frame));
    const bool send = operation == Call::write || operation == Call::sendto;
    const bool addressed = operation == Call::sendto || operation == Call::recvfrom;
    uptr name{};
    u64 length{};
    if (addressed)
    {
        if (Bridge::argument<3>(frame))
        {
            return {};
        }
        if constexpr (profile != lu::Profile::mips)
        {
            name = static_cast<uptr>(Bridge::argument<4>(frame));
            length = Bridge::argument<5>(frame);
        }
        else
        {
            return {};
        }
    }
    auto& scheduler = kernel.scheduler();
    if (fd > __INT32_MAX__ || !size || size > net::NativeUdpService::datagram_capacity || address > hw::user_end - size
        || address < hw::user_begin || (!send && name) || process.departed() || scheduler.shutdown_admission_closed()
        || scheduler.find(process.pid()) != &process || kernel.posix().getpid() != process.pid()
        || !smp::check_class_wait("local socket under a spin lock"))
    {
        return {};
    }
    // The sole caller owns the installation until this nonblocking transfer returns.
    if (description == sched::invalid_description)
    {
        description = scheduler.pin_descriptor(process.resources(), static_cast<i32>(fd), false).id();
    }
    const net::ServiceScope service;
    if (!owns_image())
    {
        return {};
    }
    const auto* pin = scheduler.referenced_description(description);
    if (!pin || !pin->used || pin->reservation || pin->pipe != sched::invalid_description || pin->unix_endpoint
        || pin->unix_write_pipe != sched::invalid_description || pin->native_shared_file || pin->node || pin->console
        || pin->input_console || pin->module_file || pin->desktop || pin->pty_endpoint || !pin->readable
        || !pin->writable)
    {
        return {};
    }
    auto& space = process.resources().native_space;
    if (pin->native_tcp_handle && !pin->native_udp_handle && !name
        && scheduler.native_tcp_service() == &kernel.native_tcp())
    {
        return local_tcp(kernel, space, pin->native_tcp_handle, send, address, size);
    }
    if (addressed && pin->native_udp_handle && !pin->native_tcp_handle)
    {
        return local_udp(kernel, space, pin->native_udp_handle, send, address, size, name, length);
    }
    return {};
}

// OperationScratch exposes no arbitrary callback injection seam for handoff.
class LinuxUdpOperationRuntimeAuthority final
{
public:
    static Status dispatch(
        Kernel& kernel,
        sched::ProcessControlBlock& process,
        sched::ThreadControlBlock& thread,
        net::ServiceScope& service,
        bool* local
    )
    {
        using Access = LinuxUdpImmediateAccess<lu::configured_native_profile()>;
        auto admitted = Access::acquire(syscall_origins, process, thread);
        if (!admitted)
        {
            return admitted.status();
        }
        auto& access = admitted.value();
        using Op = LinuxUdpImmediateOperation;
        const auto op = access.operation();
        const SyscallOrigins::ImmediateScope proof{
            access.capture_,
            op == Op::sendto || op == Op::recvfrom || op == Op::sendmsg || op == Op::recvmsg
        };
        bool delivered{};
        auto begin = [&](Access& current,
                         linux_udp::OriginalUdpDescription& original,
                         LinuxUdpReceiveAdmissionToken&& admission) -> Result<LinuxUdpReceiveBegin>
        { return begin_linux_udp_receive(kernel, process, thread, current, original, std::move(admission)); };
        auto publish = [&](i64 value) -> Status
        {
            if (!access.live())
            {
                return Status::denied("Linux UDP result lost its original captured frame");
            }
            delivered = access.local_ && value >= 0;
            thread.syscall_pending = false;
            return set_linux_udp_result(process, thread.native_frame, value);
        };
        NetworkFailure failure;
        const auto result = linux_udp_operations().dispatch<lu::configured_native_profile()>(
            kernel,
            process,
            thread,
            access,
            begin,
            publish,
            failure.status
        );
        return result && delivered ? settle_local_udp(kernel, service, local) : result;
    }
};

// Only single-threaded, captured calls reach here. The installed descriptor
// and CPU slot pin the provider and image until publication. Do not claim
// capture authority until the socket has accepted the operation.
std::optional<Status> direct_socket(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool& published
)
{
    constexpr auto profile = lu::configured_native_profile();
    using Bridge = lu::NativeBridge<profile>;
    using Call = lu::TcpCall;
    using Op = LinuxUdpImmediateOperation;
    const bool tcp = syscall_origins.has_tcp_immediate(thread);
    if (!smp::concurrent_locks || process.resources().personality != Personality::linux
        || kernel.scheduler().shutdown_admission_closed())
    {
        return {};
    }
    const auto number = Bridge::syscall_number(thread.native_frame);
    const auto call = lu::tcp_call<profile>(static_cast<u32>(number));
    const bool scalar = tcp && (call == Call::read || call == Call::write);
    const auto decoded = Bridge::decode_call(thread.native_frame, scalar ? 3 : 6);
    if (!decoded)
    {
        return {};
    }
    const auto& args = decoded.value().arguments;
    const auto op = linux_udp_immediate_operation<profile>(number);
    const bool send = tcp ? call == Call::write || call == Call::sendto : op == Op::sendto;
    if ((!send && (tcp ? call != Call::read && call != Call::recvfrom : op != Op::recvfrom))
        || (!scalar && (args[3] || args[4] || args[5])) || !args[2] || args[2] > (lu::Codec<profile>::word_mask >> 1))
    {
        return {};
    }
    const auto fd = static_cast<i32>(static_cast<u32>(args[0]));
    auto pin = kernel.scheduler().pin_descriptor(process.resources(), fd, false);
    if (!pin || (send ? !pin->writable : !pin->readable))
    {
        return {};
    }
    const auto count = static_cast<usize>(args[2]);
    const auto address = static_cast<uptr>(args[1]);
    std::optional<Result<usize>> result;
    bool claimed{}, service_needed{}, retained{};
    Status capture{};
    std::optional<TcpImmediateAccess<profile>> stream;
    std::optional<LinuxUdpImmediateAccess<profile>> datagram;
    {
        const net::SocketAdmission admission(net::service_gate);
        if (tcp)
        {
            if (!pin->native_tcp_handle)
            {
                return {};
            }
            auto& service = kernel.native_tcp();
            const auto endpoint = service.transfer_endpoint(pin->native_tcp_handle);
            if (!endpoint || !endpoint.value())
            {
                return {};
            }
            auto begin = [&]() -> Status
            {
                claimed = true;
                auto access = TcpImmediateAccess<profile>::acquire(syscall_origins, process, thread);
                if (!access)
                {
                    return capture = access.status();
                }
                stream.emplace(std::move(access.value()));
                if (stream->operation() != call || stream->raw_syscall() != number || !stream->linux_personality()
                    || !stream->live())
                {
                    return capture = Status::denied("TCP transfer lost captured call");
                }
                return {};
            };
            auto& table = service.endpoints();
            auto wake = [&](net::tcp::Handle handle, bool changed)
            {
                const bool delivered = kernel.native_tcp_waits().notify_local(admission, handle);
                service_needed |= !delivered || changed;
                return delivered;
            };
            if (send)
            {
                result = net::SocketIo::transfer<true>(
                    admission,
                    table,
                    *endpoint.value(),
                    count,
                    [&](auto first, auto tail) -> Status
                    {
                        if (auto status = begin(); !status)
                        {
                            return status;
                        }
                        if (auto status = stream->read(address, first); !status)
                        {
                            return status;
                        }
                        return tail.empty() ? Status{} : stream->read(address + first.size(), tail);
                    },
                    wake
                );
            }
            else
            {
                result = net::SocketIo::transfer<false>(
                    admission,
                    table,
                    *endpoint.value(),
                    count,
                    [&](auto first, auto tail) -> Status
                    {
                        if (auto status = begin(); !status)
                        {
                            return status;
                        }
                        if (auto status = stream->write(address, first); !status)
                        {
                            return status;
                        }
                        return tail.empty() ? Status{} : stream->write(address + first.size(), tail);
                    },
                    wake
                );
            }
        }
        else
        {
            auto& service = kernel.native_udp();
            const auto endpoint = pin->native_udp_handle;
            if (!endpoint || !kernel.native_udp_executor().status())
            {
                return {};
            }
            auto begin = [&]() -> Status
            {
                claimed = true;
                auto access = LinuxUdpImmediateAccess<profile>::acquire(syscall_origins, process, thread);
                if (!access)
                {
                    return capture = access.status();
                }
                datagram.emplace(std::move(access.value()));
                if (datagram->operation() != op || datagram->raw_syscall() != number || !datagram->live())
                {
                    return capture = Status::denied("UDP transfer lost captured call");
                }
                return {};
            };
            service_needed = native_receivers || linux_receivers || udp_receive_rescan;
            if (send)
            {
                u32 notice{};
                const auto peer = service.peer(endpoint);
                if (!peer || !peer.value().associated || count > net::NativeUdpService::datagram_capacity)
                {
                    return {};
                }
                net::NativeUdpService::Transfer::Buffer buffer;
                result = net::SocketIo::send(
                    admission,
                    service,
                    endpoint,
                    peer.value().address,
                    peer.value().port,
                    std::span{buffer}.first(count),
                    [&](auto bytes) -> Status
                    {
                        if (auto status = begin(); !status)
                        {
                            return status;
                        }
                        return datagram->read(address, bytes);
                    },
                    service_needed ? nullptr : &notice
                );
                if (notice)
                {
                    kernel.scheduler().wake_waiters(
                        sched::ThreadWaitReason::udp_receive,
                        udp_poll_channel(notice),
                        interrupt::event_wake_source(interrupt::EventSource::network)
                    );
                }
            }
            else
            {
                result = net::SocketIo::receive(
                    admission,
                    service,
                    endpoint,
                    count,
                    [&](auto bytes) -> Status
                    {
                        if (auto status = begin(); !status)
                        {
                            return status;
                        }
                        return bytes.empty() ? Status{} : datagram->write(address, bytes);
                    }
                );
            }
        }
        // The claim is state of the service: judge and drop it before the gate opens.
        retained = (stream && stream->live()) || (datagram && datagram->live());
        stream.reset();
        datagram.reset();
    }
    if (!claimed)
    {
        return {};
    }
    if (!capture)
    {
        return capture;
    }
    if (!result || !retained)
    {
        return Status::denied("socket transfer lost its image");
    }
    if (service_needed)
    {
        const net::ServiceScope service{net::ServiceScope::Access::update};
        // A read can reopen a full window. Deliver credit before waking
        // the blocked writer, even when the link poller is asleep.
        if (tcp)
        {
            auto& streams = kernel.native_tcp();
            auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer)
            { return kernel.native_tcp_iss(local, peer); };
            if (auto status = streams.endpoints().loopback(streams.now(), iss); !status && *result)
            {
                result.emplace(status);
            }
        }
        if (auto status = tcp ? kernel.native_tcp_waits().notify_changed() : notify_udp_receives(kernel); !status)
        {
            return status;
        }
    }
    published = !service_needed;
    thread.syscall_pending = false;
    const i64 value = *result ? static_cast<i64>(result->value()) : linux_udp_receive_status<profile>(result->status());
    return set_linux_udp_result(process, thread.native_frame, value);
}

Status dispatch_linux_udp(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    bool* local
)
{
    // Network service state (net/service_gate.hpp).
    net::ServiceScope net_service{net::ServiceScope::Access::update};
    return LinuxUdpOperationRuntimeAuthority::dispatch(kernel, process, thread, net_service, local);
}

TcpImmediateRuntime tcp_immediate_runtime;

bool tcp_immediate_frame(
    Kernel& kernel,
    const sched::ProcessControlBlock& process,
    const sched::ThreadControlBlock& thread
)
{
    return process.resources().personality == Personality::linux
               ? linux_tcp_direct_call<lu::configured_native_profile()>(
                     thread.native_frame,
                     kernel.scheduler(),
                     process
                 ) != lu::TcpCall::none
               : native_tcp_call(hw::syscall(thread.native_frame), kernel.scheduler(), process) != lu::TcpCall::none;
}

[[maybe_unused]] Status linux_udp_receive_invariant(Status status)
{
    if (runtime_failure)
    {
        runtime_failure = status;
    }
    started = false;
    return status;
}

[[maybe_unused]] memory::ObjectHandle linux_udp_receive_object(sched::ProcessId pid, sched::ThreadId tid)
{
    const net::ServiceScope net_service;
    if (!linux_receivers)
    {
        return {};
    }
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid == pid && entry.tid == tid)
        {
            return entry.object;
        }
    }
    return {};
}

memory::ObjectHandle linux_udp_receive_object(const sched::ThreadControlBlock& thread)
{
    const net::ServiceScope net_service;
    return linux_receivers ? thread_wait_object(linux_udp_receive_waits, thread) : memory::ObjectHandle{};
}

LinuxUdpReceiveStore::Member* linux_udp_receive_member(memory::ObjectHandle object)
{
    for (auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid && entry.object == object)
        {
            return &entry;
        }
    }
    return nullptr;
}

SyscallOrigins::LinuxUdpReceiveBinding linux_udp_receive_binding(
    memory::ObjectHandle object,
    const LinuxUdpReceiveWait& wait
)
{
    return {object, wait.request_sequence, wait.ticket, wait.retained_description, wait.endpoint, wait.operation};
}

// Fresh current-image borrowing; generation-bearing membership is revalidated
// before and after every user-copy callback. The table borrow destructor never
// resolves an object or accesses a description/frame/PCB that could be retired.
class LinuxUdpReceiveAccess final
{
public:
    LinuxUdpReceiveAccess(const LinuxUdpReceiveAccess&) = delete;
    LinuxUdpReceiveAccess& operator=(const LinuxUdpReceiveAccess&) = delete;
    LinuxUdpReceiveAccess& operator=(LinuxUdpReceiveAccess&&) = delete;

    LinuxUdpReceiveAccess(LinuxUdpReceiveAccess&& other) noexcept
        : kernel_(std::exchange(other.kernel_, nullptr))
        , object_(other.object_)
        , binding_(other.binding_)
        , borrow_(std::move(other.borrow_))
    {
    }

    [[nodiscard]] static Result<LinuxUdpReceiveAccess> acquire(Kernel& kernel, memory::ObjectHandle object)
    {
        const auto* member = linux_udp_receive_member(object);
        const auto resolved =
            member ? linux_udp_receive_objects.resolve(object)
                   : Result<LinuxUdpReceiveWait*>{Status::denied("Linux UDP receive access lost membership")};
        if (!resolved)
        {
            return resolved.status();
        }
        const auto& wait = *resolved.value();
        if (!runtime_failure || wait.pid != member->pid || wait.tid != member->tid || !wait.capture || !wait.binding
            || (wait.phase != LinuxUdpReceivePhase::captured_staged && wait.phase != LinuxUdpReceivePhase::published)
            || *wait.binding != linux_udp_receive_binding(object, wait))
        {
            return Status::denied("Linux UDP receive access has no exact staged/ready owner");
        }
        auto borrow = syscall_origins.acquire_linux_udp_receive_access(*wait.capture, *wait.binding);
        if (!borrow)
        {
            return borrow.status();
        }
        return LinuxUdpReceiveAccess(kernel, object, *wait.binding, std::move(borrow.value()));
    }

    [[nodiscard]] bool live() const
    {
        if (!kernel_ || !runtime_failure)
        {
            return false;
        }
        const auto* member = linux_udp_receive_member(object_);
        const auto resolved =
            member ? linux_udp_receive_objects.resolve(object_)
                   : Result<LinuxUdpReceiveWait*>{Status::denied("Linux UDP receive borrow membership expired")};
        if (!resolved)
        {
            return false;
        }
        const auto& wait = *resolved.value();
        return wait.pid == member->pid && wait.tid == member->tid && wait.capture && wait.binding
               && *wait.binding == binding_ && linux_udp_receive_binding(object_, wait) == binding_
               && (wait.phase == LinuxUdpReceivePhase::captured_staged || wait.phase == LinuxUdpReceivePhase::published)
               && borrow_.live();
    }

    [[nodiscard]] Status range(u64 address, usize count)
    {
        if (!live())
        {
            return lost();
        }
        constexpr u64 mask = lu::Codec<lu::configured_native_profile()>::word_mask;
        if (address > mask || count > mask || address > hw::user_end || count > hw::user_end - address
            || (count && address < hw::user_begin))
        {
            return Status::fault("Linux UDP receive borrow interval wraps");
        }
        return {};
    }

    [[nodiscard]] Status read(u64 address, std::span<std::byte> output)
    {
        if (auto status = range(address, output.size()); !status)
        {
            return status;
        }
        if (output.empty())
        {
            return {};
        }
        auto space = borrow_.address_space();
        if (!space)
        {
            return lost();
        }
        const auto status = uaccess::copy_from_user(space.value(), output.data(), address, output.size());
        return live() ? status : lost();
    }

    [[nodiscard]] Status write(u64 address, std::span<const std::byte> input)
    {
        if (auto status = range(address, input.size()); !status)
        {
            return status;
        }
        if (input.empty())
        {
            return {};
        }
        auto space = borrow_.address_space();
        if (!space)
        {
            return lost();
        }
        const auto status = uaccess::copy_to_user(space.value(), address, input.data(), input.size());
        return live() ? status : lost();
    }

private:
    LinuxUdpReceiveAccess(
        Kernel& kernel,
        memory::ObjectHandle object,
        SyscallOrigins::LinuxUdpReceiveBinding binding,
        SyscallOrigins::LinuxUdpReceiveBorrow borrow
    ) noexcept
        : kernel_(&kernel)
        , object_(object)
        , binding_(binding)
        , borrow_(std::move(borrow))
    {
    }

    static Status lost()
    {
        return Status::denied("Linux UDP receive current-image borrow expired");
    }

    Kernel* kernel_{};
    memory::ObjectHandle object_{};
    SyscallOrigins::LinuxUdpReceiveBinding binding_{};
    SyscallOrigins::LinuxUdpReceiveBorrow borrow_;
};

[[maybe_unused]] Status retire_linux_udp_receive(
    Kernel& kernel,
    memory::ObjectHandle object,
    LinuxUdpReceiveRetirement cause
)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    static_cast<void>(cause); // Retirement never publishes to a departed image or delivers a caught signal.
    if (!object.pool)
    {
        return {};
    }
    if (object.pool != &linux_udp_receive_objects)
    {
        return linux_udp_receive_invariant(Status::fault("foreign Linux UDP receive object"));
    }
    auto* member = linux_udp_receive_member(object);
    if (!member)
    {
        return {}; // Never resolve a retired/recycled generation.
    }
    auto resolved = linux_udp_receive_objects.resolve(object);
    if (!resolved)
    {
        return linux_udp_receive_invariant(resolved.status());
    }
    auto& owned = *resolved.value();
    if (owned.pid != member->pid || owned.tid != member->tid || owned.phase == LinuxUdpReceivePhase::taken)
    {
        return linux_udp_receive_invariant(Status::fault("Linux UDP receive membership changed"));
    }
    if (owned.capture && syscall_origins.linux_udp_receive_borrowed(*owned.capture))
    {
        return linux_udp_receive_invariant(Status::busy("Linux UDP receive retirement must end current borrow first"));
    }
    LinuxUdpReceiveWait detached{std::move(owned)};
    owned.phase = LinuxUdpReceivePhase::taken;
    owned.capture.reset();
    owned.binding.reset();
    owned.ticket = {};
    linux_udp_receive_waits.mark(member->index, false);
    owned.retained_description = sched::invalid_description;
    --linux_receivers;
    *member = {}; // Consume every release edge before the first cleanup boundary.
    Status failure{};
    auto record = [&](Status status)
    {
        if (!status && failure)
        {
            failure = status;
        }
    };
    if (detached.capture && detached.binding)
    {
        record(syscall_origins.retire_linux_udp_receive(*detached.capture, *detached.binding));
    }
    if (detached.ticket.generation)
    {
        const auto* process = kernel.scheduler().find(detached.pid);
        const auto* thread = kernel.scheduler().find_thread(detached.pid, detached.tid);
        if (process && thread)
        {
            const auto snapshot = kernel.scheduler().wait_snapshot(*process, *thread);
            if (snapshot.active && snapshot.ticket != detached.ticket)
            {
                record(Status::fault("Linux UDP receive retirement lost the exact owned ticket"));
            }
            else if (snapshot.active)
            {
                static_cast<void>(kernel.scheduler().complete_wait(detached.ticket, sched::WaitCompletion::cancelled));
            }
        }
    }
    record(linux_udp_receive_objects.destroy(object));
    record(linux_udp_receive_objects.trim_empty_pages());
    if (detached.retained_description != sched::invalid_description)
    {
        record(kernel.scheduler().release_description(detached.retained_description));
    }
    return failure ? Status{} : linux_udp_receive_invariant(failure);
}

[[maybe_unused]] Status retire_linux_udp_receives(
    Kernel& kernel,
    sched::ProcessId pid,
    std::optional<sched::ThreadId> tid,
    LinuxUdpReceiveRetirement cause
)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    Status failure{};
    for (auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid == pid && (!tid || entry.tid == *tid))
        {
            if (!entry.object.pool)
            {
                linux_udp_receive_waits.mark(entry.index, false);
                entry = {};
                continue;
            } // Reserved before object allocation.
            if (auto status = retire_linux_udp_receive(kernel, entry.object, cause); !status && failure)
            {
                failure = status;
            }
        }
    }
    return failure;
}

constinit Kernel* network_kernel{};

NetworkReport network_report()
{
    // Keep the wait counters stable across the net_stack snapshot. Claim
    // changes here too so another reporter cannot announce them again.
    const net::ServiceScope service;
    static u64 last_tcp{}, last_udp{}, last_refused{}, last_dropped{};
    NetworkReport report{};
    if (network_kernel)
    {
        report.tcp = network_kernel->native_tcp_waits().stats();
        report.tx = network_kernel->transmit_backlog();
    }
    report.udp = udp_wait_counters;
    report.waits_changed = report.tcp.unqueued != last_tcp || report.udp.unqueued != last_udp;
    report.tx_changed = report.tx.refused != last_refused || report.tx.dropped != last_dropped;
    last_tcp = report.tcp.unqueued;
    last_udp = report.udp.unqueued;
    last_refused = report.tx.refused;
    last_dropped = report.tx.dropped;
    return report;
}

[[maybe_unused]] Status retire_linux_udp_receives_for_exec(Kernel& kernel, sched::ProcessId pid)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    return retire_linux_udp_receives(kernel, pid, {}, LinuxUdpReceiveRetirement::exec);
}

[[maybe_unused]] Status prepare_linux_udp_receives_for_exec(sched::ProcessId pid)
{
    const net::ServiceScope net_service;
    // The checks retire_linux_udp_receive makes before it detaches anything.
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid != pid || !entry.object.pool)
        {
            continue;
        }
        if (entry.object.pool != &linux_udp_receive_objects)
        {
            return linux_udp_receive_invariant(Status::fault("foreign Linux UDP receive object"));
        }
        auto resolved = linux_udp_receive_objects.resolve(entry.object);
        if (!resolved)
        {
            return linux_udp_receive_invariant(resolved.status());
        }
        const auto& owned = *resolved.value();
        if (owned.pid != entry.pid || owned.tid != entry.tid || owned.phase == LinuxUdpReceivePhase::taken)
        {
            return linux_udp_receive_invariant(Status::fault("Linux UDP receive membership changed"));
        }
        if (owned.capture && syscall_origins.linux_udp_receive_borrowed(*owned.capture))
        {
            return linux_udp_receive_invariant(
                Status::busy("Linux UDP receive retirement must end current borrow first")
            );
        }
    }
    return {};
}

Status linux_udp_receive_start_status()
{
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid || entry.tid || entry.object.pool)
        {
            return Status::busy("native start must not discard existing Linux UDP receive membership");
        }
    }
    if (linux_udp_receive_objects.accounting().live_objects)
    {
        return Status::busy("native start must not discard existing Linux UDP receive objects");
    }
    return {};
}

Status prune_departed_linux_udp_receives(Kernel& kernel)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    Status failure{};
    if (!linux_receivers)
    {
        return {};
    }
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (!entry.pid)
        {
            continue;
        }
        const auto* process = kernel.scheduler().find(entry.pid);
        const auto* thread = kernel.scheduler().find_thread(entry.pid, entry.tid);
        if (!process || !thread)
        {
            return linux_udp_receive_invariant(
                Status::fault("Linux UDP receive owner disappeared before checked retirement")
            );
        }
        if (!kernel.scheduler().wait_snapshot(*process, *thread).live())
        {
            if (!entry.object.pool)
            {
                return linux_udp_receive_invariant(
                    Status::fault("departed Linux UDP receive has an allocation reservation")
                );
            }
            if (auto status = retire_linux_udp_receive(kernel, entry.object, LinuxUdpReceiveRetirement::process_exit);
                !status && failure)
            {
                failure = status;
            }
        }
    }
    return failure;
}

namespace
{

// Per CPU on the SMP-capable profiles, as the operation scratch.
#if defined(OK_ARCH_SMP_START)
smp::PerCpu<linux_udp::ReceiveScratch> linux_udp_owned_receive_scratches;

linux_udp::ReceiveScratch& linux_udp_owned_receive_scratch()
{
    return linux_udp_owned_receive_scratches.get(smp::current_cpu());
}
#else
linux_udp::ReceiveScratch linux_udp_owned_receive_scratches;

linux_udp::ReceiveScratch& linux_udp_owned_receive_scratch()
{
    return linux_udp_owned_receive_scratches;
}
#endif
Result<usize> copy_linux_udp_received(Kernel& kernel, memory::ObjectHandle object)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    auto admitted = LinuxUdpReceiveAccess::acquire(kernel, object);
    if (!admitted)
    {
        return admitted.status();
    }
    auto& access = admitted.value();
    const auto resolved = linux_udp_receive_objects.resolve(object);
    if (!resolved)
    {
        return resolved.status();
    }
    const auto operation = resolved.value()->operation;
    const auto endpoint = resolved.value()->endpoint;
    const auto received = linux_udp_owned_receive_scratch().receive<lu::configured_native_profile()>(
        kernel.native_udp(),
        endpoint,
        access,
        {.payload = operation.payload,
         .count = operation.count,
         .source = operation.address,
         .source_length = operation.source_length,
         .flags = operation.flags,
         .message = operation.message,
         .vectors = operation.vectors,
         .vector_count = operation.vector_count,
         .control = operation.control,
         .control_length = operation.control_length}
    );
    if (!access.live())
    {
        return Status::denied("Linux UDP receive lost borrowed completion");
    }
    // Only blocking receives see EOF, and only after errors and queued data.
    if (!received && received.status().code() == StatusCode::would_block)
    {
        const auto ready = kernel.native_udp().readiness(endpoint);
        const auto* file = kernel.scheduler().open_description(resolved.value()->retained_description);
        if (ready && ready.value().read_shutdown && file && !(file->flags & posix::o_NONBLOCK))
        {
            return usize{0};
        }
    }
    return received;
} // The access destructor runs here, before any result/origin/object/OFD retirement.

Status complete_linux_udp_receive(Kernel& kernel, memory::ObjectHandle object, i64 target_result)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    auto* member = linux_udp_receive_member(object);
    auto resolved = member
                        ? linux_udp_receive_objects.resolve(object)
                        : Result<LinuxUdpReceiveWait*>{Status::denied("Linux UDP receive completion lost membership")};
    if (!resolved)
    {
        return linux_udp_receive_invariant(resolved.status());
    }
    auto& wait = *resolved.value();
    auto* process = kernel.scheduler().find(wait.pid);
    auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
    Status published{};
    if (!runtime_failure || !process || !thread || member->pid != wait.pid || member->tid != wait.tid || !wait.capture
        || !wait.binding || *wait.binding != linux_udp_receive_binding(object, wait)
        || (wait.phase != LinuxUdpReceivePhase::captured_staged && wait.phase != LinuxUdpReceivePhase::published))
    {
        published = Status::denied("Linux UDP receive completion lost owner");
    }
    else
    {
        published = syscall_origins.consume_linux_udp_receive(*wait.capture, *wait.binding);
    }
    if (published)
    {
        thread->syscall_pending = false;
        published = set_linux_udp_result(*process, thread->native_frame, target_result);
    }
    // Failure never grants the old synchronous publisher or a retry. Contain
    // before release callbacks, then retire once even if the encoder/gate failed.
    if (!published)
    {
        static_cast<void>(linux_udp_receive_invariant(published));
    }
    const auto retired = retire_linux_udp_receive(kernel, object, LinuxUdpReceiveRetirement::completed);
    return !published ? published : retired;
}

bool linux_udp_installed(Kernel& kernel, const LinuxUdpReceiveWait& wait)
{
    const auto* process = kernel.scheduler().find(wait.pid);
    return process && process->resources().installed(wait.operation.fd, wait.retained_description, wait.installation);
}

Status linux_udp_receive_post_arm(Kernel& kernel, const LinuxUdpReceiveWait& wait)
{
    auto& scheduler = kernel.scheduler();
    const auto already_ready = [&]
    {
        const auto* process = scheduler.find(wait.pid);
        const auto* thread = scheduler.find_thread(wait.pid, wait.tid);
        return process && thread
               && scheduler.observe_wait(
                      *process,
                      *thread,
                      wait.ticket,
                      sched::ThreadWaitReason::udp_receive,
                      wait.endpoint
                  ) == sched::WaitCompletion::ready;
    };
    const auto ready = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    const auto* description = kernel.scheduler().open_description(wait.retained_description);
    if (!ready || !description || !linux_udp_installed(kernel, wait) || (description->flags & posix::o_NONBLOCK)
        || !ready.value().may_receive_wait(wait.observed_receive))
    {
        // An expiry can claim the same retry before the packet wake.
        if (!scheduler.complete_wait(wait.ticket, sched::WaitCompletion::ready, udp_wake_source(ready))
            && !already_ready())
        {
            return linux_udp_receive_invariant(Status::fault("Linux UDP receive post-arm lost exact ticket"));
        }
        return {};
    }
    // A retry uses the ordinary ready borrow, so queued data wins at expiry.
    if (wait.deadline && !scheduler.arm_wait_deadline(wait.ticket, wait.deadline, sched::DeadlineAction::retry))
    {
        if (!already_ready())
        {
            return Status::fault("Linux UDP receive deadline lost its ticket");
        }
        return {};
    }
    enlist_udp_receive(kernel, wait.ticket, wait.endpoint);
    return {};
}

[[maybe_unused]] Result<LinuxUdpReceiveBegin> begin_linux_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    LinuxUdpImmediateAccess<lu::configured_native_profile()>& access,
    linux_udp::OriginalUdpDescription& original,
    LinuxUdpReceiveAdmissionToken&& admission
)
{
    constexpr auto profile = lu::configured_native_profile();
    auto immediate = [](Status status)
    { return LinuxUdpReceiveBegin{LinuxUdpReceiveBeginKind::immediate, linux_udp_receive_status<profile>(status)}; };
    if (kernel.scheduler().find(process.pid()) != &process
        || kernel.scheduler().find_thread(process.pid(), thread.tid) != &thread
        || kernel.scheduler().current_thread() != &thread || !runtime_failure)
    {
        return linux_udp_receive_invariant(Status::denied("Linux UDP receive begin has no canonical live owner"));
    }
    if (auto status = linux_udp_receive_store.validate(kernel, process, thread, access, admission, original); !status)
    {
        return linux_udp_receive_invariant(status);
    }
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (entry.pid == process.pid() && entry.tid == thread.tid)
        {
            return linux_udp_receive_invariant(Status::fault("duplicate Linux UDP receive ownership"));
        }
    }
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return immediate(status);
    }
#endif
    ++linux_receivers;
    const auto staged = linux_udp_receive_store.stage(kernel, process, thread, access, original, admission);
    if (!staged.ok())
    {
        --linux_receivers;
        if (staged.contained
            || (staged.status.code() != StatusCode::no_memory && staged.status.code() != StatusCode::busy
                && staged.status.code() != StatusCode::overflow))
        {
            return linux_udp_receive_invariant(staged.status);
        }
        return immediate(staged.status);
    }
    const auto object = staged.object;
    auto resolved = linux_udp_receive_objects.resolve(object);
    if (!resolved)
    {
        return linux_udp_receive_invariant(resolved.status());
    }
    auto& wait = *resolved.value();
    auto fail_owned = [&](Status status) -> Result<LinuxUdpReceiveBegin>
    {
        static_cast<void>(linux_udp_receive_invariant(status));
        static_cast<void>(retire_linux_udp_receive(kernel, object, LinuxUdpReceiveRetirement::rollback));
        return status;
    };
    auto finish = [&](i64 result) -> Result<LinuxUdpReceiveBegin>
    {
        if (auto status = complete_linux_udp_receive(kernel, object, result); !status)
        {
            return status;
        }
        return LinuxUdpReceiveBegin{LinuxUdpReceiveBeginKind::owned_completed, {}};
    };
    const auto received = copy_linux_udp_received(kernel, object);
    if (!received && received.status().code() == StatusCode::denied)
    {
        return fail_owned(received.status());
    }
    if (received || received.status().code() != StatusCode::would_block)
    {
        return finish(
            received ? static_cast<i64>(received.value()) : linux_udp_receive_status<profile>(received.status())
        );
    }
    const auto* description = kernel.scheduler().open_description(wait.retained_description);
    if (!description)
    {
        return fail_owned(Status::fault("Linux UDP receive staged original description disappeared"));
    }
    if (!kernel.native_udp_executor().status())
    {
        return finish(linux_udp_receive_errno<profile>(lu::UdpErrno::e_io));
    }
    if (description->flags & posix::o_NONBLOCK)
    {
        return finish(linux_udp_receive_errno<profile>(lu::UdpErrno::e_again));
    }
    const auto options = kernel.native_udp().options(wait.endpoint);
    if (!options)
    {
        return finish(linux_udp_receive_status<profile>(options.status()));
    }
    if (const auto timeout = options.value().receive_timeout_us)
    {
        if (timeout == TcpTimeout<profile>::immediate)
        {
            return finish(linux_udp_receive_errno<profile>(lu::UdpErrno::e_again));
        }
        auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return finish(linux_udp_receive_status<profile>(now.status()));
        }
        wait.deadline = timeout > (~u64{0} - now.value()) / 1000 ? ~u64{0} : now.value() + timeout * 1000;
    }
    const auto ready = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    if (!ready)
    {
        return finish(linux_udp_receive_status<profile>(ready.status()));
    }
    wait.observed_receive = ready.value().receive.sequence;
    wait.observed_executor = ready.value().executor.readiness_sequence;
    if (!ready.value().may_receive_wait(wait.observed_receive))
    {
        return finish(linux_udp_receive_errno<profile>(lu::UdpErrno::e_io));
    }
    const auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::udp_receive, wait.endpoint);
    if (!ticket)
    {
        return finish(linux_udp_receive_status<profile>(ticket.status()));
    }
    wait.ticket = ticket.value(); // Discoverable immediately; retirement owns this exact ticket.
    wait.request_sequence = wait.ticket.generation;
    const auto bound = linux_udp_receive_binding(object, wait);
    if (auto status = syscall_origins.bind_linux_udp_receive(*wait.capture, thread.native_frame, bound); !status)
    {
        return fail_owned(status);
    }
    wait.binding = bound;
    wait.phase = LinuxUdpReceivePhase::published;
    if (auto status = linux_udp_receive_post_arm(kernel, wait); !status)
    {
        return fail_owned(status);
    }
    return LinuxUdpReceiveBegin{LinuxUdpReceiveBeginKind::deferred, {}};
}
} // namespace

[[maybe_unused]] Status resume_linux_udp_receive(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    memory::ObjectHandle object
)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service{net::ServiceScope::Access::update};
    constexpr auto profile = lu::configured_native_profile();
    auto* member = linux_udp_receive_member(object);
    auto resolved = member ? linux_udp_receive_objects.resolve(object)
                           : Result<LinuxUdpReceiveWait*>{Status::fault("Linux UDP receive resume lost membership")};
    if (!resolved)
    {
        return linux_udp_receive_invariant(resolved.status());
    }
    auto& wait = *resolved.value();
    auto fail = [&](Status status)
    {
        static_cast<void>(linux_udp_receive_invariant(status));
        static_cast<void>(retire_linux_udp_receive(kernel, object, LinuxUdpReceiveRetirement::rollback));
        return status;
    };
    if (process.pid() != wait.pid || thread.owner != wait.pid || thread.tid != wait.tid || member->pid != wait.pid
        || member->tid != wait.tid || wait.phase != LinuxUdpReceivePhase::published || !wait.capture || !wait.binding
        || *wait.binding != linux_udp_receive_binding(object, wait)
        || kernel.scheduler().find(process.pid()) != &process
        || kernel.scheduler().find_thread(wait.pid, wait.tid) != &thread
        || kernel.scheduler().current_thread() != &thread
        || !syscall_origins.validate_linux_udp_receive(
            *wait.capture,
            thread.native_frame,
            *wait.binding,
            sched::WaitCompletion::ready
        ))
    {
        return fail(Status::denied("Linux UDP receive resume is outside the exact ready owner"));
    }
    const auto received = copy_linux_udp_received(kernel, object); // Ends the borrow before all branches below.
    if (!received && received.status().code() == StatusCode::denied)
    {
        return fail(received.status());
    }
    if (received || received.status().code() != StatusCode::would_block)
    {
        return complete_linux_udp_receive(
            kernel,
            object,
            received ? static_cast<i64>(received.value()) : linux_udp_receive_status<profile>(received.status())
        );
    }
    const auto* description = kernel.scheduler().open_description(wait.retained_description);
    if (!description)
    {
        return fail(Status::fault("Linux UDP receive original description disappeared"));
    }
    if (!kernel.native_udp_executor().status())
    {
        return complete_linux_udp_receive(kernel, object, linux_udp_receive_errno<profile>(lu::UdpErrno::e_io));
    }
    if (description->flags & posix::o_NONBLOCK)
    {
        return complete_linux_udp_receive(kernel, object, linux_udp_receive_errno<profile>(lu::UdpErrno::e_again));
    }
    if (!linux_udp_installed(kernel, wait))
    {
        return complete_linux_udp_receive(kernel, object, linux_udp_receive_errno<profile>(lu::UdpErrno::e_badf));
    }
    if (wait.deadline)
    {
        auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() >= wait.deadline)
        {
            return complete_linux_udp_receive(kernel, object, linux_udp_receive_errno<profile>(lu::UdpErrno::e_again));
        }
    }
    const auto ready = kernel.native_udp_executor().readiness(kernel.native_udp(), wait.endpoint);
    if (!ready || !ready.value().may_wait(ready.value().receive.sequence, ready.value().executor.readiness_sequence))
    {
        return complete_linux_udp_receive(kernel, object, linux_udp_receive_errno<profile>(lu::UdpErrno::e_io));
    }
    wait.observed_receive = ready.value().receive.sequence;
    wait.observed_executor = ready.value().executor.readiness_sequence;
    const auto ticket = kernel.scheduler().register_current_wait(sched::ThreadWaitReason::udp_receive, wait.endpoint);
    if (!ticket)
    {
        return complete_linux_udp_receive(kernel, object, linux_udp_receive_status<profile>(ticket.status()));
    }
    wait.ticket = ticket.value(); // A failed origin rearm still owns the newer scheduler ticket.
    auto after = *wait.binding;
    after.ticket = wait.ticket;
    if (auto status = syscall_origins.rearm_linux_udp_receive(*wait.capture, thread.native_frame, *wait.binding, after);
        !status)
    {
        return fail(status);
    }
    wait.binding = after;
    if (auto status = linux_udp_receive_post_arm(kernel, wait); !status)
    {
        return fail(status);
    }
    return {};
}

[[maybe_unused]] Status scan_linux_udp_receives(Kernel& kernel)
{
    // Network service state (net/service_gate.hpp).
    const net::ServiceScope net_service;
    if (auto status = notify_udp_receives(kernel); !status)
    {
        return status;
    }
    if (!linux_receivers)
    {
        return {};
    }
    for (const auto& entry : linux_udp_receive_waits)
    {
        if (!entry.pid || !entry.object.pool)
        {
            continue; // Discoverable allocation reservation.
        }
        const auto object = entry.object;
        auto resolved = linux_udp_receive_objects.resolve(object);
        if (!resolved)
        {
            return linux_udp_receive_invariant(resolved.status());
        }
        auto& wait = *resolved.value();
        auto fail = [&](Status status)
        {
            static_cast<void>(linux_udp_receive_invariant(status));
            static_cast<void>(retire_linux_udp_receive(kernel, object, LinuxUdpReceiveRetirement::rollback));
            return status;
        };
        if (wait.pid != entry.pid || wait.tid != entry.tid || wait.phase == LinuxUdpReceivePhase::taken)
        {
            return fail(Status::fault("Linux UDP receive scan membership changed"));
        }
        if (wait.phase == LinuxUdpReceivePhase::object_staged)
        {
            continue;
        }
        const auto* process = kernel.scheduler().find(wait.pid);
        const auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
        const auto snapshot = process && thread ? kernel.scheduler().wait_snapshot(*process, *thread)
                                                : sched::SchedulerState::WaitSnapshot{};
        if (!snapshot.live())
        {
            if (auto status = retire_linux_udp_receive(kernel, object, LinuxUdpReceiveRetirement::process_exit);
                !status)
            {
                return status;
            }
            continue;
        }
        // A retry deadline may have made the same ticket ready since the scan.
        if (!wait.capture || !wait.binding || *wait.binding != linux_udp_receive_binding(object, wait)
            || !syscall_origins.validate_linux_udp_receive(*wait.capture, thread->native_frame, *wait.binding))
        {
            return fail(Status::denied("Linux UDP receive scan lost current captured owner"));
        }
        if (wait.phase == LinuxUdpReceivePhase::published && snapshot.active)
        {
            // Readiness is the queue's business (notify_udp_receives); a pass
            // still notices a description that became nonblocking or closed.
            const auto* description = kernel.scheduler().open_description(wait.retained_description);
            if (udp_receive_rescan || !description || !linux_udp_installed(kernel, wait)
                || (description->flags & posix::o_NONBLOCK))
            {
                if (auto status = linux_udp_receive_post_arm(kernel, wait); !status)
                {
                    return fail(status);
                }
            }
        }
    }
    return {};
}

bool udp_executor_wake_owed(Kernel& kernel, bool credit)
{
    const auto state = kernel.native_udp_executor().state();
    const bool failed = state.failed || !kernel.native_udp().status();
    return failed != udp_executor_failed_seen
           || (credit && state.can_transmit() && state.credit_sequence != udp_credit_seen);
}

Status service_udp_receives(Kernel& kernel, bool review)
{
    const net::ServiceScope net;
    // A failed enlistment needs a rescan only when readiness could have changed.
    if (!review
        && !(udp_receive_rescan && (kernel.native_udp().changes_pending() || udp_executor_wake_owed(kernel, true))))
    {
        return notify_udp_receives(kernel);
    }
    if (native_receivers)
    {
        if (auto status = scan_native_udp_receives(kernel); !status)
        {
            return status;
        }
    }
    if (linux_receivers)
    {
        return scan_linux_udp_receives(kernel);
    }
    return native_receivers ? Status{} : notify_udp_receives(kernel);
}

Status notify_udp_receives(Kernel& kernel)
{
    const net::ServiceScope net_service;
    const auto state = kernel.native_udp_executor().state();
    const bool failed = state.failed || !kernel.native_udp().status();
    const bool all = failed != udp_executor_failed_seen;
    const bool credit = state.can_transmit() && state.credit_sequence != udp_credit_seen;
    if (!all && !credit && !kernel.native_udp().changes_pending())
    {
        if (!native_receivers && !linux_receivers)
        {
            udp_receive_rescan = false;
        }
        return {};
    }
#ifdef OK_SERVICE_POINT
    OK_SERVICE_POINT(udp);
#endif
    udp_credit_seen = state.credit_sequence;
    udp_executor_failed_seen = failed;
    Status failure{};
    const auto evaluate = [&](sched::WaitTicket ticket) -> bool
    {
        if (!failure)
        {
            return false;
        }
        auto* thread = kernel.scheduler().find_thread(ticket.owner, ticket.thread);
        if (!thread)
        {
            return true;
        }
        if (native_receivers)
        {
            const auto object = thread_wait_object(native_udp_receive_waits, *thread);
            if (object.pool)
            {
                auto resolved = native_udp_receive_objects.resolve(object);
                if (!resolved || resolved.value()->ticket != ticket)
                {
                    return true;
                }
                const auto& wait = *resolved.value();
                if (wait.phase != NativeUdpOwnerPhase::published)
                {
                    return true;
                }
                auto evaluated = evaluate_native_udp_receive(kernel, wait);
                if (!evaluated)
                {
                    failure = evaluated.status();
                    return false;
                }
                return evaluated.value();
            }
        }
        if (linux_receivers)
        {
            const auto object = thread_wait_object(linux_udp_receive_waits, *thread);
            if (object.pool)
            {
                auto resolved = linux_udp_receive_objects.resolve(object);
                if (!resolved || resolved.value()->ticket != ticket)
                {
                    return true;
                }
                const auto& wait = *resolved.value();
                if (wait.phase != LinuxUdpReceivePhase::published)
                {
                    return true;
                }
                ++udp_wait_counters.evaluated;
                if (auto status = linux_udp_receive_post_arm(kernel, wait); !status)
                {
                    failure = status;
                    return false;
                }
                return !kernel.scheduler().wait_pending(ticket);
            }
        }
        // Not a receive wait (none other enlists here): drop it.
        return true;
    };
    // Every poll watches its socket for errors, including output-only polls.
    auto& scheduler = kernel.scheduler();
    const auto source = interrupt::event_wake_source(interrupt::EventSource::network);
    kernel.native_udp().take_changed(
        [&](u32 handle)
        {
            if (!all)
            {
                if (native_receivers || linux_receivers)
                {
                    udp_receive_queue(handle).notify(scheduler, evaluate);
                }
                scheduler.wake_waiters(sched::ThreadWaitReason::udp_receive, udp_poll_channel(handle), source);
            }
        }
    );
    if (all)
    {
        for (auto& queue : udp_receive_queues)
        {
            queue.notify(scheduler, evaluate);
        }
        const auto executor_source = kernel.native_udp_executor().readiness_source();
        for (u32 slot = 1; slot <= udp_receive_queues.size(); ++slot)
        {
            scheduler.wake_waiters(sched::ThreadWaitReason::udp_receive, udp_poll_channel(slot), executor_source);
        }
    }
    else if (credit)
    {
        scheduler.wake_waiters(
            sched::ThreadWaitReason::udp_receive,
            udp_credit_channel,
            kernel.native_udp_executor().readiness_source()
        );
    }
    // Tickets can outlive the last receiver. Enlistment prunes them.
    if (!native_receivers && !linux_receivers)
    {
        udp_receive_rescan = false;
    }
    return failure;
}

i64 native_udp_call(
    Kernel& kernel,
    sched::ProcessControlBlock* process,
    sched::ThreadControlBlock* caller,
    hw::AddressSpace& space,
    syscall::Number number,
    const std::array<uptr, 6>& a,
    bool& complete
)
{
    // Network service state (net/service_gate.hpp).
    net::ServiceScope net_service{net::ServiceScope::Access::update};
    using N = syscall::Number;
    // Native UAPI numbers and sockaddr layout are not Linux ABI values on
    // the ten supported targets. A Linux decoder must be added separately.
    if (process->resources().personality != Personality::native)
    {
        return -38;
    }
    static_assert(sizeof(ok_sockaddr_in) == 16 && sizeof(ok_sockaddr_in6) == 28);
    auto address_from_user = [&](u64 pointer, u64 length) -> Result<ok_sockaddr_in>
    {
        if (length != sizeof(ok_sockaddr_in))
        {
            return Status::invalid_argument("native UDP address must be sixteen bytes");
        }
        ok_sockaddr_in address{};
        if (!uaccess::copy_from_user(space, &address, pointer, sizeof(address)))
        {
            return Status::fault("native UDP address is unreadable");
        }
        if (address.family != OK_AF_INET)
        {
            return Status::invalid_argument("native UDP requires AF_INET");
        }
        for (auto byte : address.reserved)
        {
            if (byte)
            {
                return Status::invalid_argument("native UDP address has nonzero reserved bytes");
            }
        }
        return address;
    };

    // Exact native records: an IPv6 socket takes only a 28-byte AF_INET6 one.
    // A mapped address is EINVAL for bind and ENETUNREACH for sendto (v6-only).
    struct Endpoint6
    {
        net::IpAddress address{};
        u16 port{};
        i64 error{};
    };

    auto ipv6_from_user = [&](u64 pointer, u64 length, i64 mapped) -> Endpoint6
    {
        if (length != sizeof(ok_sockaddr_in6))
        {
            return {.error = -OK_EINVAL};
        }
        ok_sockaddr_in6 address{};
        if (!uaccess::copy_from_user(space, &address, pointer, sizeof(address)))
        {
            return {.error = -OK_EFAULT};
        }
        if (address.family != OK_AF_INET6)
        {
            return {.error = -OK_EAFNOSUPPORT};
        }
        net::wire::Ipv6 bytes{};
        for (usize at = 0; at < bytes.size(); ++at)
        {
            bytes[at] = address.address[at];
        }
        if (net::wire::ipv4_mapped(bytes))
        {
            return {.error = mapped};
        }
        return {bytes, static_cast<u16>((u16{address.port_be[0]} << 8) | address.port_be[1]), 0};
    };
    if (number == N::socket)
    {
        constexpr u64 allowed = OK_SOCK_DGRAM | OK_SOCK_NONBLOCK | OK_SOCK_CLOEXEC;
        if ((a[0] != OK_AF_INET && a[0] != OK_AF_INET6) || (a[1] & ~allowed) || (a[1] & OK_SOCK_DGRAM) != OK_SOCK_DGRAM
            || (a[2] != 0 && a[2] != OK_IPPROTO_UDP))
        {
            return -22;
        }
        if (auto status = kernel.native_udp_executor().status(); !status)
        {
            return error(status);
        }
        if (!kernel.native_udp().configured())
        {
            if (auto status = kernel.activate_network(); !status && a[0] != OK_AF_INET)
            {
                return error(status);
            }
        }
        auto opened = kernel.native_udp().open(
            a[0] == OK_AF_INET6 ? net::Family::ipv6 : net::Family::ipv4,
            process->credentials().euid
        );
        if (!opened)
        {
            return error(opened.status());
        }
        auto fd = kernel.posix().install_native_udp(
            opened.value(),
            (a[1] & OK_SOCK_CLOEXEC) != 0,
            (a[1] & OK_SOCK_NONBLOCK) != 0
        );
        if (!fd)
        {
            static_cast<void>(kernel.native_udp().close(opened.value()));
            return error(fd.status());
        }
        return fd.value();
    }
    if (a[0] > static_cast<u64>(__INT32_MAX__))
    {
        return -9;
    }
    auto pin = kernel.scheduler().pin_descriptor(process->resources(), static_cast<i32>(a[0]), true);
    if (!pin || !pin->native_udp_handle)
    {
        return -9;
    }
    const Result<u32> handle = pin->native_udp_handle;
    const bool ipv6 = handle && native_udp_ipv6(kernel, handle.value());
    // Ports below 1024 are euid 0's (Linux CAP_NET_BIND_SERVICE).
    const bool privileged = process->credentials().euid == 0;
    if (number == N::bind && ipv6)
    {
        const auto local = ipv6_from_user(a[1], a[2], -OK_EINVAL);
        if (local.error)
        {
            return local.error;
        }
        if (local.port && local.port < 1024 && !privileged)
        {
            return -OK_EACCES;
        }
        return error(kernel.native_udp().bind(handle.value(), local.address, local.port));
    }
    if (number == N::bind)
    {
        auto address = address_from_user(a[1], a[2]);
        if (!address)
        {
            return error(address.status());
        }
        const auto port = static_cast<u16>((u16{address.value().port_be[0]} << 8) | address.value().port_be[1]);
        const net::wire::Ipv4 local{
            address.value().address[0],
            address.value().address[1],
            address.value().address[2],
            address.value().address[3]
        };
        if (port && port < 1024 && !privileged)
        {
            return -OK_EACCES;
        }
        return error(
            port ? kernel.native_udp().bind(handle.value(), local, port)
                 : kernel.native_udp().bind_ephemeral(handle.value(), local)
        );
    }
    if (number == N::sendto)
    {
        if (a[3])
        {
            return -22;
        }
        if (auto status = kernel.native_udp_executor().status(); !status)
        {
            return error(status);
        }
        if (a[2] > net::NativeUdpService::datagram_capacity)
        {
            return -90;
        }
        net::IpAddress destination{};
        u16 port{};
        if (ipv6)
        {
            const auto peer = ipv6_from_user(a[4], a[5], -OK_ENETUNREACH);
            if (peer.error)
            {
                return peer.error;
            }
            destination = peer.address;
            port = peer.port;
        }
        else
        {
            auto address = address_from_user(a[4], a[5]);
            if (!address)
            {
                return error(address.status());
            }
            port = static_cast<u16>((u16{address.value().port_be[0]} << 8) | address.value().port_be[1]);
            destination = net::wire::Ipv4{
                address.value().address[0],
                address.value().address[1],
                address.value().address[2],
                address.value().address[3]
            };
        }
        net::NativeUdpService::Transfer::Buffer fallback;
        net::NativeUdpService::Transfer transfer{kernel.native_udp(), fallback};
        const auto payload = transfer.send_buffer();
        if (!uaccess::copy_from_user(space, payload.data(), a[1], static_cast<usize>(a[2])))
        {
            return -14;
        }
        std::array<std::byte, net::NativeUdpService::frame_capacity> frame;
        auto length = transfer.send(handle.value(), destination, port, static_cast<usize>(a[2]), frame);
        if (!length)
        {
            return error(length.status());
        }
        // Already delivered locally or held for neighbour resolution.
        if (!length.value())
        {
            if (destination.loopback())
            {
                if (auto status = settle_local_udp(kernel, net_service); !status)
                {
                    return error(native_udp_receive_invariant(status));
                }
            }
            return static_cast<i64>(a[2]);
        }
        // Try-transmit: a frame the NIC cannot take now waits in the kernel's
        // backlog; a full backlog is ENOBUFS (spec 4.13). Linux would count
        // that drop and report success unless IP_RECVERR is set.
        if (auto status = kernel.transmit_datagram({frame.data(), length.value()}); !status)
        {
            return status.code() == StatusCode::no_space ? -OK_ENOBUFS : error(status);
        }
        return static_cast<i64>(a[2]);
    }
    if (a[3])
    {
        return -22; // MSG_TRUNC and all other receive flags are unsupported.
    }
    if (!!a[4] != !!a[5])
    {
        return -22;
    }
    u32 address_capacity{};
    if (a[4])
    {
        if (!uaccess::copy_from_user(space, &address_capacity, a[5], sizeof(address_capacity)))
        {
            return -14;
        }
        const usize name_size = ipv6 ? sizeof(ok_sockaddr_in6) : sizeof(ok_sockaddr_in);
        if (address_capacity < name_size)
        {
            return -22;
        }
        if (!uaccess::user_range(space, a[4], name_size, true)
            || !uaccess::user_range(space, a[5], sizeof(address_capacity), true))
        {
            return -14;
        }
    }
    const SyscallOrigins::NativeUdpReceiveRequest
        request{static_cast<i32>(a[0]), a[1], a[2], a[3], a[4], a[5], address_capacity};
    bool local{};
    const auto result = begin_native_udp_receive(kernel, *process, *caller, pin, request, complete, local);
    if (complete && local)
    {
        if (auto status = settle_local_udp(kernel, net_service); !status)
        {
            return error(native_udp_receive_invariant(status));
        }
    }
    return result;
}
} // namespace runtime_detail
} // namespace ok::user::native
