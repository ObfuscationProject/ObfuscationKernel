#pragma once

#include <ok/abi/linux_tcp_data.hpp>
#include <ok/abi/linux_udp_call.hpp>
#include <ok/abi/linux_unix_rights.hpp>
#include <ok/uapi/syscall.h>
#include <ok/user/native_pipe_vectors.hpp>

namespace ok::user::native
{
struct TcpRequest
{
    abi::linux_user::TcpCall operation{};
    bool linux{};
    std::array<u64, 6> arguments{};
};

// Only metadata crosses a sleep. Each payload copy checks the current mapping.
struct TcpTransfer
{
    TcpRequest request{};
    std::array<PipeVector, 64> vectors{};
    usize count{}, total{}, index{}, offset{}, done{};
    u64 peek_head{};
    bool send{}, peek{}, discard{}, wait_all{}, dont_wait{}, no_signal{}, urgent{};

    [[nodiscard]] bool peek_displaced(u64 consumed) const
    {
        return peek && done && peek_head != consumed;
    }

    [[nodiscard]] bool accepting() const
    {
        return request.operation == abi::linux_user::TcpCall::accept
               || request.operation == abi::linux_user::TcpCall::accept4;
    }
};

template <abi::linux_user::Profile Target, class Access>
requires requires(Access& access, u64 address, std::span<std::byte> bytes) {
    { access.read(address, bytes) } -> std::same_as<Status>;
}
Status import_tcp_transfer(Access& access, TcpTransfer& io)
{
    namespace lu = abi::linux_user;
    using Call = lu::TcpCall;
    using Message = lu::UnixMessageCodec<Target>;
    using Constants = lu::UdpConstants<Target>;
    const auto& request = io.request;
    const auto& a = request.arguments;
    const auto call = request.operation;
    if (io.accepting())
    {
        return {};
    }
    io.send = call == Call::write || call == Call::writev || call == Call::sendto || call == Call::sendmsg;
    const bool message = call == Call::sendmsg || call == Call::recvmsg;
    const bool addressed = call == Call::sendto || call == Call::recvfrom;
    const u32 flags = message ? a[2] : addressed ? a[3] : 0;
    const u32 dontwait = request.linux ? *Constants::message(lu::UdpMessage::dontwait) : OK_MSG_DONTWAIT;
    const u32 peek = request.linux ? *Constants::message(lu::UdpMessage::peek) : OK_MSG_PEEK;
    const u32 nosignal = request.linux ? *Constants::message(lu::UdpMessage::nosignal) : OK_MSG_NOSIGNAL;
    const u32 waitall = request.linux ? *Constants::message(lu::UdpMessage::waitall) : 0;
    const u32 trunc = request.linux ? *Constants::message(lu::UdpMessage::trunc) : 0;
    const u32 urgent = request.linux ? Constants::msg_oob : 0;
    if (flags & ~(dontwait | urgent | (io.send ? nosignal : peek | waitall | trunc)))
    {
        return Status::unsupported("unsupported TCP message flags");
    }
    io.urgent = flags & urgent;
    io.dont_wait = flags & dontwait;
    io.no_signal = flags & nosignal;
    io.peek = flags & peek;
    io.discard = flags & trunc;
    io.wait_all = flags & waitall;

    u64 array = a[1], count = a[2], name = a[4], length = a[5];
    constexpr usize word = Message::word_bytes;
    if (message)
    {
        std::array<u8, Message::header_bytes> header{};
        if (auto status = access.read(a[1], std::as_writable_bytes(std::span{header})); !status)
        {
            return status;
        }
        const auto field = [&](usize at, usize size = Message::word_bytes)
        { return Message::load(std::span{header}.subspan(at, size)); };
        array = field(Message::vectors_offset);
        count = field(Message::vector_count_offset);
        name = field(0);
        length = field(Message::name_length_offset, 4);
        if (io.send && field(Message::control_length_offset))
        {
            return Status::unsupported("TCP ancillary data is not supported");
        }
    }
    // TCP ignores the destination after the socket layer copies it.
    if ((call == Call::sendto || call == Call::sendmsg) && name)
    {
        const auto size = static_cast<u32>(length);
        if (size > 128)
        {
            return Status::invalid_argument("invalid TCP destination length");
        }
        std::array<std::byte, 128> ignored{};
        if (size)
        {
            if (auto status = access.read(name, std::span{ignored}.first(size)); !status)
            {
                return status;
            }
        }
    }
    const u64 limit = request.linux ? (lu::Codec<Target>::word_mask >> 1) : (~uptr{0} >> 1);
    if (!message && call != Call::readv && call != Call::writev)
    {
        if (count > limit)
        {
            return Status::invalid_argument("TCP count exceeds ssize range");
        }
        io.vectors[0] = {static_cast<uptr>(array), static_cast<usize>(count)};
        io.count = 1;
        io.total = static_cast<usize>(count);
        return {};
    }
    if (count > PipeVectors::call_limit)
    {
        return message ? Status::message_size("TCP message vector limit")
                       : Status::invalid_argument("TCP vector limit");
    }
    if (count && !Message::range(array, count * 2 * word))
    {
        return Status::fault("TCP vector array wraps");
    }
    // A longer list keeps its first vectors that are not empty: the stream
    // transfer ends short.
    const bool clipped = count > io.vectors.size();
    u64 given{};
    for (usize i = 0; i < count; ++i)
    {
        std::array<u8, 2 * word> bytes{};
        if (auto status = access.read(array + i * bytes.size(), std::as_writable_bytes(std::span{bytes})); !status)
        {
            return status;
        }
        const auto size = Message::load(std::span{bytes}.last(word));
        if (size > limit - given)
        {
            return Status::invalid_argument("TCP vector total exceeds ssize range");
        }
        given += size;
        if (clipped && (!size || io.count == io.vectors.size()))
        {
            continue;
        }
        const auto base = Message::load(std::span{bytes}.first(word));
        io.vectors[io.count++] = {static_cast<uptr>(base), static_cast<usize>(size)};
        io.total += static_cast<usize>(size);
    }
    return {};
}

} // namespace ok::user::native
