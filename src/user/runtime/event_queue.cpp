// /dev/events (docs/modules/event-queue.md): one call submits operations,
// collects their answers and sleeps for the next one. ok/event/queue.hpp keeps
// the operations; this file runs their attempts, always on a thread of the
// owning process, and links them to the providers' wait channels.
//
// An attempt is the same nonblocking step a system call makes. An operation
// with nothing to do is registered in the queue's interest set, a hidden epoll
// description, so each provider announces it exactly as it does for epoll. The
// announcement only makes the operation due; its next attempt decides.
#include "ok/event/node.hpp"
#include "ok/event/queue.hpp"
#include "ok/fs/module_file_table.hpp"
#include "private.hpp"
#include "step_lock.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace
{
using event::Operation;
using event::OperationQueue;
using QueueLock = smp::FineLock<smp::LockRank::event_queue>;
using QueueGuard = QueueLock::Guard;
using RegistryLock = smp::FineLock<smp::LockRank::event_queues>;
using RegistryGuard = RegistryLock::Guard;

constexpr u64 never = ~u64{0};
constexpr usize queue_capacity = 24;
constexpr usize process_queues = 8;
// A turn is bounded so that one call cannot keep a CPU: then EQ_AGAIN.
constexpr usize turn_attempts = 32;
constexpr usize turn_bytes = 256 * 1024;
constexpr u32 turn_rounds = 8;
// A stream without a wait channel (it has no endpoint) is looked at again.
constexpr u64 unwatched_retry_ns = 10'000'000;

// Linux epoll bits, which the interest set registers.
constexpr u32 epoll_in = 1, epoll_out = 4, epoll_rdhup = 0x2000;

// The one thread that takes answers, from its claim until its call returns.
struct Reader
{
    u64 tid{};
    sched::WaitTicket ticket{};
    bool asleep{};
    bool admitted{}; // This call submitted something: it cannot fail any more.
    u32 capacity{};
    uptr output{};
    u64 until{}, deadline{};
};

struct Queue
{
    QueueLock lock{}; // Guards the table and the reader. A leaf.
    OperationQueue table{};
    Reader reader{};
    sched::SchedulerState* scheduler{};
    const sched::ProcessResources* owner{};
    sched::DesktopHandle set{};
    u16 interest{sched::invalid_description};
    std::atomic<bool> timers{}; // A timerfd was watched: its set needs sampling.
    bool accept_owed{};         // The last reader left with an accept due but untried.

    [[nodiscard]] u64 key() const
    {
        return sched::epoll_wait_key(set);
    }

    // Under `lock`: whether the reader has something to do before `deadline`.
    [[nodiscard]] bool due() const
    {
        return table.has_answers() || table.has_ready() || table.has_accepts() || table.kicked() || table.drained();
    }
};

static_assert(sizeof(Queue) <= sched::FilePages::page_size);

// Which queues exist, for a closing descriptor and an interrupted sleep. Its
// lock comes before a queue's.
constinit RegistryLock registry_lock{};
constinit std::array<Queue*, queue_capacity> registry{};
constinit std::atomic<u32> queue_count{};

Queue* queue_of(const ModuleFile& file)
{
    return static_cast<Queue*>(__atomic_load_n(&file.private_data, __ATOMIC_ACQUIRE));
}

void wake(Queue& queue)
{
    queue.scheduler->wake_waiters(sched::ThreadWaitReason::device_read, queue.key());
}

// Wakes a reader that sleeps although it has something to do. A reader marks
// itself asleep before it looks for the last time, under the same lock.
void notify(Queue& queue)
{
    bool wanted{};
    {
        const QueueGuard guard(queue.lock);
        wanted = queue.reader.asleep && (queue.due() || queue.table.due() < queue.reader.deadline);
    }
    if (wanted)
    {
        wake(queue);
    }
}

void discard(Queue* queue)
{
    if (queue->interest != sched::invalid_description)
    {
        const auto key = queue->key();
        auto& scheduler = *queue->scheduler;
        if (auto status = scheduler.release_description(queue->interest); !status)
        {
            fail_runtime(status);
        }
        // A thread that slept on the queue finds its descriptor gone.
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, key);
    }
    sched::release_file_page(&page_pool, queue);
}

class Node final : public ModuleFileOperations
{
public:
    void release(ModuleFile& file) override
    {
        auto* queue = queue_of(file);
        if (!queue)
        {
            return;
        }
        {
            const RegistryGuard guard(registry_lock);
            for (auto& entry : registry)
            {
                if (entry == queue)
                {
                    entry = nullptr;
                    queue_count.fetch_sub(1, std::memory_order_relaxed);
                }
            }
        }
        discard(queue);
    }

    // Nothing announces a queue's answers to another poller yet.
    u32 poll(ModuleFile&, const ModuleCall*) override
    {
        return module_poll_err;
    }
};

constinit Node node{};

// ---- User records ----------------------------------------------------------

template <class T>
bool load(const hw::AddressSpace& space, uptr address, T& value)
{
    return uaccess::copy_from_user(space, &value, address, sizeof(T)).ok();
}

// The common head of a control record: 0, or the call's error.
template <class T>
i64 load_record(const hw::AddressSpace& space, uptr address, T& value)
{
    if (address % 8)
    {
        return -OK_EINVAL;
    }
    if (!load(space, address, value))
    {
        return -OK_EFAULT;
    }
    if (value.h.size != sizeof(T) || value.h.flags)
    {
        return -OK_EINVAL;
    }
    return value.h.version == EQ_VERSION ? 0 : -OK_EOPNOTSUPP;
}

bool user_word(u64 value)
{
    return value <= ~uptr{0};
}

// ---- Attempts --------------------------------------------------------------

struct Turn
{
    Kernel& kernel;
    sched::ProcessControlBlock& process;
    Queue& queue;
    const hw::AddressSpace& space;
    u64 now{};
    bool timed_out{};
    bool linked{};
    usize attempts{turn_attempts};
    usize bytes{turn_bytes};

    void settle(Operation& item, i64 result) const
    {
        const QueueGuard guard(queue.lock);
        queue.table.finish(item, result);
    }

    // Nothing to do yet: the provider's next announcement brings the operation
    // back. A new link starts out announced, which gives the attempt that
    // closes the gap between the last look and the link.
    void park(Operation& item, const sched::PinnedDescription& pin, u32 events)
    {
        u64 channel{}, retry{};
        if (pin->native_tcp_handle)
        {
            // The caller holds the network service gate.
            channel = kernel.native_tcp_waits().poll_channel(pin->native_tcp_handle).value_or(0);
            retry = channel ? 0 : now + unwatched_retry_ns;
        }
        if (!item.watched)
        {
            const auto registration =
                kernel.scheduler()
                    .epoll_control(queue.interest, 1, pin.id(), item.index, events, item.request.id, channel);
            if (!registration)
            {
                return settle(item, -OK_ENOMEM);
            }
            item.watched = true;
            linked = true;
        }
        const QueueGuard guard(queue.lock);
        queue.table.park(item, now, retry);
    }
};

// Delivers what a loopback stream holds for its peer.
Status pump(Kernel& kernel)
{
    auto& service = kernel.native_tcp();
    auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer) { return kernel.native_tcp_iss(local, peer); };
    return service.endpoints().loopback(service.now(), iss);
}

struct StreamStep
{
    i64 result{};
    bool blocked{}, local{};
};

// One receive or send on a stream, as TcpImmediateRuntime::transfer makes it
// for a single vector: bytes that moved are the answer.
StreamStep move_stream(Turn& turn, const Operation& item, net::TcpStreamHandle handle)
{
    auto& service = turn.kernel.native_tcp();
    const bool send = item.request.op == EQ_SEND;
    const auto stream = service.transfer_endpoint(handle);
    if (!stream)
    {
        return {error(stream.status())};
    }
    if (!stream.value() || stream.value()->kind != net::tcp::HandleKind::connection)
    {
        return {send ? -OK_EPIPE : -OK_ENOTCONN};
    }
    const auto endpoint = *stream.value();
    if (auto status = pump(turn.kernel); !status)
    {
        return {error(status)};
    }
    const usize size = item.request.len < EQ_MAX_BYTES ? item.request.len : EQ_MAX_BYTES;
    const auto base = static_cast<uptr>(item.request.addr);
    usize done{};
    Status status{};
    u32 semantic{};
    bool local{};
    while (done < size)
    {
        const auto state = service.endpoints().transfer_state(endpoint);
        if (!state || state.value().terminal)
        {
            status = state ? Status::io_error("TCP endpoint retired") : state.status();
            break;
        }
        const auto ready = TcpImmediateRuntime::transfer_ready(
            service,
            handle,
            state.value(),
            {},
            {.send = send, .done = done},
            semantic
        );
        if (!ready || !ready.value())
        {
            status = ready ? Status{} : ready.status();
            break;
        }
        const uptr address = base + done;
        const auto moved =
            send ? service.endpoints().transfer<true>(
                       endpoint,
                       size - done,
                       0,
                       false,
                       [&](std::span<std::byte> first, std::span<std::byte> tail) -> Status
                       {
                           auto copied = uaccess::copy_from_user(turn.space, first.data(), address, first.size());
                           return !copied || tail.empty() ? copied
                                                          : uaccess::copy_from_user(
                                                                turn.space,
                                                                tail.data(),
                                                                address + first.size(),
                                                                tail.size()
                                                            );
                       }
                   )
                 : service.endpoints().transfer<false>(
                       endpoint,
                       size - done,
                       0,
                       false,
                       [&](net::wire::Bytes first, net::wire::Bytes tail) -> Status
                       {
                           auto copied = uaccess::copy_to_user(turn.space, address, first.data(), first.size());
                           return !copied || tail.empty() ? copied
                                                          : uaccess::copy_to_user(
                                                                turn.space,
                                                                address + first.size(),
                                                                tail.data(),
                                                                tail.size()
                                                            );
                       }
                   );
        if (!moved || !moved.value())
        {
            status = moved ? Status{} : moved.status();
            break;
        }
        done += moved.value();
        local = state.value().local;
        if (local)
        {
            if (status = pump(turn.kernel); !status)
            {
                break;
            }
        }
    }
    turn.bytes -= done < turn.bytes ? done : turn.bytes;
    if (auto told = turn.kernel.native_tcp_waits().notify_changed(); !told)
    {
        fail_runtime(told);
    }
    if (done || status)
    {
        return {static_cast<i64>(done), false, local};
    }
    if (semantic)
    {
        return {-static_cast<i64>(semantic)};
    }
    return {error(status), status.code() == StatusCode::would_block};
}

void attempt_stream(Turn& turn, Operation& item, const sched::PinnedDescription& pin)
{
    net::ServiceScope service{net::ServiceScope::Access::update};
    auto& tcp = turn.kernel.native_tcp();
    const auto before = tcp.endpoints().next_deadline();
    const auto step = move_stream(turn, item, pin->native_tcp_handle);
    if (step.blocked)
    {
        return turn.park(item, pin, item.request.op == EQ_SEND ? epoll_out : epoll_in | epoll_rdhup);
    }
    if (step.local && !tcp.pending_closes())
    {
        // Everything arrived and no timer came nearer: CPU 0 has nothing to do.
        const auto next = tcp.endpoints().next_deadline();
        if (next == never || (before && next >= before && next > tcp.now()))
        {
            service.settled();
        }
    }
    turn.settle(item, step.result);
}

// Descriptions whose provider announces every change.
bool watchable(const sched::OpenFileDescription& open)
{
    using Kind = sched::DesktopKind;
    if (open.flags & posix::o_PATH)
    {
        return false;
    }
    if (open.module_file)
    {
        const auto device = open.node ? open.node->module_device() : fs::ModuleDevice{};
        return (device.major == fs::window_major && device.minor == fs::window_minor)
               || (device.major == fs::audio_major && device.minor == fs::audio_minor);
    }
    if (open.child_events || (open.node && display_node_wait_key(open.node->display_node())))
    {
        return true;
    }
    return open.native_tcp_handle || open.native_udp_handle || open.pty_endpoint || open.route.socket
           || open.unix_endpoint || open.unix_write_pipe != sched::invalid_description
           || open.pipe != sched::invalid_description || open.desktop.kind == Kind::eventfd
           || open.desktop.kind == Kind::timerfd || open.desktop.kind == Kind::mqueue
           || open.desktop.kind == Kind::inotify;
}

// Queue ioctls run in a driver call window. Only the seat and the child
// list need the kernel lock, never the queue lock or a provider gate.
Result<posix::DescriptorReadiness> sample_watch(Turn& turn, u16 id, const sched::PollSource& source, u32 events)
{
    // Native Unix streams report a broken write side even on an input watch.
    if ((source.unix_endpoint || source.unix_write_pipe != sched::invalid_description)
        && turn.process.resources().personality == sched::UserPersonality::native)
    {
        return turn.kernel.posix().poll_description<posix::ReadinessPolicy::native>(
            id,
            static_cast<posix::ReadyEvents>(events)
        );
    }
    StepLock lock;
    if (source.child_events || source.display.kind != fs::DisplayNodeKind::none)
    {
        lock.take();
        if (turn.timed_out && source.display.kind == fs::DisplayNodeKind::display)
        {
            display_poll_timeout(turn.kernel, turn.now);
        }
    }
    return watched_description_readiness(
        turn.kernel,
        turn.process.pid(),
        id,
        source,
        static_cast<posix::ReadyEvents>(events)
    );
}

void attempt_watch(Turn& turn, Operation& item, const sched::PinnedDescription& pin)
{
    using Events = posix::ReadyEvents;
    if (!watchable(*pin.get()))
    {
        return turn.settle(item, -OK_EOPNOTSUPP);
    }
    // The state of a stream and its channel are read together.
    std::optional<net::ServiceScope> service;
    if (pin->native_tcp_handle)
    {
        service.emplace();
    }
    const auto wanted = item.request.aux;
    const auto events =
        (wanted & EQ_IN ? epoll_in : 0) | (wanted & EQ_OUT ? epoll_out : 0) | (wanted & EQ_RDHUP ? epoll_rdhup : 0);
    const auto source = turn.kernel.scheduler().poll_source(pin.id());
    if (!source)
    {
        return turn.settle(item, -OK_EBADF);
    }
    const auto ready = sample_watch(turn, pin.id(), *source, events);
    if (!ready)
    {
        return turn.settle(item, error(ready.status()));
    }
    const auto found = ready.value().events;
    const auto has = [&](Events bit) { return (found & bit) != Events::none; };
    if (has(Events::invalid))
    {
        return turn.settle(item, -OK_EBADF);
    }
    i64 mask = (has(Events::readable) ? EQ_IN : 0) | (has(Events::writable) ? EQ_OUT : 0)
               | (has(Events::read_hangup) ? EQ_RDHUP : 0) | (has(Events::hangup) ? EQ_HUP : 0)
               | (has(Events::error) ? EQ_ERR : 0);
    // Providers may report more than they were asked for.
    mask &= wanted | EQ_HUP | EQ_ERR;
    if (mask)
    {
        return turn.settle(item, mask);
    }
    if (pin->desktop.kind == sched::DesktopKind::timerfd)
    {
        turn.queue.timers.store(true, std::memory_order_release);
    }
    turn.park(item, pin, events);
}

// The descriptor the operation named, if it is still that one. Operations keep
// no reference on it: a close must send its FIN and end them.
std::optional<sched::PinnedDescription> target_of(Turn& turn, Operation& item)
{
    u64 installation{};
    auto pin = turn.kernel.scheduler()
                   .pin_descriptor(turn.process.resources(), item.request.fd, true, item.description, &installation);
    if (!pin || installation != item.installation)
    {
        turn.settle(item, -OK_EBADF);
        return {};
    }
    if (item.request.op != EQ_WATCH && !pin->native_tcp_handle)
    {
        // A connected UNIX stream is a pair of pipes.
        const bool socket = pin->native_udp_handle || pin->unix_endpoint || pin->route.socket
                            || pin->unix_write_pipe != sched::invalid_description;
        turn.settle(item, socket ? -OK_EOPNOTSUPP : -OK_ENOTSOCK);
        return {};
    }
    return pin;
}

// Attempts what is due except accepts. True if the turn's budget ended it.
// Busy streams leave one attempt to an accept that `reads` may deliver.
bool drive(Turn& turn, bool reads)
{
    while (true)
    {
        Operation* item{};
        {
            const QueueGuard guard(turn.queue.lock);
            const usize kept = reads && turn.queue.accept_owed && turn.queue.table.has_accepts();
            if (turn.attempts <= kept || !turn.bytes)
            {
                return turn.queue.table.has_ready();
            }
            item = turn.queue.table.begin(turn.now, false);
        }
        if (!item)
        {
            return false;
        }
        --turn.attempts;
        if (const auto pin = target_of(turn, *item))
        {
            item->request.op == EQ_WATCH ? attempt_watch(turn, *item, *pin) : attempt_stream(turn, *item, *pin);
        }
    }
}

enum class Delivery : u8
{
    none, // The operation was answered with an error, or still waits.
    delivered,
    fault,
};

// An accepted connection becomes visible only with its answer in the caller's
// memory: nobody can hold a descriptor it was never told about. Until then the
// child stays in the backlog.
Delivery attempt_accept(Turn& turn, Operation& item, uptr output)
{
    const auto pin = target_of(turn, item);
    if (!pin)
    {
        return Delivery::none;
    }
    const net::ServiceScope service{net::ServiceScope::Access::update};
    if (auto status = pump(turn.kernel); !status)
    {
        turn.settle(item, error(status));
        return Delivery::none;
    }
    // The number may name something else by now.
    const auto refusal = [&](const Status& status) -> i64
    {
        return turn.process.resources().installed(item.request.fd, item.description, item.installation) ? error(status)
                                                                                                        : -OK_EBADF;
    };
    auto begun = turn.kernel.native_tcp_operations().begin_accept(turn.process.pid(), item.request.fd, true, true);
    if (!begun)
    {
        turn.settle(item, refusal(begun.status()));
        return Delivery::none;
    }
    auto& operation = begun.value();
    auto outcome = Delivery::none;
    std::optional<i64> answer;
    if (!operation.from(item.description, item.installation))
    {
        answer = -OK_EBADF;
    }
    else if (auto status = operation.prepare_child(); !status)
    {
        if (status.code() != StatusCode::would_block)
        {
            answer = refusal(status);
        }
    }
    else
    {
        const eq_result record{item.request.id, item.request.user_data, operation.descriptor(), 0, 0};
        if (!uaccess::copy_to_user(turn.space, output, &record, sizeof(record)))
        {
            outcome = Delivery::fault;
        }
        else if (const auto fd = operation.commit(); fd)
        {
            answer = fd.value();
            outcome = Delivery::delivered;
        }
        else
        {
            answer = refusal(fd.status());
        }
    }
    if (auto status = operation.retire(); !status)
    {
        fail_runtime(status);
    }
    if (auto status = turn.kernel.native_tcp_waits().notify_changed(); !status)
    {
        fail_runtime(status);
    }
    if (answer)
    {
        turn.settle(item, *answer);
    }
    else if (outcome == Delivery::fault)
    {
        const QueueGuard guard(turn.queue.lock);
        turn.queue.table.defer(item);
    }
    else
    {
        turn.park(item, *pin, epoll_in);
    }
    return outcome;
}

// ---- Delivery --------------------------------------------------------------

void take(Queue& queue, Operation& item)
{
    if (item.watched)
    {
        // The registration went with its target if that closed.
        static_cast<void>(queue.scheduler->epoll_control(queue.interest, 2, item.description, item.index, 0, 0));
    }
    const QueueGuard guard(queue.lock);
    queue.table.take(item);
}

// Only the reader delivers. The answers it copies stay in the queue until all
// of them arrived. Returns their number, or nothing if the array faulted.
std::optional<u32> deliver(Turn& turn, uptr output, u32 capacity)
{
    auto& queue = turn.queue;
    constexpr usize part = 8;
    std::array<eq_result, part> records{};
    u16 last = Operation::none;
    u32 count{};
    // Answers that always fill the array leave a place to an accept in time.
    u32 answers{};
    {
        const QueueGuard guard(queue.lock);
        if (!queue.table.has_answers() && !queue.table.has_accepts())
        {
            queue.accept_owed = false;
            return 0;
        }
        answers = capacity - (queue.accept_owed && queue.table.has_accepts());
    }
    while (count < answers)
    {
        usize filled{};
        {
            const QueueGuard guard(queue.lock);
            const usize room = answers - count < part ? answers - count : part;
            filled = queue.table.peek(std::span{records}.first(room), last);
        }
        if (!filled)
        {
            break;
        }
        if (!uaccess::copy_to_user(
                turn.space,
                output + count * sizeof(eq_result),
                records.data(),
                filled * sizeof(eq_result)
            ))
        {
            return {};
        }
        count += static_cast<u32>(filled);
    }
    for (u32 i = 0; i < count; ++i)
    {
        Operation* item{};
        {
            const QueueGuard guard(queue.lock);
            item = queue.table.oldest();
        }
        take(queue, *item);
    }
    while (count < capacity && turn.attempts)
    {
        Operation* item{};
        {
            const QueueGuard guard(queue.lock);
            item = queue.table.begin(turn.now, true);
        }
        if (!item)
        {
            break;
        }
        --turn.attempts;
        const auto outcome = attempt_accept(turn, *item, output + count * sizeof(eq_result));
        if (outcome == Delivery::fault)
        {
            return count ? std::optional<u32>{count} : std::nullopt;
        }
        if (outcome == Delivery::delivered)
        {
            take(queue, *item);
            ++count;
        }
    }
    const QueueGuard guard(queue.lock);
    queue.accept_owed = queue.table.has_accepts();
    return count;
}

// ---- Submission ------------------------------------------------------------

// 0, or why the whole batch is refused.
i64 check_shape(const eq_op& op)
{
    constexpr u32 known = EQ_LINK | EQ_MULTI | EQ_FIXED | EQ_POOL | EQ_NOSIGNAL;
    constexpr u32 watched = EQ_IN | EQ_OUT | EQ_RDHUP;
    if (op.op < EQ_WATCH || op.op > EQ_JOB || (op.flags & ~known))
    {
        return -OK_EINVAL;
    }
    if (!(event::supported_operations >> op.op & 1) || (op.flags & ~EQ_NOSIGNAL)
        || (op.op == EQ_WATCH && (op.aux & EQ_PRI)))
    {
        return -OK_EOPNOTSUPP;
    }
    const bool stream = op.op == EQ_RECV || op.op == EQ_SEND;
    if (op.offset || op.arg || (op.flags && op.op != EQ_SEND) || (!stream && (op.addr || op.len))
        || (op.op == EQ_WATCH ? op.aux & ~watched : op.aux))
    {
        return -OK_EINVAL;
    }
    return 0;
}

// Imports `count` operations and publishes all of them, or none.
i64 submit(Turn& turn, uptr input, u32 count)
{
    auto& queue = turn.queue;
    std::array<u16, EQ_MAX_BATCH> slots;
    const auto batch = std::span{slots}.first(count);
    {
        const QueueGuard guard(queue.lock);
        if (auto status = queue.table.reserve(batch); !status)
        {
            return error(status);
        }
    }
    i64 refused{};
    for (u32 i = 0; i < count && !refused; ++i)
    {
        // Reserved slots belong to this call; nothing else looks at them.
        auto& item = queue.table.at(batch[i]);
        if (!load(turn.space, input + i * sizeof(eq_op), item.request))
        {
            refused = -OK_EFAULT;
            break;
        }
        refused = check_shape(item.request);
        if (refused)
        {
            break;
        }
        // A bad target or buffer is that operation's own answer.
        if (!user_word(item.request.addr)
            || (item.request.len && !uaccess::user_bounds(static_cast<uptr>(item.request.addr), item.request.len)))
        {
            item.result = -OK_EFAULT;
            continue;
        }
        // Admission records identity only. The attempt pins and validates it.
        const auto& resources = turn.process.resources();
        const sched::FilesLock::Lock::Guard files(resources.files_lock.lock());
        const auto* slot = resources.files.entry(item.request.fd);
        if (!slot || !slot->used)
        {
            item.result = -OK_EBADF;
            continue;
        }
        item.description = slot->description;
        item.installation = slot->installation;
    }
    const QueueGuard guard(queue.lock);
    if (!refused)
    {
        if (auto status = queue.table.admit(batch); !status)
        {
            refused = error(status);
        }
    }
    if (refused)
    {
        queue.table.withdraw(batch);
    }
    return refused;
}

// ---- Waiting ---------------------------------------------------------------

// Epoll keeps caller-dependent providers on its scan list. Link the
// reader directly, then sample the level. A concurrent ADD wakes the set.
Result<bool> scan_watch(Turn& turn, const sched::EpollEntry& entry, sched::EpollTicket watch, sched::WaitTicket reader)
{
    auto& scheduler = turn.kernel.scheduler();
    const auto source = scheduler.poll_source(entry.description, watch);
    if (!source)
    {
        return false;
    }
    if (source->native_tcp_handle)
    {
        // On losing its endpoint a stream needs one attempt to set its retry.
        const QueueGuard guard(turn.queue.lock);
        return !turn.queue.table.retries(static_cast<u16>(entry.fd));
    }
    if (reader.generation)
    {
        using Reason = sched::ThreadWaitReason;
        const auto key = source->child_events  ? child_wait_key({.selector = -1})
                         : source->module_file ? module_file_wait_key(source->module_file)
                                               : display_node_wait_key(source->display);
        if (!scheduler.watch_channel(reader, source->child_events ? Reason::child : Reason::device_read, key))
        {
            return Status::no_memory("event queue wait channel");
        }
    }
    const auto ready = sample_watch(turn, entry.description, *source, entry.events);
    return !ready || (static_cast<u16>(ready.value().events) & (entry.events | OK_POLLERR | OK_POLLHUP));
}

// Turns the interest set's announcements into due operations. Returns the next
// expiry of a watched timerfd.
std::optional<u64> collect(Turn& turn, sched::WaitTicket reader = {})
{
    auto& queue = turn.queue;
    auto& scheduler = *queue.scheduler;
    u64 timer = never;
    if (queue.timers.load(std::memory_order_acquire))
    {
        if (const auto next = sample_epoll_timers(scheduler, queue.interest, queue.set.generation);
            next && next.value())
        {
            timer = next.value();
        }
    }
    sched::EpollCursor cursor{.delivery = true};
    do
    {
        sched::EpollSnapshot entries;
        const auto listed = scheduler.epoll_registrations(queue.interest, entries, &cursor);
        if (!listed || !listed.value())
        {
            break;
        }
        for (usize i = 0; i < listed.value(); ++i)
        {
            const auto& entry = entries[i];
            const auto ticket = entries.ticket(i);
            const auto slot = static_cast<u16>(entry.fd);
            if (ticket.scan)
            {
                const auto ready = scan_watch(turn, entry, ticket, reader);
                if (!ready)
                {
                    return {};
                }
                if (!ready.value())
                {
                    continue;
                }
            }
            {
                const QueueGuard guard(queue.lock);
                static_cast<void>(queue.table.announce(slot, entry.data));
            }
            if (!ticket.scan)
            {
                // A racing announcement changes the edge and stays queued.
                scheduler.epoll_finish(queue.interest, ticket, entry.edge, false, false, 0);
            }
        }
    } while (cursor.more);
    return timer;
}

// Puts the reader to sleep. False if there is something to do after all.
bool sleep(Turn& turn, sched::ThreadControlBlock& thread, sched::ModuleFileHandle file, i32 fd, bool& refused)
{
    auto& queue = turn.queue;
    auto& scheduler = turn.kernel.scheduler();
    const auto key = queue.key();
    auto ticket = scheduler.register_current_wait(sched::ThreadWaitReason::device_read, key);
    if (!ticket)
    {
        refused = true;
        return false;
    }
    u64 deadline{};
    {
        const QueueGuard guard(queue.lock);
        queue.reader.ticket = ticket.value();
        queue.reader.asleep = true;
        queue.reader.deadline = never; // Any new time wakes it until its own is known.
    }
    // Everything announced from here on completes the wait.
    const auto expiry = collect(turn, ticket.value());
    refused = !expiry;
    const auto timer = expiry.value_or(never);
    bool wanted{};
    {
        const QueueGuard guard(queue.lock);
        deadline = queue.reader.until < timer ? queue.reader.until : timer;
        deadline = queue.table.due() < deadline ? queue.table.due() : deadline;
        queue.reader.deadline = deadline;
        wanted = queue.due();
    }
    if (!wanted && !refused && deadline != never
        && !scheduler.arm_wait_deadline(ticket.value(), deadline, sched::DeadlineAction::retry)
        && scheduler.wait_pending(ticket.value()))
    {
        refused = true;
    }
    if (wanted || refused)
    {
        {
            const QueueGuard guard(queue.lock);
            queue.reader.asleep = false;
        }
        scheduler.cancel_current_wait(ticket.value());
        return false;
    }
    bind_module_wait(turn.process, thread, file, fd, ticket.value(), key);
    return true;
}

// ---- Requests --------------------------------------------------------------

struct Request
{
    Kernel& kernel;
    sched::ProcessControlBlock& process;
    const hw::AddressSpace& space;
    ModuleFile& file;
    sched::ModuleFileHandle handle;
    i32 fd;
    uptr argument;
};

i64 setup(const Request& request)
{
    eq_setup record{};
    if (const auto refused = load_record(request.space, request.argument, record))
    {
        return refused;
    }
    auto& resources = request.process.resources();
    if (!record.depth || record.depth > EQ_MAX_DEPTH || record.zero)
    {
        return -OK_EINVAL;
    }
    if (__atomic_load_n(&resources.event_queues_disabled, __ATOMIC_RELAXED))
    {
        return -OK_EPERM;
    }
    if (queue_of(request.file))
    {
        return -OK_EBUSY;
    }
    auto* queue = sched::acquire_file_page<Queue>(&page_pool);
    if (!queue)
    {
        return -OK_ENOMEM;
    }
    auto& scheduler = request.kernel.scheduler();
    queue->scheduler = &scheduler;
    queue->owner = &resources;
    if (auto status = queue->table.open(&page_pool, record.depth); !status)
    {
        discard(queue);
        return error(status);
    }
    const auto set = scheduler.create_desktop_object(sched::DesktopKind::epoll);
    if (!set)
    {
        discard(queue);
        return error(set.status());
    }
    const auto interest =
        scheduler.allocate_description({.used = true, .readable = true, .writable = true, .desktop = set.value()});
    if (!interest)
    {
        scheduler.discard_desktop_object(set.value());
        discard(queue);
        return error(interest.status());
    }
    // The queue's own reference: no descriptor names the set.
    if (auto status = scheduler.retain_description(interest.value()); !status)
    {
        scheduler.discard_description(interest.value());
        discard(queue);
        return error(status);
    }
    queue->set = set.value();
    queue->interest = interest.value();
    i64 refused{};
    {
        const RegistryGuard guard(registry_lock);
        Queue** free{};
        usize owned{};
        for (auto& entry : registry)
        {
            if (!entry)
            {
                free = &entry;
            }
            else
            {
                owned += entry->owner == &resources;
            }
        }
        if (queue_of(request.file))
        {
            refused = -OK_EBUSY;
        }
        else if (!free || owned >= process_queues)
        {
            refused = -OK_ENOSPC;
        }
        else
        {
            *free = queue;
            queue_count.fetch_add(1, std::memory_order_relaxed);
            __atomic_store_n(&request.file.private_data, static_cast<void*>(queue), __ATOMIC_RELEASE);
        }
    }
    if (refused)
    {
        discard(queue);
    }
    return refused;
}

i64 query(const Request& request, const Queue* queue)
{
    // Only the head is input.
    eq_prefix head{};
    if (request.argument % 8)
    {
        return -OK_EINVAL;
    }
    if (!load(request.space, request.argument, head))
    {
        return -OK_EFAULT;
    }
    if (head.size != sizeof(eq_info) || head.flags)
    {
        return -OK_EINVAL;
    }
    if (head.version != EQ_VERSION)
    {
        return -OK_EOPNOTSUPP;
    }
    const eq_info info{
        head,
        event::supported_operations,
        0,
        queue ? queue->table.depth() : EQ_MAX_DEPTH,
        EQ_MAX_BATCH,
        EQ_MAX_BYTES,
        0
    };
    return uaccess::copy_to_user(request.space, request.argument, &info, sizeof(info)) ? 0 : -OK_EFAULT;
}

// Leaves the reader's place when the call returns to its caller.
class Claim final : private NonCopyable
{
public:
    explicit Claim(Queue& queue)
        : queue_(queue)
    {
    }

    ~Claim()
    {
        if (held)
        {
            const QueueGuard guard(queue_.lock);
            queue_.reader = {};
        }
    }

    bool held{};

private:
    Queue& queue_;
};

// Under the queue's lock: a sleeper whose wait ended without its call.
bool reader_gone(const Request& request, const Reader& reader)
{
    if (!reader.asleep)
    {
        return false;
    }
    const auto* thread = request.kernel.scheduler().find_thread(request.process.pid(), reader.tid);
    return !thread || request.kernel.scheduler().wait_snapshot(request.process, *thread).ticket != reader.ticket;
}

i64 enter(const Request& request, Queue& queue, bool& complete)
{
    auto& scheduler = request.kernel.scheduler();
    auto* thread = scheduler.current_thread();
    if (!thread)
    {
        return -OK_EPERM;
    }
    Turn turn{request.kernel, request.process, queue, request.space};
    Claim claim{queue};
    Reader reader{};
    {
        // A call that slept continues; its batch was taken the first time.
        const auto& wait = thread->wait_registration;
        const QueueGuard guard(queue.lock);
        if (thread->module_read == request.handle && thread->module_fd == request.fd && queue.reader.asleep
            && queue.reader.tid == thread->tid && queue.reader.ticket == wait.ticket()
            && (wait.completion() == sched::WaitCompletion::ready
                || wait.completion() == sched::WaitCompletion::timeout))
        {
            queue.reader.asleep = false;
            reader = queue.reader;
            claim.held = true;
        }
    }
    if (!claim.held)
    {
        eq_batch batch{};
        if (request.argument % 8)
        {
            return -OK_EINVAL;
        }
        if (!load(request.space, request.argument, batch))
        {
            return -OK_EFAULT;
        }
        if (batch.version != EQ_VERSION)
        {
            return -OK_EOPNOTSUPP;
        }
        if (batch.size != sizeof(batch) || batch.flags || batch.n > EQ_MAX_BATCH || batch.cap > EQ_MAX_BATCH
            || !batch.n != !batch.sq || !batch.cap != !batch.cq || batch.sq % 8 || batch.cq % 8
            || (!batch.cap && batch.until))
        {
            return -OK_EINVAL;
        }
        if (!user_word(batch.sq) || !user_word(batch.cq))
        {
            return -OK_EFAULT;
        }
        reader = {
            .tid = thread->tid,
            .admitted = batch.n != 0,
            .capacity = batch.cap,
            .output = static_cast<uptr>(batch.cq),
            .until = batch.until
        };
        if (batch.cap)
        {
            if (!uaccess::user_range(request.space, reader.output, batch.cap * sizeof(eq_result), true))
            {
                return -OK_EFAULT;
            }
            const QueueGuard guard(queue.lock);
            if (queue.reader.tid && queue.reader.tid != thread->tid && !reader_gone(request, queue.reader))
            {
                return -OK_EBUSY;
            }
            queue.reader = reader;
            claim.held = true;
        }
        if (batch.n)
        {
            if (const auto refused = submit(turn, static_cast<uptr>(batch.sq), batch.n))
            {
                return refused;
            }
        }
    }
    for (u32 round = 0;; ++round)
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return reader.admitted ? EQ_AGAIN : -OK_EIO;
        }
        turn.now = now.value();
        {
            const QueueGuard guard(queue.lock);
            queue.table.expire(turn.now);
        }
        turn.timed_out = reader.ticket.generation && turn.now >= reader.until;
        static_cast<void>(collect(turn));
        bool again = drive(turn, reader.capacity != 0);
        if (!reader.capacity)
        {
            {
                const QueueGuard guard(queue.lock);
                again |= queue.due();
            }
            // Its answers, and any accept, are the reader's.
            notify(queue);
            return again ? EQ_AGAIN : 0;
        }
        const auto delivered = deliver(turn, reader.output, reader.capacity);
        if (!delivered)
        {
            return reader.admitted ? EQ_FAULT : -OK_EFAULT;
        }
        i64 result = *delivered;
        {
            const QueueGuard guard(queue.lock);
            result |= queue.table.take_kick() ? EQ_KICKED : 0;
            again |= queue.table.has_answers() || !turn.attempts || !turn.bytes || round == turn_rounds;
            result |= queue.table.drained() ? EQ_END : 0;
        }
        if (result || again || turn.now >= reader.until)
        {
            return result | (again ? EQ_AGAIN : 0);
        }
        // A fresh registration starts announced. Drain it before arming a
        // ticket. The final check after linking the reader is still required.
        if (turn.linked)
        {
            turn.linked = false;
            continue;
        }
        bool refused{};
        if (sleep(turn, *thread, request.handle, request.fd, refused))
        {
            claim.held = false; // The call that continues has it.
            complete = false;
            return -OK_EAGAIN;
        }
        if (refused)
        {
            return reader.admitted ? EQ_AGAIN : -OK_ENOMEM;
        }
    }
}

i64 control(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    const ModuleCall& call,
    ModuleFile& file,
    sched::ModuleFileHandle handle,
    i32 fd,
    u32 command,
    uptr argument,
    bool& complete
)
{
    const u32 ordinal = command - EQ_COMMAND;
    if (ordinal < EQ_SETUP || ordinal > EQ_WITHDRAW)
    {
        return -OK_ENOTTY;
    }
    if (ordinal >= EQ_MAKE_SENDER)
    {
        return -OK_EOPNOTSUPP;
    }
    const Request
        request{kernel, process, *static_cast<const hw::AddressSpace*>(call.space), file, handle, fd, argument};
    auto* queue = queue_of(file);
    if (queue && queue->owner != &process.resources())
    {
        return -OK_EPERM;
    }
    switch (ordinal)
    {
        case EQ_SETUP:
            return setup(request);
        case EQ_QUERY:
            return query(request, queue);
        case EQ_ENTER:
            return queue ? enter(request, *queue, complete) : -OK_EINVAL;
        default:
            break;
    }
    eq_value record{};
    if (const auto refused = load_record(request.space, argument, record))
    {
        return refused;
    }
    if (ordinal != EQ_CANCEL && record.value)
    {
        return -OK_EINVAL;
    }
    if (ordinal == EQ_DISABLE)
    {
        __atomic_store_n(&process.resources().event_queues_disabled, true, __ATOMIC_RELAXED);
        return 0;
    }
    if (!queue)
    {
        return -OK_EINVAL;
    }
    i64 result{};
    {
        const QueueGuard guard(queue->lock);
        if (ordinal == EQ_CANCEL)
        {
            result = queue->table.cancel(record.value);
        }
        else if (ordinal == EQ_KICK)
        {
            queue->table.kick();
        }
        else
        {
            queue->table.shutdown();
        }
    }
    notify(*queue);
    return result;
}

i64 interrupted(u64 key, sched::WaitTicket ticket, bool retire)
{
    i64 result = -OK_EINTR;
    const RegistryGuard registered(registry_lock);
    for (auto* queue : registry)
    {
        if (!queue || queue->key() != key)
        {
            continue;
        }
        const QueueGuard guard(queue->lock);
        if (queue->reader.asleep && queue->reader.ticket == ticket)
        {
            result = queue->reader.admitted ? static_cast<i64>(EQ_INTR) : result;
            if (retire)
            {
                queue->reader = {};
            }
        }
    }
    return result;
}

// A call whose batch was admitted cannot fail: the next one says EBADF.
i64 abandoned(sched::WaitTicket ticket)
{
    i64 result = -OK_EBADF;
    const RegistryGuard registered(registry_lock);
    for (auto* queue : registry)
    {
        if (!queue)
        {
            continue;
        }
        const QueueGuard guard(queue->lock);
        if (queue->reader.asleep && queue->reader.ticket == ticket)
        {
            result = queue->reader.admitted ? static_cast<i64>(EQ_AGAIN) : result;
            queue->reader = {};
        }
    }
    return result;
}

void descriptor_closed(const sched::ProcessResources& resources, i32 fd, u16 description)
{
    if (!queue_count.load(std::memory_order_relaxed))
    {
        return;
    }
    u32 ended{};
    std::array<u64, process_queues> keys;
    sched::SchedulerState* scheduler{};
    {
        const RegistryGuard registered(registry_lock);
        for (auto* queue : registry)
        {
            if (!queue || queue->owner != &resources)
            {
                continue;
            }
            const QueueGuard guard(queue->lock);
            if (queue->table.descriptor_closed(fd, description) && queue->reader.asleep)
            {
                scheduler = queue->scheduler;
                keys[ended++] = queue->key();
            }
        }
    }
    for (u32 i = 0; i < ended; ++i)
    {
        scheduler->wake_waiters(sched::ThreadWaitReason::device_read, keys[i]);
    }
}
} // namespace
} // namespace runtime_detail
} // namespace ok::user::native

namespace ok::event
{
Status start_service()
{
    using namespace user::native;
    auto& files = fs::kernel_module_files;
    auto region =
        files.register_region(fs::kernel_file_slot, fs::events_major, fs::events_minor, 1, "events", node, nullptr);
    if (!region)
    {
        return region.status();
    }
    hooks = {&node, control, interrupted, abandoned, descriptor_closed};
    auto status = files.add_node(fs::kernel_file_slot, region.value(), fs::events_minor, "events", 0666);
    if (!status)
    {
        hooks = {};
        static_cast<void>(files.unregister_region(fs::kernel_file_slot, region.value()));
    }
    return status;
}
} // namespace ok::event
