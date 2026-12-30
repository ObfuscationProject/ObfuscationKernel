#pragma once
#include "ok/abi/linux_unix_pathname.hpp"
#include "ok/abi/linux_unix_rights.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"

namespace ok::user::native
{
// The vectors of one message, eight in memory at a time: a program may pass
// 1024. Up to eight are read once. A longer list is read again by each pass.
template <typename C>
class UnixVectorWindow final
{
public:
    explicit UnixVectorWindow(const abi::linux_user::UnixMessageHeader& header)
        : address_{header.vectors}
        , count_{static_cast<usize>(header.vector_count)}
    {
    }

    template <typename CopyIn>
    Result<abi::linux_user::UnixMessageVector> at(usize index, CopyIn& copy_in)
    {
        const auto first = index / slots * slots;
        if (!held_ || first != first_)
        {
            const auto count = count_ - first < slots ? count_ - first : slots;
            if (auto status = copy_in(address_ + first * stride, std::span<u8>{bytes_}.first(count * stride)); !status)
            {
                return status;
            }
            first_ = first;
            held_ = true;
        }
        return C::decode_vector(std::span<const u8>{bytes_}.subspan((index - first_) * stride, stride));
    }

private:
    static constexpr usize slots = 8, stride = C::word_bytes * 2;
    u64 address_;
    usize count_, first_{0};
    bool held_{false};
    std::array<u8, slots * stride> bytes_{};
};

// Immediate bounded message operation. All user-copy happens while a move-only
// receive owns the stream preview and exact descriptor reservations. A receive
// with a name buffer gets the name that `peer` returns, if any.
template <
    abi::linux_user::Profile Profile,
    bool Native = false,
    typename CopyIn,
    typename CopyOut,
    typename Writable,
    typename Peer>
i64 unix_message(
    posix::PosixService& posix,
    bool receive,
    u64 fd,
    u64 address,
    u64 flags,
    CopyIn&& copy_in,
    CopyOut&& copy_out,
    Writable&& writable,
    Peer&& peer,
    u64* wait_key = nullptr,
    bool* short_write = nullptr
)
{
    using C = abi::linux_user::UnixMessageCodec<Profile, Native>;
    auto error = [](Status status) -> i64 { return -syscall::ErrnoMapper::errno_for(status); };
    if (fd > static_cast<u64>(__INT32_MAX__))
    {
        return -9;
    }
    const auto socket = posix.pin(static_cast<i32>(fd));
    if (!socket)
    {
        return -9;
    }
    const bool datagram = socket->unix_datagram;
    const auto endpoint = socket->unix_endpoint;
    const auto original = [&]
    {
        // A single-threaded pin is borrowed. A copy callback can reuse its slot.
        if (socket.referenced() || !endpoint)
        {
            return true;
        }
        const auto current = posix.pin(static_cast<i32>(fd));
        return current && current->unix_endpoint == endpoint;
    };
    const u64 allowed =
        receive ? (datagram ? 0x20u : 0u) | C::dontwait | C::peek | C::cmsg_cloexec : C::dontwait | C::nosignal;
    if (flags & ~allowed)
    {
        return -95;
    }
    if (!C::range(address, C::header_bytes))
    {
        return -14;
    }
    std::array<u8, C::header_bytes> header_bytes{};
    if (auto status = copy_in(address, std::span<u8>{header_bytes}); !status)
    {
        return error(status);
    }
    auto decoded = C::decode_header(header_bytes);
    if (!decoded)
    {
        return error(decoded.status());
    }
    const auto header = decoded.value();
    if (Native && (header.name || header.name_length))
    {
        return error(Status::unsupported("native UNIX messages have no name"));
    }
    if (header.name && header.name_length > 0x7fffffffU) // Without a name the length counts for nothing.
    {
        return -22;
    }
    if (!datagram && !receive && header.name && header.name_length)
    {
        return -106; // EISCONN: a stream takes no address.
    }
    UnixVectorWindow<C> vectors{header};
    usize payload_length{};
    bool clipped = false;
    for (usize index = 0; index < header.vector_count; ++index)
    {
        const auto vector = vectors.at(index, copy_in);
        if (!vector)
        {
            return error(vector.status());
        }
        const auto room = sched::pipe_capacity - payload_length;
        clipped |= vector.value().length > room;
        if (datagram && !receive && vector.value().length > room)
        {
            return -90;
        }
        payload_length += static_cast<usize>(vector.value().length < room ? vector.value().length : room);
    }
    std::array<std::byte, sched::pipe_capacity> payload;
    constexpr usize credential_length = C::cmsg_header_bytes + 12;
    constexpr usize credential_space = (credential_length + C::word_bytes - 1) & ~(C::word_bytes - 1);
    std::array<u8, C::max_control_bytes + credential_space> control{};
    if (!receive)
    {
        if (header.control_length > C::max_control_bytes)
        {
            return -90;
        }
        if (header.control_length)
        {
            if (auto status =
                    copy_in(header.control, std::span<u8>{control.data(), static_cast<usize>(header.control_length)});
                !status)
            {
                return error(status);
            }
        }
        auto rights = C::decode_rights({control.data(), static_cast<usize>(header.control_length)});
        if (!rights)
        {
            return error(rights.status());
        }
        usize copied{};
        for (usize index = 0; index < header.vector_count && copied < payload_length; ++index)
        {
            const auto vector = vectors.at(index, copy_in);
            if (!vector)
            {
                return error(vector.status());
            }
            const auto [address, length] = vector.value();
            const auto remaining = payload_length - copied;
            const auto count = static_cast<usize>(length < remaining ? length : remaining);
            if (count)
            {
                if (auto status =
                        copy_in(address, std::span<u8>{reinterpret_cast<u8*>(payload.data() + copied), count});
                    !status)
                {
                    return error(status);
                }
            }
            copied += count;
        }
        if (copied != payload_length) // Another thread shortened a vector: the rest was never written.
        {
            return -14;
        }
        auto destination =
            abi::linux_user::UnixPathCodec<Profile, Native>::destination(header.name, header.name_length, copy_in);
        if (!destination)
        {
            return error(destination.status());
        }
        if (!original())
        {
            return -9;
        }
        const auto result = posix.send_unix_rights(
            static_cast<i32>(fd),
            {payload.data(), payload_length},
            {rights.value().descriptors.data(), rights.value().count},
            (flags & C::dontwait) != 0,
            destination.value().view(),
            wait_key,
            socket.get()
        );
        if (!result && datagram)
        {
            if (result.status().code() == StatusCode::not_initialized)
            {
                return -107;
            }
            if (result.status().code() == StatusCode::unsupported)
            {
                return -91;
            }
        }
        if (short_write && result)
        {
            *short_write = clipped || result.value() < payload_length;
        }
        return result ? static_cast<i64>(result.value()) : error(result.status());
    }
    if (!writable(address, C::header_bytes))
    {
        return -14;
    }
    const usize reserved =
        header.control_length < credential_space ? static_cast<usize>(header.control_length) : credential_space;
    if (!original())
    {
        return -9;
    }
    auto prepared = posix.prepare_unix_receive(
        static_cast<i32>(fd),
        {payload.data(), payload_length},
        C::descriptor_capacity(header.control_length),
        (flags & C::peek) != 0,
        (flags & C::cmsg_cloexec) != 0,
        (flags & C::dontwait) != 0,
        C::descriptor_capacity(header.control_length - reserved),
        socket.get()
    );
    if (!prepared)
    {
        return error(prepared.status());
    }
    auto& operation = prepared.value();
    usize prefix{};
    bool truncated = operation.control_truncated();
    if (auto sender = operation.credentials())
    {
        truncated |= reserved < credential_length;
        if (reserved >= C::cmsg_header_bytes)
        {
            prefix = reserved;
            auto out = std::span<u8>{control};
            C::store(out.first(C::word_bytes), reserved < credential_length ? reserved : credential_length);
            C::store(out.subspan(C::word_bytes, 4), C::socket_level);
            C::store(out.subspan(C::word_bytes + 4, 4), 2);
            C::store(out.subspan(C::cmsg_header_bytes, 4), sender->pid);
            C::store(out.subspan(C::cmsg_header_bytes + 4, 4), sender->uid);
            C::store(out.subspan(C::cmsg_header_bytes + 8, 4), sender->gid);
        }
    }
    auto encoded = C::encode_rights(
        std::span<u8>{control}.subspan(prefix),
        operation.descriptors(),
        header.control_length - prefix
    );
    if (!encoded)
    {
        return error(encoded.status());
    }
    const auto output_length = prefix + encoded.value();
    // Unused trailing iovecs and absent ancillary output need no writable
    // mapping. A refusal here cancels every temporary hold and reservation.
    if (output_length && !writable(header.control, output_length))
    {
        return -14;
    }
    usize checked{};
    for (usize index = 0; index < header.vector_count && checked < operation.bytes(); ++index)
    {
        const auto vector = vectors.at(index, copy_in);
        if (!vector)
        {
            return error(vector.status());
        }
        const auto [address, length] = vector.value();
        const auto remaining = operation.bytes() - checked;
        const auto count = static_cast<usize>(length < remaining ? length : remaining);
        if (count && !writable(address, count))
        {
            return -14;
        }
        checked += count;
    }
    usize copied{};
    for (usize index = 0; index < header.vector_count && copied < operation.bytes(); ++index)
    {
        const auto vector = vectors.at(index, copy_in);
        if (!vector)
        {
            return error(vector.status());
        }
        const auto [address, length] = vector.value();
        const auto remaining = operation.bytes() - copied;
        const auto count = static_cast<usize>(length < remaining ? length : remaining);
        if (count)
        {
            if (auto status =
                    copy_out(address, std::span<const u8>{reinterpret_cast<const u8*>(payload.data() + copied), count});
                !status)
            {
                return error(status);
            }
        }
        copied += count;
    }
    if (output_length)
    {
        if (auto status = copy_out(header.control, std::span<const u8>{control.data(), output_length}); !status)
        {
            return error(status);
        }
    }
    // As Linux reports it: the whole length, of which the buffer may hold less.
    usize name_length{};
    if (const Result<sched::UnixName> name = header.name
                                                 ? (datagram ? Result<sched::UnixName>{operation.sender()} : peer())
                                                 : Status::not_found("no name wanted");
        name && !name.value().view().empty())
    {
        using Address = abi::linux_user::UnixPathCodec<Profile>;
        std::array<u8, Address::address_capacity + 1> bytes{};
        name_length = Address::encode_address(bytes, name.value().view());
        const usize count = header.name_length < name_length ? static_cast<usize>(header.name_length) : name_length;
        if (count && (!C::range(header.name, count) || !copy_out(header.name, std::span<const u8>{bytes}.first(count))))
        {
            return -14;
        }
    }
    C::encode_result(
        header_bytes,
        name_length,
        output_length,
        truncated,
        (flags & C::cmsg_cloexec) != 0,
        operation.bytes() < operation.message_size()
    );
    if (auto status = copy_out(address, std::span<const u8>{header_bytes}); !status)
    {
        return error(status);
    }
    const auto result = operation.commit();
    return result ? static_cast<i64>((flags & 0x20u) ? operation.message_size() : result.value())
                  : error(result.status());
}
} // namespace ok::user::native
