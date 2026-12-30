#pragma once
#include "ok/abi/linux_socketpair.hpp"
#include "ok/abi/linux_tcp_data.hpp"
#include "ok/uapi/syscall.h"

namespace ok::abi::linux_user
{
enum class UnixPathCall : u8
{
    none,
    socket,
    bind,
    listen,
    connect,
    accept,
    accept4,
    getsockopt,
    setsockopt,
    getsockname,
    getpeername,
    shutdown,
    sendto,
    recvfrom,
    sendmsg,
    recvmsg
};

// Linux sockaddr_un has a two-byte target-endian family and 108 pathname bytes
// on every supported profile. The name ends at its first NUL or at the
// address length, as in Linux unix_mkname_bsd (the length may leave the NUL
// out). Abstract names include every supplied byte.
template <Profile Selected, bool Native = false>
requires SupportedProfile<Selected>
struct UnixPathCodec final
{
    static constexpr bool big_endian = Codec<Selected>::profile.big_endian;
    static constexpr usize path_capacity = 108, address_capacity = 110;
    static_assert(address_capacity == sched::unix_pathname_address_capacity);
    static_assert(path_capacity - 1 == sched::unix_pathname_text_capacity);
    static constexpr u64 word_mask = Codec<Selected>::word_mask;
    static constexpr u32 nonblock = Native ? OK_SOCK_NONBLOCK : OpenCodec<Selected>::nonblock;
    static constexpr u32 cloexec = Native ? OK_SOCK_CLOEXEC : OpenCodec<Selected>::cloexec;
    static constexpr u32 stream = Native ? OK_SOCK_STREAM : SocketPairCodec<Selected>::stream;
    static constexpr u32 sol_socket = Native ? OK_SOL_SOCKET : tcp_sol_socket[static_cast<usize>(Selected)];
    static constexpr u32 peercred = Native ? OK_SO_PEERCRED
                                           : (Selected == Profile::mips || Selected == Profile::mips64 ? 18u
                                              : Selected == Profile::ppc                               ? 21u
                                                                                                       : 17u);
    static constexpr u32 so_type = Native ? OK_SO_TYPE : tcp_so_type[static_cast<usize>(Selected)];
    static constexpr u32 so_domain = Native ? OK_SO_DOMAIN : tcp_so_domain[static_cast<usize>(Selected)];
    static constexpr u32 so_protocol = Native ? OK_SO_PROTOCOL : tcp_so_protocol[static_cast<usize>(Selected)];
    static constexpr u32 so_error = Native ? OK_SO_ERROR : tcp_so_error[static_cast<usize>(Selected)];

    static constexpr u32 sndbuf = Native ? OK_SO_SNDBUF : tcp_so_sndbuf[static_cast<usize>(Selected)],
                         rcvbuf = Native ? OK_SO_RCVBUF : tcp_so_rcvbuf[static_cast<usize>(Selected)];
    static constexpr u32 passcred = peercred - 1;
    static constexpr u32 reuseaddr = Native ? OK_SO_REUSEADDR : tcp_so_reuseaddr[static_cast<usize>(Selected)];

    static constexpr bool range(u64 address, usize bytes)
    {
        return address && bytes && address <= word_mask && bytes - 1 <= word_mask - address;
    }

    static constexpr u64 load(std::span<const u8> bytes)
    {
        u64 value{};
        for (usize i = 0; i < bytes.size(); ++i)
        {
            value |= static_cast<u64>(bytes[i]) << (8 * (big_endian ? bytes.size() - 1 - i : i));
        }
        return value;
    }

    static constexpr void store(std::span<u8> bytes, u64 value)
    {
        for (usize i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = static_cast<u8>(value >> (8 * (big_endian ? bytes.size() - 1 - i : i)));
        }
    }

    static Result<std::array<u64, 6>> socketcall_options(std::span<const u8> bytes)
    {
        if (!SocketPairCodec<Selected>::numbers.legacy_socketcall || bytes.size() != 20)
        {
            return Status::invalid_argument("invalid socketcall option arguments");
        }
        std::array<u64, 6> arguments{};
        for (usize index = 0; index < 5; ++index)
        {
            arguments[index] = load(bytes.subspan(index * 4, 4));
        }
        return arguments;
    }

    // Linux exchanges the two types on MIPS; the native interface has one numbering.
    static constexpr u32 datagram = Native ? OK_SOCK_DGRAM : SocketPairCodec<Selected>::datagram;
    static_assert(stream != datagram);

    template <class Copy>
    static Result<sched::UnixName> destination(u64 address, u64 size, Copy&& copy)
    {
        if (!address || !size)
        {
            return sched::UnixName{};
        }
        if (size > address_capacity || size < 3)
        {
            return Status::invalid_argument("invalid UNIX destination size");
        }
        if (!range(address, size))
        {
            return Status::fault("invalid UNIX destination");
        }
        std::array<u8, address_capacity> bytes{};
        auto name = std::span<u8>{bytes}.first(static_cast<usize>(size));
        if (auto status = copy(address, name); !status)
        {
            return status;
        }
        return decode_address(name);
    }

    static Result<u32> decode_type(u64 type)
    {
        if (type > 0xffffffffu || ((type & 0xf) != stream && (Native || (type & 0xf) != datagram))
            || (type & ~(u64{0xf} | nonblock | cloexec)))
        {
            return Status::unsupported("unsupported UNIX socket type");
        }
        return ((type & nonblock) ? posix::o_NONBLOCK : 0u) | ((type & cloexec) ? posix::o_CLOEXEC : 0u);
    }

    // The size counts the NUL that ends a pathname; an empty name is unnamed.
    static usize encode_address(std::span<u8, address_capacity + 1> bytes, std::string_view name)
    {
        store(bytes.first(2), 1);
        for (usize i = 0; i < name.size(); ++i)
        {
            bytes[2 + i] = static_cast<u8>(name[i]);
        }
        return 2 + name.size() + (!name.empty() && name.front() != 0);
    }

    static Result<sched::UnixName> decode_address(std::span<const u8> bytes)
    {
        if (bytes.size() < 3 || bytes.size() > address_capacity || load(bytes.first(2)) != 1)
        {
            return Status::invalid_argument("UNIX pathname address has another family or size");
        }
        sched::UnixName path;
        for (usize i = 2; i < bytes.size(); ++i)
        {
            if (bytes[2] && !bytes[i])
            {
                return path;
            }
            if (!path.append(static_cast<char>(bytes[i])))
            {
                return Status::name_too_long("UNIX pathname exceeds 108 bytes");
            }
        }
        return path;
    }
};
} // namespace ok::abi::linux_user
