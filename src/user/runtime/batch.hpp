#pragma once
#include "ok/abi/linux_mmsg.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
// The locked dispatch owns the current image until it returns or parks.
struct BatchAccess
{
    const hw::AddressSpace& space;
    bool active{true};

    bool live() const
    {
        return active;
    }

    void reset()
    {
        active = false;
    }

    Status read(u64 address, std::span<std::byte> bytes)
    {
        return uaccess::copy_from_user(space, bytes.data(), address, bytes.size());
    }

    Status write(u64 address, std::span<const std::byte> bytes)
    {
        return uaccess::copy_to_user(space, address, bytes.data(), bytes.size());
    }

    Status range(uptr address, usize size, bool output)
    {
        return uaccess::user_range(space, address, size, output) ? Status{} : Status::fault();
    }
};

template <lu::Profile P>
i64 tcp_batch_message(
    Kernel& kernel,
    net::TcpStreamHandle stream,
    BatchAccess& access,
    const lu::UdpRequest& request,
    bool receive,
    bool prior_message
)
{
    using Message = lu::UnixMessageCodec<P>;
    if ((!receive && (request.address || request.control_length))
        || (request.flags & ~(lu::UdpConstants<P>::msg_oob | (receive ? 0x42u : 0x4040u))))
    {
        return -95;
    }
    auto& service = kernel.native_tcp();
    const auto snapshot = service.snapshot(stream);
    if (!snapshot || !snapshot.value().endpoint || snapshot.value().endpoint->kind != net::tcp::HandleKind::connection)
    {
        return receive ? -107 : -32;
    }
    if (request.flags & lu::UdpConstants<P>::msg_oob)
    {
        return receive ? -22 : -95;
    }
    const auto pump = [&]()
    {
        auto iss = [&](net::tcp::Endpoint local, net::tcp::Endpoint peer)
        { return kernel.native_tcp_iss(local, peer); };
        return service.endpoints().loopback(service.now(), iss);
    };
    if (!pump())
    {
        return -5;
    }
    std::array<std::byte, 1024> buffer{};
    auto copy = [&](u64 at, std::span<u8> bytes) { return access.read(at, std::as_writable_bytes(bytes)); };
    usize total{};
    for (usize i = 0; i < request.vector_count; ++i)
    {
        auto vector = lu::UdpCallDecoder<P>::message_vector(request.vectors, i, copy);
        if (!vector)
        {
            return total ? static_cast<i64>(total) : -14;
        }
        auto address = vector.value().address;
        auto left = vector.value().length;
        while (left)
        {
            const auto protocol = service.endpoints().state(*snapshot.value().endpoint);
            if (!protocol || protocol.value().terminal)
            {
                return total ? static_cast<i64>(total) : -5;
            }
            const usize skipped = (request.flags & 2) ? total : 0;
            u32 semantic{};
            // Batch completion translates generic errno values to the caller's profile.
            const auto ready = TcpImmediateRuntime::transfer_ready(
                service,
                stream,
                protocol.value().transport,
                {},
                {.send = !receive, .done = total, .skipped = skipped, .prior_message = prior_message},
                semantic
            );
            if (!ready && !total)
            {
                return semantic ? -static_cast<i64>(semantic) : -syscall::ErrnoMapper::errno_for(ready.status());
            }
            if (!ready || !ready.value())
            {
                break;
            }
            const usize count = left < buffer.size() ? left : buffer.size();
            auto piece = std::span{buffer}.first(count);
            if (!receive && !access.read(address, piece))
            {
                return total ? static_cast<i64>(total) : -14;
            }
            auto moved = receive ? service.peek(stream, piece, skipped) : service.write(stream, piece);
            if (!moved)
            {
                if (!total)
                {
                    return -syscall::ErrnoMapper::errno_for(moved.status());
                }
                break;
            }
            const auto n = moved.value();
            if (receive && n)
            {
                if (!access.write(address, piece.first(n)))
                {
                    return total ? static_cast<i64>(total) : -14;
                }
                if (!(request.flags & 2) && !service.read(stream, piece.first(n)))
                {
                    return -5;
                }
            }
            total += n;
            if (n && snapshot.value().local.address.loopback() && !(receive && (request.flags & 2)) && !pump())
            {
                return static_cast<i64>(total);
            }
            left -= n;
            address += n;
            if (n < count)
            {
                break;
            }
        }
        if (left)
        {
            break;
        }
    }
    if (receive)
    {
        std::array<std::byte, Message::word_bytes> zeros{};
        if (!access.write(request.message + Message::control_length_offset, zeros)
            || !access.write(request.message + Message::name_length_offset, std::span{zeros}.first(4))
            || !access.write(request.message + Message::flags_offset, std::span{zeros}.first(4)))
        {
            return -14;
        }
    }
    return static_cast<i64>(total);
}

template <lu::Profile P>
i64 batch_messages(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    sched::ThreadControlBlock& thread,
    linux_udp::OperationScratch& scratch,
    bool& complete
)
{
    using Codec = lu::Codec<P>;
    using Bridge = lu::NativeBridge<P>;
    using Message = lu::UnixMessageCodec<P>;
    constexpr auto calls = lu::batch_numbers<P>;
    const auto& frame = thread.native_frame;
    const auto number = Bridge::snapshot(frame).integer[Codec::profile.number_register];
    const bool single = !calls.matches(number);
    const auto call = lu::tcp_call<P>(number);
    const bool address = call == lu::TcpCall::sendto || call == lu::TcpCall::recvfrom;
    const bool message = call == lu::TcpCall::sendmsg || call == lu::TcpCall::recvmsg;
    const bool receive = single ? linux_bootstrap::route_receive(call) : number != calls.send;
    auto& space = process.resources().native_space;
    const auto copy = [&](u64 at, std::span<u8> bytes)
    { return uaccess::copy_from_user(space, bytes.data(), at, bytes.size()); };
    const auto args = Bridge::decode_call_copying_stack(frame, single ? (address ? 6 : 3) : receive ? 5 : 4, copy);
    if (!args)
    {
        return -14;
    }
    const auto& a = args.value().arguments;
    const auto fd = static_cast<i32>(a[0]);
    const auto flags = static_cast<u32>(!single || address ? a[3] : message ? a[2] : 0);
    auto& scheduler = kernel.scheduler();
    u64 installation{};
    const auto pin = scheduler.pin_descriptor(process.resources(), fd, true, {}, &installation);
    if (!pin || (thread.batch_installation && thread.batch_installation != installation))
    {
        return -9;
    }
    const bool local = pin->unix_endpoint || pin->unix_write_pipe != sched::invalid_description;
    if (single && !pin->route.socket)
    {
        return -9;
    }
    if (!pin->route.socket && !local && !pin->native_udp_handle && !pin->native_tcp_handle)
    {
        return -88;
    }
    const bool timed = !single && receive && a[4];
    const auto format = number == calls.time64 ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;
    std::array<u8, 16> timeout{};
    auto record = std::span{timeout}.first(Codec::timespec_size(format));
    constexpr u64 second = 1'000'000'000;
    u64 deadline = thread.batch_deadline;
    if (timed && !thread.batch_installation)
    {
        if (!copy(a[4], record))
        {
            return -14;
        }
        auto duration = Codec::decode_timespec(record, format);
        if (!duration || duration.value().seconds < 0)
        {
            return -22;
        }
        const auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return -5;
        }
        const u64 seconds = duration.value().seconds, nanos = duration.value().nanoseconds;
        deadline = now.value() > ~u64{0} - nanos || seconds > (~u64{0} - nanos - now.value()) / second
                       ? ~u64{0}
                       : now.value() + seconds * second + nanos;
    }
    const posix::PosixService::FileBinding binding(kernel.posix(), fd, &pin);
    u32 done{};
    bool short_write = false;
    const auto one = [&](u64 header, u32 options) -> i64
    {
        if (pin->route.socket)
        {
            if (single)
            {
                return linux_bootstrap::route_dump<P>(kernel, process, call, a);
            }
            return linux_bootstrap::route_dump<P>(
                kernel,
                process,
                receive ? lu::TcpCall::recvmsg : lu::TcpCall::sendmsg,
                {a[0], header, options}
            );
        }
        if (local)
        {
            return unix_message<P>(
                kernel.posix(),
                receive,
                fd,
                header,
                options,
                copy,
                [&](u64 address, std::span<const u8> bytes)
                { return uaccess::copy_to_user(space, address, bytes.data(), bytes.size()); },
                [&](u64 address, usize size) { return uaccess::user_range(space, address, size, true); },
                [&] { return scheduler.unix_name(pin.id(), true); },
                nullptr,
                &short_write
            );
        }
        const net::ServiceScope gate{net::ServiceScope::Access::update};
        auto raw = Bridge::snapshot(frame);
        raw.integer[Codec::profile.argument_registers[1]] = header;
        raw.integer[Codec::profile.argument_registers[2]] = options;
        auto decode = [&] { return lu::UdpCallDecoder<P>::decode_message(raw, receive, copy); };
        BatchAccess access{space};
        if (pin->native_tcp_handle)
        {
            const auto request = decode();
            if (!request)
            {
                return -syscall::ErrnoMapper::errno_for(request.status());
            }
            const auto moved =
                tcp_batch_message<P>(kernel, pin->native_tcp_handle, access, request.value(), receive, done != 0);
            if (!kernel.native_tcp_waits().notify_changed() && moved <= 0)
            {
                return -5;
            }
            short_write = !receive && moved >= 0 && static_cast<u64>(moved) < request.value().count;
            return moved;
        }
        i64 result{};
        auto publish = [&](i64 value)
        {
            result = value;
            return Status{};
        };
        Status release{};
        const auto status = scratch.run<P>(kernel, process, access, decode, publish, release);
        if (!status || !release)
        {
            return status.code() == StatusCode::message_size ? -90 : -5;
        }
        // The batch forces DONTWAIT internally. Honor the caller's blocking
        // mode once all queued datagrams and pending errors are exhausted.
        if (receive && result == -static_cast<i64>(*lu::UdpConstants<P>::errno_number(lu::UdpErrno::e_again))
            && !(flags & (Message::dontwait | linux_udp::ReceiveScratch::errqueue)) && !(pin->flags & posix::o_NONBLOCK)
            && !(done && (flags & 0x10000u)))
        {
            const auto state = kernel.native_udp().readiness(pin->native_udp_handle);
            if (state && state.value().read_shutdown)
            {
                return 0;
            }
        }
        // The immediate UDP adapter has already translated the profile's errno.
        if constexpr (P == lu::Profile::mips || P == lu::Profile::mips64)
        {
            for (u32 i = 0; i < static_cast<u32>(lu::UdpErrno::count); ++i)
            {
                const auto error = static_cast<lu::UdpErrno>(i);
                if (result == -static_cast<i64>(*lu::UdpConstants<P>::errno_number(error)))
                {
                    return -static_cast<i64>(*lu::UdpConstants<lu::Profile::x86_64>::errno_number(error));
                }
            }
            if (result == -static_cast<i64>(lu::tcp_errno_econnrefused[static_cast<usize>(P)]))
            {
                return -111;
            }
        }
        return result;
    };

    constexpr usize stride = Message::header_bytes + Message::word_bytes;
    const u32 count = single ? 1 : static_cast<u32>(a[2]);
    while (done < count && done < 1024)
    {
        const u64 offset = done * stride;
        if (!single && !Message::range(a[1], offset + stride))
        {
            return done ? static_cast<i64>(done) : -14;
        }
        const u64 header = a[1] + offset;
        // The batch owns the wait and timeout. Each receive is an immediate
        // attempt, including the first on a blocking description.
        const u32 options = receive ? (flags & ~0x10000u) | Message::dontwait : flags;
        // A retry can arrive without the dispatcher's network hold. Keep
        // route producers out from the empty check through the deadline arm.
        std::optional<net::ServiceScope> route_receive;
        if (receive && pin->route.socket)
        {
            route_receive.emplace();
        }
        const i64 moved = one(header, options);
        if (moved < 0)
        {
            if (moved == -32 && !pin->native_udp_handle && !(flags & Message::nosignal))
            {
                queue_pipe_sigpipe(kernel, process, thread.tid);
            }
            if (done)
            {
                break;
            }
            if (moved != -11 || (flags & Message::dontwait) || (pin->flags & posix::o_NONBLOCK))
            {
                return moved;
            }
            const auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return -5;
            }
            u64 socket_deadline = thread.batch_socket_deadline;
            if (!thread.batch_installation && !local)
            {
                const net::ServiceScope gate;
                u64 timeout_us{};
                if (pin->route.socket)
                {
                    timeout_us = receive ? pin->route.timeout_us : 0;
                }
                else if (pin->native_tcp_handle)
                {
                    const auto stream = kernel.native_tcp().snapshot(pin->native_tcp_handle);
                    if (!stream)
                    {
                        return -5;
                    }
                    const auto& options = stream.value().options;
                    timeout_us = receive ? options.receive_timeout_us : options.send_timeout_us;
                }
                else if (receive)
                {
                    const auto options = kernel.native_udp().options(pin->native_udp_handle);
                    if (!options)
                    {
                        return -5;
                    }
                    timeout_us = options.value().receive_timeout_us;
                }
                if (timeout_us == TcpTimeout<P>::immediate)
                {
                    return -11;
                }
                if (timeout_us)
                {
                    socket_deadline =
                        timeout_us > (~u64{0} - now.value()) / 1000 ? ~u64{0} : now.value() + timeout_us * 1000;
                }
            }
            if (timed && now.value() >= deadline && (!socket_deadline || deadline <= socket_deadline))
            {
                break;
            }
            if (socket_deadline && now.value() >= socket_deadline)
            {
                return -11;
            }
            // Recheck under the service gate on the next tick. No pin crosses a park.
            const auto key = pin->route.socket ? sched::route_wait_key(pin.id()) : 0x4d00000000000000ULL | thread.tid;
            auto ticket = scheduler.register_current_wait(sched::ThreadWaitReason::device_read, key);
            if (!ticket)
            {
                return -11;
            }
            auto retry = now.value() > ~u64{0} - 1'000'000 ? ~u64{0} : now.value() + 1'000'000;
            if (timed && deadline < retry)
            {
                retry = deadline;
            }
            if (socket_deadline && socket_deadline < retry)
            {
                retry = socket_deadline;
            }
            const sched::AddressSpaceGate::Hold hold(process.resources().mm);
            const auto identity = syscall_origins.identity(process, thread);
            if (identity.capture && !syscall_origins.bind_module_call(identity, frame, {ticket.value(), fd, key}))
            {
                syscall_origins.revoke(thread);
            }
            if (!scheduler.arm_wait_deadline(ticket.value(), retry, sched::DeadlineAction::retry))
            {
                scheduler.cancel_current_wait(ticket.value());
                return -11;
            }
            thread.batch_installation = installation;
            thread.batch_deadline = deadline;
            thread.batch_socket_deadline = socket_deadline;
            complete = false;
            return -11;
        }
        if (single)
        {
            return moved;
        }
        std::array<u8, 4> length{};
        Message::store(length, moved);
        if (!uaccess::copy_to_user(space, header + Message::header_bytes, length.data(), 4))
        {
            if (!done)
            {
                return -14;
            }
            break;
        }
        ++done;
        if (short_write || (pin->native_tcp_handle && !moved && receive))
        {
            break;
        }
    }
    if (timed)
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now)
        {
            return -5;
        }
        const u64 left = deadline > now.value() ? deadline - now.value() : 0;
        if (!Codec::encode_timespec(record, format, {static_cast<i64>(left / second), static_cast<i64>(left % second)})
            || !uaccess::copy_to_user(space, a[4], record.data(), record.size()))
        {
            return -14;
        }
    }
    return done;
}
} // namespace runtime_detail
} // namespace ok::user::native
