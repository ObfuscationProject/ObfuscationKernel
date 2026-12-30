// Blocking pipe read/write continuations, including vectored I/O.
#include "ok/user/unix_pathname_wait.hpp"
#include "private.hpp"
#include "wait_scan.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
SyscallOrigins::PipeBinding pipe_origin_binding(memory::ObjectHandle object, const PipeReadWait& wait)
{
    return {
        object,
        wait.ticket,
        wait.request,
        wait.fd,
        wait.output,
        wait.count,
        wait.description,
        wait.pipe,
        wait.vectors
    };
}

constinit PipeReadObjects pipe_read_objects{page_pool, pipe_read_capacity};
constinit WaitTable<PipeSlot> pipe_slots{};

SyscallOrigins::PipeWriteBinding pipe_write_origin_binding(memory::ObjectHandle object, const PipeWriteWait& wait)
{
    return {
        object,
        wait.ticket,
        wait.request,
        wait.fd,
        wait.input,
        wait.count,
        wait.description,
        wait.pipe,
        wait.vectors,
        wait.committed
    };
}

constinit PipeWriteObjects pipe_write_objects{page_pool, pipe_write_capacity};

[[maybe_unused]] void emit_pipe_vectors(const PipeVectors& vectors)
{
    if (!vectors.count)
    {
        return;
    }
    emit(" iovcnt=");
    emit_number(vectors.count);
    emit(" vectors=");
    for (usize i = 0; i < vectors.count; ++i)
    {
        if (i)
        {
            emit(",");
        }
        emit_number(vectors.entries[i].base);
        emit(":");
        emit_number(vectors.entries[i].length);
    }
}

bool pipe_ranges(const hw::AddressSpace& space, uptr address, usize count, const PipeVectors& vectors, bool output)
{
    if (!vectors.count)
    {
        return uaccess::user_range(space, address, count, output);
    }
    if (!vectors.staged_count(sched::pipe_capacity + 1))
    {
        return false;
    }
    for (usize i = 0; i < vectors.count && count; ++i)
    {
        const auto& vector = vectors.entries[i];
        const auto length = vector.length < count ? vector.length : count;
        if (length && !uaccess::user_range(space, vector.base, length, output))
        {
            return false;
        }
        count -= length;
    }
    return !count;
}

namespace
{
Status pipe_gather(const hw::AddressSpace& space, std::span<std::byte> bytes, uptr address, const PipeVectors& vectors)
{
    if (!vectors.count)
    {
        return uaccess::copy_from_user(space, bytes.data(), address, bytes.size());
    }
    usize offset = 0;
    for (usize i = 0; i < vectors.count && offset < bytes.size(); ++i)
    {
        const auto length =
            vectors.entries[i].length < bytes.size() - offset ? vectors.entries[i].length : bytes.size() - offset;
        if (length)
        {
            if (auto status = uaccess::copy_from_user(space, bytes.data() + offset, vectors.entries[i].base, length);
                !status)
            {
                return status;
            }
        }
        offset += length;
    }
    return offset == bytes.size() ? Status::success() : Status::fault("short copied pipe vector input");
}
} // namespace

Status pipe_scatter(
    const hw::AddressSpace& space,
    uptr address,
    std::span<const std::byte> bytes,
    const PipeVectors& vectors,
    usize skip
)
{
    if (!vectors.count)
    {
        return uaccess::copy_to_user(space, address + skip, bytes.data(), bytes.size());
    }
    usize offset = 0;
    for (usize i = 0; i < vectors.count && offset < bytes.size(); ++i)
    {
        const auto& entry = vectors.entries[i];
        if (skip >= entry.length)
        {
            skip -= entry.length;
            continue;
        }
        const auto left = entry.length - skip;
        const auto length = left < bytes.size() - offset ? left : bytes.size() - offset;
        if (length)
        {
            if (auto status = uaccess::copy_to_user(space, entry.base + skip, bytes.data() + offset, length); !status)
            {
                return status;
            }
        }
        skip = 0;
        offset += length;
    }
    return offset == bytes.size() ? Status::success() : Status::fault("short copied pipe vector output");
}

namespace
{
// Keep the bounded staging buffer even when a Linux pipe has several pages.
// After progress a competing reader or a fault can only shorten the result.
Result<usize> read_pipe_chunks(
    Kernel& kernel,
    const hw::AddressSpace& space,
    u16 pipe,
    uptr output,
    usize count,
    const PipeVectors& vectors,
    std::span<std::byte> buffer
)
{
    usize total{};
    do
    {
        const auto length = count - total < buffer.size() ? count - total : buffer.size();
        auto read = kernel.scheduler().read_pipe(pipe, buffer.first(length), true);
        if (!read)
        {
            if (total)
            {
                break;
            }
            return read.status();
        }
        if (!pipe_scatter(space, output, buffer.first(read.value()), vectors, total))
        {
            if (total)
            {
                break;
            }
            return Status::fault();
        }
        total += read.value();
        if (read.value() < length)
        {
            break;
        }
    } while (total < count);
    return total;
}

PipeSlot* pipe_slot(const sched::ThreadControlBlock& thread)
{
    if (thread.entry_stack.pool)
    {
        return thread.entry_stack.slot < pipe_slots.size() ? &pipe_slots[thread.entry_stack.slot] : nullptr;
    }
    return nullptr;
}

PipeContinuation lookup_pipe(sched::ProcessId pid, sched::ThreadId tid)
{
    for (auto& slot : pipe_slots)
    {
        if (slot.pid.load(std::memory_order_acquire) != pid)
        {
            continue;
        }
        const PipeSlot::Lock::Guard hold(slot.lock);
        if (slot.call.ticket.owner == pid && slot.call.ticket.thread == tid)
        {
            return slot.call;
        }
    }
    return {};
}

usize pipe_index(PipeSlot& slot, const sched::ThreadControlBlock& owner)
{
    if (owner.entry_stack.pool)
    {
        return owner.entry_stack.slot;
    }
    for (usize i = memory::table_next(pipe_slots, 0); i < pipe_slots.size(); i = memory::table_next(pipe_slots, i + 1))
    {
        if (&pipe_slots[i] == &slot)
        {
            return i;
        }
    }
    return pipe_slots.size();
}

PipeSlot* vacant_pipe_slot(const sched::ThreadControlBlock& thread)
{
    if (auto* slot = pipe_slot(thread))
    {
        return slot->pid.load(std::memory_order_acquire) ? nullptr : slot;
    }
#ifndef OK_KERNEL_FREESTANDING
    for (auto& slot : pipe_slots)
    {
        if (!slot.pid.load(std::memory_order_acquire))
        {
            return &slot;
        }
    }
#endif
    return nullptr;
}

void publish_pipe(usize index, PipeContinuation call)
{
    auto& slot = pipe_slots[index];
    const PipeSlot::Lock::Guard hold(slot.lock);
    slot.index = static_cast<u16>(index);
    slot.call = call;
    slot.pid.store(static_cast<u32>(call.ticket.owner), std::memory_order_release);
    pipe_slots.mark(index, true);
}

PipeContinuation detach_pipe(PipeSlot& slot)
{
    const auto call = slot.call;
    slot.call = {};
    slot.pid.store(0, std::memory_order_release);
    pipe_slots.mark(slot.index, false);
    return call;
}

void unlink_pipe(usize index, memory::ObjectHandle object)
{
    auto& slot = pipe_slots[index];
    const PipeSlot::Lock::Guard hold(slot.lock);
    if (slot.call.object == object)
    {
        detach_pipe(slot);
    }
}

} // namespace

PipeContinuation pipe_continuation(const sched::ThreadControlBlock& thread)
{
    if (auto* slot = pipe_slot(thread))
    {
        if (!slot->pid.load(std::memory_order_acquire))
        {
            return {};
        }
        const PipeSlot::Lock::Guard hold(slot->lock);
        const auto& ticket = slot->call.ticket;
        return ticket.owner == thread.owner && ticket.thread == thread.tid ? slot->call : PipeContinuation{};
    }
    return lookup_pipe(thread.owner, thread.tid);
}

memory::ObjectHandle pipe_read_object(sched::ProcessId pid, sched::ThreadId tid)
{
    const auto call = lookup_pipe(pid, tid);
    return call.writing ? memory::ObjectHandle{} : call.object;
}

namespace
{
void emit_pipe_read(
    const PipeReadWait& wait,
    bool terminal,
    std::string_view state,
    i64 result = 0,
    bool released = true
)
{
#ifdef OK_ENABLE_TEST_POINTS
    emit(
        wait.vectors.count ? (terminal ? "\nOK_NATIVE_PIPE_READV_COMPLETE pid=" : "\nOK_NATIVE_PIPE_READV_WAIT pid=")
                           : (terminal ? "\nOK_NATIVE_PIPE_READ_COMPLETE pid=" : "\nOK_NATIVE_PIPE_READ_WAIT pid=")
    );
    emit_number(wait.pid);
    emit(" tid=");
    emit_number(wait.tid);
    emit(" wait=");
    emit_number(wait.ticket.generation);
    emit(" request=");
    emit_number(wait.request);
    emit(wait.vectors.count ? " array=" : " output=");
    emit_number(wait.output);
    emit(" fd=");
    emit_number(static_cast<u32>(wait.fd));
    emit(" description=");
    emit_number(wait.description);
    emit(" pipe=");
    emit_number(wait.pipe);
    emit(" bytes=");
    emit_number(wait.count);
    emit_pipe_vectors(wait.vectors);
    if (terminal)
    {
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
        emit(" outcome=");
        emit(state);
        emit(released ? " pinned=0" : " pinned=1");
    }
    else
    {
        emit(" stage=");
        emit(state);
    }
    emit(" live=");
    emit_number(pipe_read_objects.accounting().live_objects);
    emit("\n");
#else
    static_cast<void>(wait);
    static_cast<void>(terminal);
    static_cast<void>(state);
    static_cast<void>(result);
    static_cast<void>(released);
#endif
}
} // namespace

static void release_pipe_read(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome,
    i64 result,
    bool departed
)
{
    auto resolved = pipe_read_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return;
    }
    const auto wait = *resolved.value();
    if (!departed && wait.ticket.generation)
    {
        unlink_pipe(wait.slot, object);
        syscall_origins.retire_binding(
            kernel.scheduler().find_thread(wait.pid, wait.tid),
            pipe_origin_binding(object, wait)
        );
    }
    // An old object's teardown cannot complete or cancel a replacement wait.
    if (wait.ticket.generation)
    {
        static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
    }
    bool released = true;
    if (wait.description != sched::invalid_description)
    {
        if (auto status = kernel.scheduler().release_description(wait.description); !status)
        {
            runtime_failure = status;
            released = false;
        }
    }
    if (auto status = pipe_read_objects.destroy(object); !status)
    {
        runtime_failure = status;
    }
    if (auto status = pipe_read_objects.trim_empty_pages(); !status)
    {
        runtime_failure = status;
    }
    // Only published waits have a matching terminal record.
    if (wait.ticket.generation)
    {
        emit_pipe_read(wait, true, outcome, result, released);
    }
}

void cancel_pipe_read(Kernel& kernel, memory::ObjectHandle object, std::string_view outcome, i64 result)
{
    release_pipe_read(kernel, object, outcome, result, false);
}

i64 resume_pipe_read(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete)
{
    auto resolved = pipe_read_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    const auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
    const auto cause =
        thread ? kernel.scheduler()
                     .observe_wait(process, *thread, wait.ticket, sched::ThreadWaitReason::pipe_read, wait.pipe)
               : std::nullopt;
    if (cause != sched::WaitCompletion::ready)
    {
        const i64 result = cause == sched::WaitCompletion::timeout ? -11 : -125;
        cancel_pipe_read(kernel, object, result == -11 ? "timeout" : "cancelled", result);
        return result;
    }
    const auto* description = kernel.scheduler().open_description(wait.description);
    if (!description || !description->readable || description->pipe != wait.pipe)
    {
        cancel_pipe_read(kernel, object, "error", -9);
        return -9;
    }
    auto& space = process.resources().native_space;
    // Mapping changes by a peer must be observed before consuming pipe bytes.
    if (!pipe_ranges(space, wait.output, wait.count, wait.vectors, true))
    {
        cancel_pipe_read(kernel, object, "efault", -14);
        return -14;
    }
    std::array<std::byte, sched::pipe_capacity> buffer;
    auto read = read_pipe_chunks(kernel, space, wait.pipe, wait.output, wait.count, wait.vectors, buffer);
    if (!read && read.status().code() == StatusCode::would_block && !(description->flags & posix::o_NONBLOCK))
    {
        auto registration = kernel.scheduler().arm_pipe_wait(sched::ThreadWaitReason::pipe_read, wait.pipe);
        if (!registration)
        {
            const auto result = error(registration.status());
            cancel_pipe_read(kernel, object, "error", result);
            return result;
        }
        const auto previous_binding = pipe_origin_binding(object, wait);
        wait.ticket = registration.value();
        const auto origin = syscall_origins.identity(process, *thread);
        if (origin.capture
            && !syscall_origins
                    .rearm(origin, thread->native_frame, previous_binding, pipe_origin_binding(object, wait)))
        {
            syscall_origins.revoke(*thread);
        }
        publish_pipe(
            wait.slot,
            {object, wait.ticket, wait.pipe, false, description->unix_write_pipe != sched::invalid_description}
        );
        emit_pipe_read(wait, false, "rearm");
        complete = false;
        return -11;
    }
    i64 result = read ? static_cast<i64>(read.value()) : error(read.status());
    cancel_pipe_read(
        kernel,
        object,
        result > 0      ? "ready"
        : result == 0   ? "eof"
        : result == -14 ? "efault"
                        : "error",
        result
    );
    return result;
}

i64 begin_pipe_read(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    i32 fd,
    u16 description_id,
    uptr output,
    usize count,
    bool& complete,
    const PipeVectors& vectors
)
{
    auto& space = process.resources().native_space;
    const auto* description = kernel.scheduler().open_description(description_id);
    if (!description || !description->readable)
    {
        return -9;
    }
    const auto limit = process.resources().personality == sched::UserPersonality::linux
                               && description->unix_write_pipe == sched::invalid_description
                               && !description->unix_datagram
                           ? sched::max_pipe_capacity
                           : sched::pipe_capacity;
    if (count > limit)
    {
        count = limit;
    }
    if (vectors.count && vectors.staged_count(limit) != count)
    {
        return -22;
    }
    if (!pipe_ranges(space, output, count, vectors, true))
    {
        return -14;
    }
    std::array<std::byte, sched::pipe_capacity> buffer;
    if (description->unix_datagram)
    {
        return run_unix_path_call(
            kernel.scheduler(),
            process,
            lu::UnixPathCall::recvfrom,
            fd,
            false,
            complete,
            [&](u64&) -> i64
            {
                auto packet = kernel.posix().prepare_unix_receive(
                    fd,
                    {buffer.data(), count},
                    0,
                    false,
                    false,
                    false, // The description's own flag decides.
                    ~usize{0},
                    description
                );
                if (!packet)
                {
                    return error(packet.status());
                }
                if (!pipe_scatter(space, output, {buffer.data(), packet.value().bytes()}, vectors))
                {
                    return -14;
                }
                const auto received = packet.value().commit();
                return received ? static_cast<i64>(received.value()) : error(received.status());
            }
        );
    }
    auto read = read_pipe_chunks(kernel, space, description->pipe, output, count, vectors, buffer);
    if (read)
    {
        return static_cast<i64>(read.value());
    }
    if (read.status().code() != StatusCode::would_block || (description->flags & posix::o_NONBLOCK))
    {
        return error(read.status());
    }
    // The caller's own lease entry (a free call arms without the kernel lock).
    const auto* own = kernel.scheduler().find_thread(process.pid(), tid);
    auto* slot = own ? vacant_pipe_slot(*own) : nullptr;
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
    auto allocated = pipe_read_objects.create();
    if (!allocated)
    {
        return error(allocated.status());
    }
    const auto object = allocated.value();
    auto resolved = pipe_read_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    if (auto status = kernel.scheduler().retain_description(description_id); !status)
    {
        cancel_pipe_read(kernel, object);
        return error(status);
    }
    wait.pid = process.pid();
    wait.tid = tid;
    wait.output = output;
    wait.count = count;
    wait.vectors = vectors;
    wait.fd = fd;
    wait.description = description_id;
    wait.pipe = description->pipe;
    auto registration = kernel.scheduler().arm_pipe_wait(sched::ThreadWaitReason::pipe_read, wait.pipe);
    if (!registration)
    {
        cancel_pipe_read(kernel, object);
        return error(registration.status());
    }
    wait.ticket = registration.value();
    wait.request = wait.ticket.generation;
    wait.slot = pipe_index(*slot, *own);
    if (auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid))
    {
        const auto origin = syscall_origins.identity(process, *thread);
        if (syscall_origins.live(origin)
            && !syscall_origins.bind(origin, thread->native_frame, pipe_origin_binding(object, wait)))
        {
            syscall_origins.revoke(*thread);
        }
    }
    publish_pipe(
        wait.slot,
        {object, wait.ticket, wait.pipe, false, description->unix_write_pipe != sched::invalid_description}
    );
    emit_pipe_read(wait, false, "arm");
#if defined(OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE) && defined(OK_ENABLE_TEST_POINTS)
    if (auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid))
    {
        const auto origin = syscall_origins.identity(process, *thread);
        const auto permit =
            syscall_origins.prepare_restart(origin, thread->native_frame, pipe_origin_binding(object, wait));
        if (permit)
        {
            emit(wait.vectors.count ? "OK_NATIVE_PIPE_READV_ORIGIN pid=" : "OK_NATIVE_PIPE_ORIGIN pid=");
            emit_number(wait.pid);
            emit(" tid=");
            emit_number(wait.tid);
            emit(" request=");
            emit_number(wait.request);
            emit(" wait=");
            emit_number(wait.ticket.generation);
            emit(" origin=");
            emit_number(origin.capture);
            emit(" pc=");
            emit_number(thread->native_frame.pc);
            emit(" syscall=");
            emit_number(*lu::Codec<lu::configured_native_profile()>::syscall_number(
                wait.vectors.count ? lu::Operation::readv : lu::Operation::read
            ));
            emit(" fd=");
            emit_number(static_cast<u32>(wait.fd));
            emit(wait.vectors.count ? " array=" : " output=");
            emit_number(wait.output);
            emit(" bytes=");
            emit_number(wait.count);
            emit_pipe_vectors(wait.vectors);
            emit("\n");
        }
    }
#endif
    complete = false;
    return -11;
}

memory::ObjectHandle pipe_write_object(sched::ProcessId pid, sched::ThreadId tid)
{
    const auto call = lookup_pipe(pid, tid);
    return call.writing ? call.object : memory::ObjectHandle{};
}

namespace
{
void emit_pipe_write(
    const PipeWriteWait& wait,
    bool terminal,
    std::string_view state,
    i64 result = 0,
    bool released = true
)
{
#ifdef OK_ENABLE_TEST_POINTS
    if (wait.count > sched::pipe_capacity)
    {
        emit(
            wait.vectors.count
                ? (terminal ? "\nOK_NATIVE_PIPE_WRITEV_LARGE_COMPLETE pid=" : "\nOK_NATIVE_PIPE_WRITEV_LARGE_WAIT pid=")
                : (terminal ? "\nOK_NATIVE_PIPE_WRITE_LARGE_COMPLETE pid=" : "\nOK_NATIVE_PIPE_WRITE_LARGE_WAIT pid=")
        );
    }
    else
    {
        emit(
            wait.vectors.count
                ? (terminal ? "\nOK_NATIVE_PIPE_WRITEV_COMPLETE pid=" : "\nOK_NATIVE_PIPE_WRITEV_WAIT pid=")
                : (terminal ? "\nOK_NATIVE_PIPE_WRITE_COMPLETE pid=" : "\nOK_NATIVE_PIPE_WRITE_WAIT pid=")
        );
    }
    emit_number(wait.pid);
    emit(" tid=");
    emit_number(wait.tid);
    emit(" wait=");
    emit_number(wait.ticket.generation);
    emit(" request=");
    emit_number(wait.request);
    emit(wait.vectors.count ? " array=" : " input=");
    emit_number(wait.input);
    emit(" fd=");
    emit_number(static_cast<u32>(wait.fd));
    emit(" description=");
    emit_number(wait.description);
    emit(" pipe=");
    emit_number(wait.pipe);
    emit(" bytes=");
    emit_number(wait.count);
    emit_pipe_vectors(wait.vectors);
    if (wait.count > sched::pipe_capacity)
    {
        emit(" committed=");
        emit_number(wait.committed);
    }
    if (terminal)
    {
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
        emit(" outcome=");
        emit(state);
        emit(released ? " pinned=0" : " pinned=1");
    }
    else
    {
        emit(" stage=");
        emit(state);
    }
    emit(" live=");
    emit_number(pipe_write_objects.accounting().live_objects);
    emit("\n");
#else
    static_cast<void>(wait);
    static_cast<void>(terminal);
    static_cast<void>(state);
    static_cast<void>(result);
    static_cast<void>(released);
#endif
}
} // namespace

static void release_pipe_write(
    Kernel& kernel,
    memory::ObjectHandle object,
    std::string_view outcome,
    i64 result,
    bool departed
)
{
    auto resolved = pipe_write_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return;
    }
    const auto wait = *resolved.value();
    if (!departed && wait.ticket.generation)
    {
        unlink_pipe(wait.slot, object);
        syscall_origins.retire_binding(
            kernel.scheduler().find_thread(wait.pid, wait.tid),
            pipe_write_origin_binding(object, wait)
        );
    }
    // An old object's teardown cannot complete or cancel a replacement wait.
    if (wait.ticket.generation)
    {
        static_cast<void>(kernel.scheduler().complete_wait(wait.ticket, sched::WaitCompletion::cancelled));
    }
    bool released = true;
    if (wait.description != sched::invalid_description)
    {
        if (auto status = kernel.scheduler().release_description(wait.description); !status)
        {
            runtime_failure = status;
            released = false;
        }
    }
    if (auto status = pipe_write_objects.destroy(object); !status)
    {
        runtime_failure = status;
    }
    if (auto status = pipe_write_objects.trim_empty_pages(); !status)
    {
        runtime_failure = status;
    }
    // Only published waits have a matching terminal record.
    if (wait.ticket.generation)
    {
        emit_pipe_write(wait, true, outcome, result, released);
    }
}

void cancel_pipe_write(Kernel& kernel, memory::ObjectHandle object, std::string_view outcome, i64 result)
{
    release_pipe_write(kernel, object, outcome, result, false);
}

void cancel_pipe_waits(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    for (auto& slot : pipe_slots)
    {
        if (slot.pid.load(std::memory_order_acquire) != pid)
        {
            continue;
        }
        const auto call = [&]() -> PipeContinuation
        {
            const PipeSlot::Lock::Guard hold(slot.lock);
            const auto& ticket = slot.call.ticket;
            return ticket.owner == pid && (!tid || ticket.thread == tid) ? detach_pipe(slot) : PipeContinuation{};
        }();
        if (call.object.pool)
        {
            const auto cancel = call.writing ? release_pipe_write : release_pipe_read;
            cancel(kernel, call.object, "cancelled", -125, false);
        }
    }
}

void IoOwner::capture(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread)
{
    space = process.resources().native_space;
    lease = thread.entry_stack;
    frame = thread.native_frame;
    personality = process.resources().personality;
    image = syscall_origins.image(thread);
    if (lease.pool)
    {
        const auto retained = entry_stacks.inactive_epoch(lease, {thread.owner, thread.tid});
        epoch = retained ? retained.value() : 0;
    }
}

bool IoOwner::current(const sched::ProcessControlBlock& process, const sched::ThreadControlBlock& thread) const
{
    if (process.pid() != thread.owner || !thread.native_active || !thread.syscall_pending
        || process.resources().personality != personality || thread.entry_stack != lease
        || syscall_origins.image(thread) != image || !SyscallOrigins::same_frame(thread.native_frame, frame)
        || !SyscallOrigins::same_space(process.resources().native_space, space))
    {
        return false;
    }
    if (!lease.pool)
    {
        return true;
    }
    const auto retained = entry_stacks.inactive_epoch(lease, {thread.owner, thread.tid});
    return retained && retained.value() == epoch;
}

namespace
{
auto pipe_wait_scan(std::optional<bool> writing)
{
    const bool empty =
        (writing == true || pipe_read_objects.empty()) && (writing == false || pipe_write_objects.empty());
    return scan_table(pipe_slots, empty);
}

void prune_pipes(Kernel& kernel, std::optional<bool> writing)
{
    auto& scheduler = kernel.scheduler();
    for (auto& slot : pipe_wait_scan(writing))
    {
        if (!slot.pid.load(std::memory_order_acquire))
        {
            continue;
        }
        bool departed = false;
        const auto stale = [&]() -> PipeContinuation
        {
            const sched::TaskTableLock::Guard table(scheduler.task_table_lock());
            const PipeSlot::Lock::Guard hold(slot.lock);
            const auto& call = slot.call;
            if (!call.object.pool || (writing && *writing != call.writing))
            {
                return {};
            }
            const auto ticket = call.ticket;
            auto* process = scheduler.find(ticket.owner);
            auto* thread = process ? &process->thread_slot(ticket.index % sched::max_threads_per_process) : nullptr;
            const auto snapshot =
                thread ? scheduler.wait_snapshot(*process, *thread) : sched::SchedulerState::WaitSnapshot{};
            if (!snapshot.live() || snapshot.tid != ticket.thread)
            {
                departed = true;
                return detach_pipe(slot);
            }
            // A live owner may already be rearming. Only it can discard
            // a superseded request or publish a committed prefix.
            const auto& cpu = scheduler.cpu_slot(smp::current_cpu());
            if (cpu.thread != thread || cpu.tid != ticket.thread)
            {
                return {};
            }
            const auto reason = call.writing ? sched::ThreadWaitReason::pipe_write : sched::ThreadWaitReason::pipe_read;
            if (snapshot.observe(ticket, reason, call.pipe) && thread->native_active && thread->syscall_pending)
            {
                return {};
            }
            if (call.writing)
            {
                auto saved = pipe_write_objects.resolve(call.object);
                if (saved && saved.value()->committed && saved.value()->current(*process, *thread))
                {
                    return {};
                }
            }
            return detach_pipe(slot);
        }();
        if (stale.object.pool)
        {
            const auto release = stale.writing ? release_pipe_write : release_pipe_read;
            release(kernel, stale.object, "cancelled", -125, departed);
        }
    }
}
} // namespace

void prune_pipe_waits(Kernel& kernel)
{
    prune_pipes(kernel, std::nullopt);
}

void prune_pipe_reads(Kernel& kernel)
{
    prune_pipes(kernel, false);
}

void prune_pipe_writes(Kernel& kernel)
{
    prune_pipes(kernel, true);
}

namespace
{
// Validate only the not-yet-published suffix; consumed mappings may have gone away.
Status gather_pipe_write(
    const hw::AddressSpace& space,
    std::span<std::byte> bytes,
    const PipeWriteWait& wait,
    usize progress
)
{
    const auto committed = wait.committed + progress;
    if (!wait.vectors.count)
    {
        if (wait.input > ~uptr{0} - committed)
        {
            return Status::fault("pipe input overflow");
        }
        return uaccess::copy_from_user(space, bytes.data(), wait.input + committed, bytes.size());
    }
    usize skip = committed, copied = 0;
    for (usize i = 0; i < wait.vectors.count && copied < bytes.size(); ++i)
    {
        const auto& vector = wait.vectors.entries[i];
        if (skip >= vector.length)
        {
            skip -= vector.length;
            continue;
        }
        const auto available = vector.length - skip;
        const auto length = available < bytes.size() - copied ? available : bytes.size() - copied;
        if (vector.base > ~uptr{0} - skip)
        {
            return Status::fault("pipe vector input overflow");
        }
        if (auto status = uaccess::copy_from_user(space, bytes.data() + copied, vector.base + skip, length); !status)
        {
            return status;
        }
        copied += length;
        skip = 0;
    }
    return copied == bytes.size() ? Status::success() : Status::fault("short pipe write suffix");
}

} // namespace

// A Linux pipe may merge a leading remainder. Otherwise it needs a slot.
usize pipe_write_needed(Kernel& kernel, const PipeWriteWait& wait)
{
    const auto* description = kernel.scheduler().open_description(wait.description);
    const bool atomic =
        wait.count <= sched::pipe_capacity && description && description->unix_write_pipe == sched::invalid_description;
    if (wait.linux_pipe)
    {
        const auto tail = (wait.count - wait.committed) % sched::pipe_capacity;
        return tail ? tail : sched::pipe_capacity;
    }
    return atomic ? wait.count : 1;
}

namespace
{
Result<usize> attempt_pipe_write(Kernel& kernel, sched::ProcessControlBlock& process, const PipeWriteWait& wait)
{
    auto& space = process.resources().native_space;
    const auto* description = kernel.scheduler().open_description(wait.description);
    const bool atomic =
        wait.count <= sched::pipe_capacity && description && description->unix_write_pipe == sched::invalid_description;
    usize staged = wait.count - wait.committed;
    usize prefix{};
    if (atomic)
    {
        // Preserve existing small-write validation and EFAULT precedence.
        if (!pipe_ranges(space, wait.input, wait.count, wait.vectors, false))
        {
            return Status::fault("invalid atomic pipe input");
        }
    }
    else
    {
        const auto ready = kernel.scheduler().pipe_readiness(wait.pipe);
        if (!ready)
        {
            return ready.status();
        }
        if (!ready.value().readers)
        {
            return Status::broken_pipe("pipe has no readers");
        }
        if (!ready.value().available)
        {
            return Status::would_block("pipe buffer is full");
        }
        auto room = ready.value().available;
        if (wait.linux_pipe)
        {
            const auto remainder = staged % sched::pipe_capacity;
            if (remainder <= room % sched::pipe_capacity)
            {
                prefix = remainder;
            }
            room = room - room % sched::pipe_capacity + prefix;
            if (!room)
            {
                return Status::would_block("no free pipe slot");
            }
        }
        if (staged > room)
        {
            staged = room;
        }
    }
    std::array<std::byte, sched::pipe_capacity> buffer;
    sched::UnixPeerCredentials sender{};
    if (description && description->unix_write_pipe != sched::invalid_description)
    {
        sender = {process.pid(), process.credentials().uid, process.credentials().gid};
    }
    usize progress{};
    do
    {
        const auto count = !progress && prefix                 ? prefix
                           : staged - progress < buffer.size() ? staged - progress
                                                               : buffer.size();
        const auto copied = atomic ? pipe_gather(space, {buffer.data(), count}, wait.input, wait.vectors)
                                   : gather_pipe_write(space, {buffer.data(), count}, wait, progress);
        if (!copied)
        {
            if (progress)
            {
                return progress;
            }
            return copied;
        }
        auto written = kernel.scheduler()
                           .write_pipe_fragment(wait.pipe, {buffer.data(), count}, atomic || wait.linux_pipe, sender);
        if (!written)
        {
            if (progress)
            {
                return progress;
            }
            return written.status();
        }
        progress += written.value();
        if (written.value() < count)
        {
            break;
        }
    } while (progress < staged);
    return progress;
}
} // namespace

i64 pipe_write_terminal_result(const PipeWriteWait& wait, i64 failure)
{
    return wait.committed ? static_cast<i64>(wait.committed) : failure;
}

namespace
{
void emit_pipe_write_origin(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    memory::ObjectHandle object,
    const PipeWriteWait& wait
)
{
#if defined(OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE) && defined(OK_ENABLE_TEST_POINTS)
    if (auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid))
    {
        const auto origin = syscall_origins.identity(process, *thread);
        if (syscall_origins.validate_bound(origin, thread->native_frame, pipe_write_origin_binding(object, wait)))
        {
            if (wait.count > sched::pipe_capacity)
            {
                emit(
                    wait.vectors.count ? "OK_NATIVE_PIPE_WRITEV_LARGE_ORIGIN pid="
                                       : "OK_NATIVE_PIPE_WRITE_LARGE_ORIGIN pid="
                );
            }
            else
            {
                emit(wait.vectors.count ? "OK_NATIVE_PIPE_WRITEV_ORIGIN pid=" : "OK_NATIVE_PIPE_WRITE_ORIGIN pid=");
            }
            emit_number(wait.pid);
            emit(" tid=");
            emit_number(wait.tid);
            emit(" request=");
            emit_number(wait.request);
            emit(" wait=");
            emit_number(wait.ticket.generation);
            emit(" origin=");
            emit_number(origin.capture);
            emit(" pc=");
            emit_number(thread->native_frame.pc);
            emit(" syscall=");
            emit_number(*lu::Codec<lu::configured_native_profile()>::syscall_number(
                wait.vectors.count ? lu::Operation::writev : lu::Operation::write
            ));
            emit(" fd=");
            emit_number(static_cast<u32>(wait.fd));
            emit(wait.vectors.count ? " array=" : " input=");
            emit_number(wait.input);
            emit(" bytes=");
            emit_number(wait.count);
            emit_pipe_vectors(wait.vectors);
            if (wait.count > sched::pipe_capacity)
            {
                emit(" committed=");
                emit_number(wait.committed);
            }
            emit("\n");
        }
    }
#else
    static_cast<void>(kernel);
    static_cast<void>(process);
    static_cast<void>(object);
    static_cast<void>(wait);
#endif
}
} // namespace

i64 resume_pipe_write(Kernel& kernel, sched::ProcessControlBlock& process, memory::ObjectHandle object, bool& complete)
{
    auto resolved = pipe_write_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return error(resolved.status());
    }
    auto& wait = *resolved.value();
    auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid);
    const bool owner = process.pid() == wait.pid && thread && wait.current(process, *thread);
    const auto cause =
        owner ? kernel.scheduler()
                    .observe_wait(process, *thread, wait.ticket, sched::ThreadWaitReason::pipe_write, wait.pipe)
              : std::nullopt;
    const auto admitted = owner ? syscall_origins.identity(process, *thread) : SyscallOrigins::Identity{};
    const bool captured = owner && wait.origin_capture && admitted.capture == wait.origin_capture;
    if (cause == sched::WaitCompletion::timeout)
    {
        const auto result = pipe_write_terminal_result(wait, -11);
        cancel_pipe_write(kernel, object, "timeout", result);
        return result;
    }
    if (cause != sched::WaitCompletion::ready
        || (wait.origin_capture
            && (!captured
                || !syscall_origins
                        .validate_bound(admitted, thread->native_frame, pipe_write_origin_binding(object, wait)))))
    {
        const bool cancelled = cause == sched::WaitCompletion::cancelled
                               && (!wait.origin_capture
                                   || (captured
                                       && syscall_origins.validate_cancelled_pipe_write(
                                           admitted,
                                           thread->native_frame,
                                           pipe_write_origin_binding(object, wait)
                                       )));
        complete = owner && (wait.committed || cancelled);
        const auto result = complete ? pipe_write_terminal_result(wait, -125) : -125;
        cancel_pipe_write(kernel, object, "cancelled", result);
        return result;
    }
    const auto* description = kernel.scheduler().open_description(wait.description);
    if (!description || !description->writable
        || (description->unix_write_pipe != sched::invalid_description ? description->unix_write_pipe
                                                                       : description->pipe)
               != wait.pipe)
    {
        const auto result = pipe_write_terminal_result(wait, -9);
        cancel_pipe_write(kernel, object, "error", result);
        return result;
    }
    const auto previous_binding = pipe_write_origin_binding(object, wait);
    auto write = attempt_pipe_write(kernel, process, wait);
    if (write)
    {
        wait.committed += write.value();
        const auto origin = syscall_origins.identity(process, *thread);
        if (origin.capture
            && !syscall_origins.advance_pipe_write(
                origin,
                thread->native_frame,
                previous_binding,
                pipe_write_origin_binding(object, wait)
            ))
        {
            syscall_origins.revoke(*thread);
        }
    }
    const bool blocking = !(description->flags & posix::o_NONBLOCK);
    if ((write && wait.committed < wait.count && blocking)
        || (!write && write.status().code() == StatusCode::would_block && blocking))
    {
        const auto before_rearm = pipe_write_origin_binding(object, wait);
        auto registration = kernel.scheduler().arm_pipe_wait(
            sched::ThreadWaitReason::pipe_write,
            wait.pipe,
            pipe_write_needed(kernel, wait)
        );
        if (!registration)
        {
            const auto result = pipe_write_terminal_result(wait, error(registration.status()));
            cancel_pipe_write(kernel, object, "error", result);
            return result;
        }
        wait.ticket = registration.value();
        const auto origin = syscall_origins.identity(process, *thread);
        if (origin.capture
            && !syscall_origins
                    .rearm(origin, thread->native_frame, before_rearm, pipe_write_origin_binding(object, wait)))
        {
            syscall_origins.revoke(*thread);
        }
        publish_pipe(
            wait.slot,
            {object, wait.ticket, wait.pipe, true, description->unix_write_pipe != sched::invalid_description}
        );
        emit_pipe_write(wait, false, "rearm");
        complete = false;
        return -11;
    }
    const i64 result = pipe_write_terminal_result(wait, write ? 0 : error(write.status()));
    const auto tid = wait.tid;
    const bool broken = !write && write.status().code() == StatusCode::broken_pipe;
    cancel_pipe_write(
        kernel,
        object,
        write                                        ? "ready"
        : write.status().code() == StatusCode::fault ? "efault"
                                                     : "error",
        result
    );
    if (broken)
    {
        queue_pipe_sigpipe(kernel, process, tid);
    }
    return result;
}

i64 begin_pipe_write(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadId tid,
    i32 fd,
    u16 description_id,
    uptr input,
    usize count,
    bool& complete,
    const PipeVectors& vectors
)
{
    if (count > static_cast<usize>(__INTPTR_MAX__)
        || (vectors.count && vectors.staged_count(static_cast<usize>(__INTPTR_MAX__)) != count))
    {
        return -22;
    }
    if (!vectors.count && input > ~uptr{0} - count)
    {
        return -14;
    }
    for (usize i = 0; i < vectors.count; ++i)
    {
        if (vectors.entries[i].base > ~uptr{0} - vectors.entries[i].length)
        {
            return -14;
        }
    }
    const auto* description = kernel.scheduler().open_description(description_id);
    if (!description || !description->writable)
    {
        return -9;
    }
    if (description->unix_datagram)
    {
        if (count > sched::pipe_capacity)
        {
            return -90;
        }
        std::array<std::byte, sched::pipe_capacity> buffer;
        const auto payload = std::span<std::byte>{buffer}.first(count);
        if (count && !pipe_gather(process.resources().native_space, payload, input, vectors))
        {
            return -14;
        }
        return run_unix_path_call(
            kernel.scheduler(),
            process,
            lu::UnixPathCall::sendto,
            fd,
            false,
            complete,
            [&](u64& key) -> i64
            {
                auto sent = kernel.posix().send_unix_rights(fd, payload, {}, true, {}, &key, description);
                if (!sent && sent.status().code() == StatusCode::not_initialized)
                {
                    return -107;
                }
                return sent ? static_cast<i64>(sent.value()) : error(sent.status());
            }
        );
    }
    if (!count)
    {
        return 0;
    }
    PipeWriteWait initial{};
    initial.linux_pipe = process.resources().personality == sched::UserPersonality::linux
                         && description->unix_write_pipe == sched::invalid_description;
    initial.pid = process.pid();
    initial.tid = tid;
    initial.input = input;
    initial.count = count;
    initial.vectors = vectors;
    initial.fd = fd;
    initial.description = description_id;
    initial.pipe =
        description->unix_write_pipe != sched::invalid_description ? description->unix_write_pipe : description->pipe;
    auto write = attempt_pipe_write(kernel, process, initial);
    if (write)
    {
        initial.committed = write.value();
    }
    const bool blocking = !(description->flags & posix::o_NONBLOCK);
    // Even a refused nonblocking write makes an edge-triggered reader
    // recheck the unread data in a full pipe.
    if (initial.linux_pipe && !blocking && !write && write.status().code() == StatusCode::would_block)
    {
        kernel.scheduler().wake_waiters(sched::ThreadWaitReason::pipe_read, initial.pipe);
    }
    if (!write && write.status().code() == StatusCode::broken_pipe)
    {
        queue_pipe_sigpipe(kernel, process, tid);
    }
    if ((write && (initial.committed == count || !blocking))
        || (!write && (write.status().code() != StatusCode::would_block || !blocking)))
    {
        return pipe_write_terminal_result(initial, write ? 0 : error(write.status()));
    }
    const auto* own = kernel.scheduler().find_thread(process.pid(), tid);
    auto* slot = own ? vacant_pipe_slot(*own) : nullptr;
    if (!slot)
    {
        return pipe_write_terminal_result(initial, -12);
    }
#ifndef OK_KERNEL_FREESTANDING
    if (auto status = activate_pool(); !status)
    {
        return pipe_write_terminal_result(initial, error(status));
    }
#endif
    auto allocated = pipe_write_objects.create();
    if (!allocated)
    {
        return pipe_write_terminal_result(initial, error(allocated.status()));
    }
    const auto object = allocated.value();
    auto resolved = pipe_write_objects.resolve(object);
    if (!resolved)
    {
        runtime_failure = resolved.status();
        return pipe_write_terminal_result(initial, error(resolved.status()));
    }
    if (auto status = kernel.scheduler().retain_description(description_id); !status)
    {
        cancel_pipe_write(kernel, object);
        return pipe_write_terminal_result(initial, error(status));
    }
    auto& wait = *resolved.value();
    wait = initial;
    wait.capture(process, *own);
    auto registration = kernel.scheduler().arm_pipe_wait(
        sched::ThreadWaitReason::pipe_write,
        wait.pipe,
        pipe_write_needed(kernel, wait)
    );
    if (!registration)
    {
        const auto result = pipe_write_terminal_result(wait, error(registration.status()));
        cancel_pipe_write(kernel, object);
        return result;
    }
    wait.ticket = registration.value();
    wait.request = wait.ticket.generation;
    wait.slot = pipe_index(*slot, *own);
    if (auto* thread = kernel.scheduler().find_thread(wait.pid, wait.tid))
    {
        const auto origin = syscall_origins.identity(process, *thread);
        wait.origin_capture = origin.capture;
        if (syscall_origins.live(origin)
            && !syscall_origins.bind(origin, thread->native_frame, pipe_write_origin_binding(object, wait)))
        {
            syscall_origins.revoke(*thread);
        }
    }
    publish_pipe(
        wait.slot,
        {object, wait.ticket, wait.pipe, true, description->unix_write_pipe != sched::invalid_description}
    );
    emit_pipe_write(wait, false, "arm");
    emit_pipe_write_origin(kernel, process, object, wait);
    complete = false;
    return -11;
}
} // namespace runtime_detail
} // namespace ok::user::native
