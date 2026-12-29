#pragma once
#include "ok/abi/linux_unix_pathname.hpp"
#include "ok/abi/linux_unix_rights.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/user/unix_original_ofd.hpp"

namespace ok::user::native
{
// Immediate boot-CPU operation. Pin the original descriptor before copying
// address/capacity/stack arguments. Only accept needs a prepared publication.
template <
    abi::linux_user::Profile Selected,
    bool Native = false,
    typename FillArguments,
    typename CopyIn,
    typename CopyOut,
    typename Writable>
i64 unix_pathname(
    posix::PosixService& posix,
    sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process,
    abi::linux_user::UnixPathCall operation,
    std::array<u64, 6> arguments,
    FillArguments&& fill_arguments,
    CopyIn&& copy_in,
    CopyOut&& copy_out,
    Writable&& writable,
    u64* wait_key = nullptr
)
{
    using Call = abi::linux_user::UnixPathCall;
    using C = abi::linux_user::UnixPathCodec<Selected, Native>;
    auto failure = [&](Status status) -> i64
    {
        if (status.code() == StatusCode::not_initialized && operation == Call::sendto)
        {
            return -107;
        }
        if (status.code() == StatusCode::unsupported && (operation == Call::connect || operation == Call::sendto))
        {
            return -91;
        }
        if (status.code() == StatusCode::unsupported)
        {
            return -95;
        }
        if (operation == Call::bind && status.code() == StatusCode::already_exists)
        {
            return -98;
        }
        if (operation == Call::connect && status.code() == StatusCode::busy)
        {
            return -106;
        }
        return -syscall::ErrnoMapper::errno_for(status);
    };
    if (operation == Call::socket)
    {
        if (arguments[0] != 1)
        {
            return -97;
        }
        if (arguments[2])
        {
            return -93;
        }
        auto flags = C::decode_type(arguments[1]);
        if (!flags)
        {
            return failure(flags.status());
        }
        auto result = posix.unix_socket(flags.value(), (arguments[1] & 15) == C::datagram);
        return result ? static_cast<i64>(result.value()) : failure(result.status());
    }
    UnixOriginalDescription original{scheduler};
    const auto selected = original.acquire(process, arguments[0]);
    if (!selected)
    {
        return selected.code() == StatusCode::invalid_argument ? -88 : failure(selected);
    }
    auto filled = fill_arguments(arguments);
    if (!filled)
    {
        return failure(filled.status());
    }
    arguments = filled.value();
    if (!original.live())
    {
        return -9;
    }
    const auto id = original.description();
    const bool datagram = scheduler.open_description(id)->unix_datagram;
    if (operation == Call::shutdown)
    {
        auto result = scheduler.shutdown_unix(id, static_cast<u32>(arguments[1]));
        return result ? 0 : failure(result);
    }
    const auto publish_address = [&](u16 socket, bool peer, u64 address, u64 length, u32 capacity) -> i64
    {
        auto name = scheduler.unix_name(socket, peer);
        if (!name)
        {
            return name.status().code() == StatusCode::not_found ? -107 : failure(name.status());
        }
        if (capacity > 0x7fffffffu)
        {
            return -22;
        }
        std::array<u8, C::address_capacity + 1> bytes{};
        const usize size = C::encode_address(bytes, name.value().view());
        const usize count = capacity < size ? capacity : size;
        if (!writable(length, 4) || (count && (!C::range(address, count) || !writable(address, count))))
        {
            return -14;
        }
        if (!original.live())
        {
            return -9;
        }
        if (count && !copy_out(address, std::span<const u8>{bytes.data(), count}))
        {
            return -14;
        }
        if (!original.live())
        {
            return -9;
        }
        std::array<u8, 4> full{};
        C::store(full, size);
        if (!copy_out(length, std::span<const u8>{full}))
        {
            return -14;
        }
        return original.live() ? 0 : -9;
    };
    if (operation == Call::getsockname || operation == Call::getpeername)
    {
        const bool peer = operation == Call::getpeername;
        if (peer && !scheduler.unix_name(id, true))
        {
            return -107;
        }
        std::array<u8, 4> capacity{};
        if (!C::range(arguments[2], 4) || !copy_in(arguments[2], std::span<u8>{capacity}))
        {
            return -14;
        }
        if (!original.live())
        {
            return -9;
        }
        return publish_address(id, peer, arguments[1], arguments[2], static_cast<u32>(C::load(capacity)));
    }
    if (operation == Call::bind || operation == Call::connect)
    {
        if (arguments[2] < (operation == Call::bind || datagram ? 2u : 3u) || arguments[2] > C::address_capacity)
        {
            return -22;
        }
        const auto size = static_cast<usize>(arguments[2]);
        if (!C::range(arguments[1], size))
        {
            return -14;
        }
        std::array<u8, C::address_capacity> bytes{};
        if (auto copied = copy_in(arguments[1], std::span<u8>{bytes.data(), size}); !copied)
        {
            return failure(copied);
        }
        if (!original.live())
        {
            return -9;
        }
        if (datagram && operation == Call::connect && C::load(std::span<const u8>{bytes}.first(2)) == 0)
        {
            const auto result =
                scheduler.connect_unix_socket(id, nullptr, {process.pid(), posix.euid(), posix.egid()}, {});
            return result ? 0 : failure(result);
        }
        if (operation == Call::bind && size == 2 && C::load(std::span<const u8>{bytes}.first(2)) == 1)
        {
            const auto status = scheduler.bind_unix_abstract(id, {});
            return status ? 0 : failure(status);
        }
        auto path = C::decode_address({bytes.data(), size});
        if (!path)
        {
            return failure(path.status());
        }
        if (operation == Call::bind)
        {
            const auto result = posix.bind_unix_description(id, path.value().view());
            return result ? 0 : failure(result);
        }
        const auto result = posix.connect_unix_description(id, path.value().view(), wait_key);
        return result ? (result.value() ? 0 : -111) : failure(result.status());
    }
    if (operation == Call::listen)
    {
        // Negative backlog is zero; the scheduler uses a bounded minimum one.
        const auto backlog = static_cast<i32>(arguments[1]);
        const auto result = posix.listen_unix_description(id, backlog > 0 ? static_cast<usize>(backlog) : 0);
        return result ? 0 : failure(result);
    }
    if (operation == Call::accept || operation == Call::accept4)
    {
        const u64 flags = operation == Call::accept4 ? arguments[3] : 0;
        if (flags & ~(u64{C::nonblock} | C::cloexec))
        {
            return -22;
        }
        u32 capacity{};
        if (arguments[1])
        {
            if (!C::range(arguments[2], 4))
            {
                return -14;
            }
            std::array<u8, 4> bytes{};
            if (auto copied = copy_in(arguments[2], std::span<u8>{bytes}); !copied)
            {
                return failure(copied);
            }
            if (!original.live())
            {
                return -9;
            }
            capacity = static_cast<u32>(C::load(bytes));
            const usize copied = capacity < 2 ? capacity : 2;
            if (!writable(arguments[2], 4)
                || (copied && (!C::range(arguments[1], copied) || !writable(arguments[1], copied))))
            {
                return -14;
            }
        }
        if (!original.live())
        {
            return -9;
        }
        auto prepared = posix.prepare_unix_accept(
            id,
            ((flags & C::nonblock) ? posix::o_NONBLOCK : 0u) | ((flags & C::cloexec) ? posix::o_CLOEXEC : 0u)
        );
        if (!prepared)
        {
            return failure(prepared.status());
        }
        if (arguments[1])
        {
            if (auto error =
                    publish_address(prepared.value().description(), true, arguments[1], arguments[2], capacity))
            {
                return error;
            }
        }
        const auto result = prepared.value().commit();
        return result ? static_cast<i64>(result.value()) : failure(result.status());
    }
    if (operation == Call::sendto || operation == Call::recvfrom)
    {
        // The flagged or addressed forms (plain send/recv are the write and
        // read the Linux bootstrap forwards): one immediate transfer of up to
        // a pipe's capacity (EAGAIN when it would wait). The Linux bootstrap
        // parks a blocking caller on the stream's channel and retries.
        using M = abi::linux_user::UnixMessageCodec<Selected, Native>;
        const bool receive = operation == Call::recvfrom;
        const u64 flags = arguments[3];
        const u64 allowed = receive ? (datagram ? 0x20u : 0u) | M::dontwait | M::peek | 0x100u /* MSG_WAITALL */
                                    : M::dontwait | M::nosignal | 0x8000u /* MSG_MORE */;
        if (flags & ~allowed)
        {
            return -95;
        }
        if (!receive && !datagram && arguments[4] && arguments[5])
        {
            return -106; // EISCONN: a stream takes no address.
        }
        if (datagram && !receive && arguments[2] > sched::pipe_capacity)
        {
            return -90;
        }
        std::array<std::byte, sched::pipe_capacity> payload{};
        const usize length = static_cast<usize>(arguments[2] < payload.size() ? arguments[2] : payload.size());
        if (length && !(datagram && receive) && !C::range(arguments[1], length))
        {
            return -14;
        }
        if (!receive)
        {
            const auto destination = C::destination(arguments[4], arguments[5], copy_in);
            if (!destination)
            {
                return failure(destination.status());
            }
            if (length)
            {
                if (auto copied = copy_in(arguments[1], std::span<u8>{reinterpret_cast<u8*>(payload.data()), length});
                    !copied)
                {
                    return failure(copied);
                }
            }
            if (!original.live())
            {
                return -9;
            }
            const auto sent = posix.send_unix_rights(
                static_cast<i32>(arguments[0]),
                {payload.data(), length},
                {},
                (flags & M::dontwait) != 0,
                destination.value().view(),
                wait_key,
                scheduler.open_description(id)
            );
            return sent ? static_cast<i64>(sent.value()) : failure(sent.status());
        }
        if (datagram && arguments[4] && !arguments[5])
        {
            return -14;
        }
        u32 capacity{};
        if (arguments[4] && arguments[5])
        {
            if (!C::range(arguments[5], 4))
            {
                return -14;
            }
            std::array<u8, 4> bytes{};
            if (auto copied = copy_in(arguments[5], std::span<u8>{bytes}); !copied)
            {
                return failure(copied);
            }
            capacity = static_cast<u32>(C::load(bytes));
            const usize stored = datagram ? 0 : (capacity < 2 ? capacity : 2);
            if (!writable(arguments[5], 4)
                || (stored && (!C::range(arguments[4], stored) || !writable(arguments[4], stored))))
            {
                return -14;
            }
        }
        if (!datagram && length && !writable(arguments[1], length))
        {
            return -14;
        }
        if (!original.live())
        {
            return -9;
        }
        auto prepared = posix.prepare_unix_receive(
            static_cast<i32>(arguments[0]),
            {payload.data(), length},
            0,
            (flags & M::peek) != 0,
            false,
            (flags & M::dontwait) != 0,
            ~usize{0},
            scheduler.open_description(id)
        );
        if (!prepared)
        {
            return failure(prepared.status());
        }
        auto& operation_state = prepared.value();
        if (operation_state.bytes())
        {
            // A short packet only touches its own bytes.
            if (datagram
                && (!C::range(arguments[1], operation_state.bytes())
                    || !writable(arguments[1], operation_state.bytes())))
            {
                return -14;
            }
            if (auto output = copy_out(
                    arguments[1],
                    std::span<const u8>{reinterpret_cast<const u8*>(payload.data()), operation_state.bytes()}
                );
                !output)
            {
                return failure(output);
            }
        }
        if (datagram && arguments[4])
        {
            if (capacity > 0x7fffffffU)
            {
                return -22;
            }
            std::array<u8, C::address_capacity + 1> name{};
            const auto sender = operation_state.sender().view();
            const usize full = sender.empty() ? 0 : C::encode_address(name, sender);
            const usize count = capacity < full ? capacity : full;
            std::array<u8, 4> size{};
            C::store(size, full);
            if ((count
                 && (!C::range(arguments[4], count) || !copy_out(arguments[4], std::span<const u8>{name}.first(count))))
                || !copy_out(arguments[5], std::span<const u8>{size}))
            {
                return -14;
            }
        }
        else if (arguments[4] && arguments[5])
        {
            if (auto error = publish_address(id, true, arguments[4], arguments[5], capacity))
            {
                return error;
            }
        }
        const auto received = operation_state.commit();
        return received ? static_cast<i64>((flags & 0x20u) ? operation_state.message_size() : received.value())
                        : failure(received.status());
    }
    if (operation == Call::getsockopt || operation == Call::setsockopt)
    {
        const auto option = static_cast<u32>(arguments[2]);
        if (static_cast<u32>(arguments[1]) != C::sol_socket)
        {
            return -95;
        }
        const bool credentials = option == C::peercred;
        const bool send = option == C::sndbuf, receive = option == C::rcvbuf, pass = option == C::passcred;
        const bool reuse = option == C::reuseaddr;
        if (operation == Call::setsockopt)
        {
            if (static_cast<i32>(arguments[4]) < 4)
            {
                return -22;
            }
            std::array<u8, 4> input{};
            if (!C::range(arguments[3], 4) || !copy_in(arguments[3], std::span<u8>{input}))
            {
                return -14;
            }
            if (!original.live())
            {
                return -9;
            }
            if (!send && !receive && !pass && !reuse)
            {
                return -92;
            }
            const auto value = static_cast<u32>(C::load(input));
            const u32 doubled = value > 212992 ? 425984 : value * 2;
            const auto result = reuse  ? scheduler.unix_options(id, {}, {}, {}, value != 0)
                                : pass ? scheduler.unix_options(id, {}, {}, value != 0)
                                : send ? scheduler.unix_options(id, doubled < 4608 ? 4608 : doubled)
                                       : scheduler.unix_options(id, {}, doubled < 2304 ? 2304 : doubled);
            return result ? 0 : failure(result.status());
        }
        if (!credentials && !send && !receive && !pass && !reuse && option != C::so_type && option != C::so_error
            && option != C::so_domain && option != C::so_protocol)
        {
            return -92;
        }
        if (!C::range(arguments[4], 4))
        {
            return -14;
        }
        std::array<u8, 4> input{};
        if (auto copied = copy_in(arguments[4], std::span<u8>{input}); !copied)
        {
            return failure(copied);
        }
        if (!original.live())
        {
            return -9;
        }
        const usize length = credentials ? 12 : 4;
        const u32 capacity = static_cast<u32>(C::load(input));
        if (capacity > 0x7fffffffu)
        {
            return -22;
        }
        const usize copied = capacity < length ? capacity : length;
        if (!writable(arguments[4], 4)
            || (copied && (!C::range(arguments[3], copied) || !writable(arguments[3], copied))))
        {
            return -14;
        }
        if (!original.live())
        {
            return -9;
        }
        std::array<u8, 12> output{};
        if (credentials)
        {
            auto peer = posix.unix_peer_credentials(id);
            if (!peer && peer.status().code() == StatusCode::not_found)
            {
                peer = sched::UnixPeerCredentials{0, ~u32{0}, ~u32{0}};
            }
            if (!peer)
            {
                return failure(peer.status());
            }
            if (peer.value().pid > static_cast<u64>(__INT32_MAX__))
            {
                return -75;
            }
            C::store(std::span<u8>{output}.subspan(0, 4), peer.value().pid);
            C::store(std::span<u8>{output}.subspan(4, 4), peer.value().uid);
            C::store(std::span<u8>{output}.subspan(8, 4), peer.value().gid);
        }
        else
        {
            auto options = scheduler.unix_options(id);
            if (!options)
            {
                return failure(options.status());
            }
            const auto& values = options.value();
            C::store(
                std::span<u8>{output}.first(4),
                send                     ? values.send_buffer
                : receive                ? values.receive_buffer
                : pass                   ? values.pass_credentials
                : reuse                  ? values.reuse_address
                : option == C::so_type   ? (datagram ? C::datagram : C::stream)
                : option == C::so_domain ? OK_AF_UNIX
                                         : 0
            );
        }
        if (copied)
        {
            if (auto published = copy_out(arguments[3], std::span<const u8>{output.data(), copied}); !published)
            {
                return failure(published);
            }
        }
        if (!original.live())
        {
            return -9;
        }
        std::array<u8, 4> size{};
        C::store(size, copied);
        if (auto published = copy_out(arguments[4], std::span<const u8>{size}); !published)
        {
            return failure(published);
        }
        return original.live() ? 0 : -9;
    }
    return -95;
}
} // namespace ok::user::native
