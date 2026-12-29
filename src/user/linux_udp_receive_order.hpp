#pragma once

#include "ok/abi/linux_udp_address.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/net/native_udp.hpp"

#include <bit>
#include <concepts>

namespace ok::user::native::linux_udp
{

struct ReceiveOutput
{
    u64 payload{}, count{}, source{}, source_length{};
    u32 flags{};
    // A message's header and vectors (UdpRequest); `payload` is unused then.
    u64 message{}, vectors{};
    u32 vector_count{};
    u64 control{}, control_length{};
};

// Moves `bytes` from or to the vectors of a message, in their order, with
// `move(address, piece)`.
template <abi::linux_user::Profile Target, class Access, typename Byte, class Move>
Status each_vector(Access& access, u64 vectors, u32 count, std::span<Byte> bytes, Move&& move)
{
    auto copy = [&](u64 address, std::span<u8> output) { return access.read(address, std::as_writable_bytes(output)); };
    for (u32 index = 0; index < count && !bytes.empty(); ++index)
    {
        const auto vector = abi::linux_user::UdpCallDecoder<Target>::message_vector(vectors, index, copy);
        if (!vector)
        {
            return vector.status();
        }
        const auto length = vector.value().length;
        const usize piece = length < bytes.size() ? static_cast<usize>(length) : bytes.size();
        if (piece)
        {
            if (auto status = move(vector.value().address, bytes.first(piece)); !status)
            {
                return status;
            }
        }
        bytes = bytes.subspan(piece);
    }
    // The total was counted when the call was decoded.
    return bytes.empty() ? Status{} : Status::fault("Linux UDP message vectors shrank during the call");
}

template <class Access>
concept ReceiveAccess =
    requires(Access& access, u64 pointer, std::span<std::byte> input, std::span<const std::byte> output) {
        { access.live() } -> std::same_as<bool>;
        { access.read(pointer, input) } -> std::same_as<Status>;
        { access.write(pointer, output) } -> std::same_as<Status>;
    };

// Owned operation bytes only. The caller supplies the retained original
// endpoint and current-image access; scratch exclusion creates neither.
class ReceiveScratch final
{
public:
    static constexpr u32 peek = 2, trunc = 32, dontwait = 64;
    ReceiveScratch() = default;
    ReceiveScratch(const ReceiveScratch&) = delete;
    ReceiveScratch& operator=(const ReceiveScratch&) = delete;
    ReceiveScratch(ReceiveScratch&&) = delete;
    ReceiveScratch& operator=(ReceiveScratch&&) = delete;

    template <abi::linux_user::Profile Target, ReceiveAccess Access>
    Result<usize> receive(net::NativeUdpService& service, u32 original_endpoint, Access& access, ReceiveOutput output)
    {
        if (busy_)
        {
            return Status::busy("recursive Linux UDP receive scratch entry");
        }
        Scope scope{*this};
        if (output.flags & ~(peek | trunc | dontwait))
        {
            return Status::unsupported("Linux UDP receive flag outside this profile");
        }
        if (!access.live())
        {
            return Status::fault("Linux UDP receive image access expired");
        }
        // A pending ICMP error is reported before any queued datagram.
        if (auto pending = service.take_error(original_endpoint); !pending)
        {
            return pending;
        }
        const auto selected = service.peek(original_endpoint);
        if (!selected)
        {
            return selected.status();
        }
        const auto& packet = selected.value();
        const usize actual = packet.payload.size();
        if (actual > payload_.size())
        {
            return Status::io_error("Linux UDP service packet exceeds owned scratch");
        }
        // Finish all borrowed reads before consume, including the source fields.
        for (usize at = 0; at < actual; ++at)
        {
            payload_[at] = packet.payload[at];
        }
        const auto source = abi::linux_user::encode_socket_name<Target>(packet.source, packet.source_port);
        if (!source)
        {
            return source.status();
        }
        source_ = source.value();
        if (!(output.flags & peek))
        {
            if (auto status = service.consume(original_endpoint); !status)
            {
                return status;
            }
        }
        const usize copied = output.count < actual ? static_cast<usize>(output.count) : actual;
        if (copied)
        {
            if (!access.live())
            {
                return Status::fault("Linux UDP receive image access expired");
            }
            const std::span<const std::byte> bytes{payload_.data(), copied};
            const auto status = output.message ? each_vector<Target>(
                                                     access,
                                                     output.vectors,
                                                     output.vector_count,
                                                     bytes,
                                                     [&](u64 address, std::span<const std::byte> piece)
                                                     { return access.write(address, piece); }
                                                 )
                                               : access.write(output.payload, bytes);
            if (!status)
            {
                return status;
            }
        }
        // A capability can be revoked by a copy callback even on success.
        if (!access.live())
        {
            return Status::fault("Linux UDP receive image access expired");
        }
        if (output.source)
        {
            if (auto status = access.read(output.source_length, length_); !status)
            {
                return status;
            }
            if (!access.live())
            {
                return Status::fault("Linux UDP receive image access expired");
            }
            const i32 capacity = std::bit_cast<i32>(read_length<Target>());
            if (capacity < 0)
            {
                return Status::invalid_argument("negative Linux UDP source capacity");
            }
            const usize prefix = static_cast<u32>(capacity) < source_.size ? static_cast<u32>(capacity) : source_.size;
            if (prefix)
            {
                const auto* bytes = reinterpret_cast<const std::byte*>(source_.bytes.data());
                if (auto status = access.write(output.source, {bytes, prefix}); !status)
                {
                    return status;
                }
                if (!access.live())
                {
                    return Status::fault("Linux UDP receive image access expired");
                }
            }
            write_length<Target>(static_cast<u32>(source_.size));
            if (auto status = access.write(output.source_length, length_); !status)
            {
                return status;
            }
            if (!access.live())
            {
                return Status::fault("Linux UDP receive image access expired");
            }
        }
        if (output.message)
        {
            if (auto status = message_result<
                    Target>(access, output, copied < actual, service, original_endpoint, packet.destination);
                !status)
            {
                return status;
            }
        }
        return output.flags & trunc ? actual : copied;
    }

private:
    template <abi::linux_user::Profile Target, class Access>
    static Status message_result(
        Access& access,
        const ReceiveOutput& output,
        bool truncated,
        net::NativeUdpService& service,
        u32 endpoint,
        net::IpAddress destination
    )
    {
        using Message = abi::linux_user::UnixMessageCodec<Target>;
        std::array<u8, Message::word_bytes> control{};
        std::array<u8, 4> flags{};
        const auto header = output.message;
        u32 bits = truncated ? trunc : 0;
        const auto options = service.options(endpoint);
        if (destination.v4() && options && options.value().packet_info)
        {
            constexpr usize data = Message::cmsg_header_bytes, length = data + 12;
            constexpr usize space = (length + Message::word_bytes - 1) & ~(Message::word_bytes - 1);
            std::array<u8, space> record{};
            auto bytes = std::span{record};
            const usize used = output.control_length < space ? static_cast<usize>(output.control_length) : space;
            if (used < length || !output.control)
            {
                bits |= Message::control_truncated;
            }
            if (output.control && used >= data)
            {
                Message::store(bytes.first(Message::word_bytes), used < length ? used : length);
                Message::store(bytes.subspan(data - 4, 4), 8);
                const auto* nic = service.interface();
                const auto address = destination.ipv4();
                auto local = address;
                if (!destination.loopback() && nic && nic->ipv4_address())
                {
                    local = *nic->ipv4_address();
                }
                Message::store(bytes.subspan(data, 4), destination.loopback() ? 2 : net::EthernetInterface::index);
                for (usize i = 0; i < 4; ++i)
                {
                    bytes[data + 4 + i] = local[i];
                    bytes[data + 8 + i] = address[i];
                }
                if (!Message::range(output.control, used)
                    || !access.write(output.control, std::as_bytes(bytes.first(used))))
                {
                    return Status::fault("UDP packet information output");
                }
                Message::store(control, used);
            }
        }
        Message::store(flags, bits);
        if (auto status = access.write(header + Message::flags_offset, std::as_bytes(std::span{flags})); !status)
        {
            return status;
        }
        if (auto status = access.write(header + Message::control_length_offset, std::as_bytes(std::span{control}));
            !status)
        {
            return status;
        }
        return access.live() ? Status{} : Status::fault("Linux UDP receive image access expired");
    }

    class Scope final
    {
    public:
        explicit Scope(ReceiveScratch& scratch)
            : scratch_{scratch}
        {
            scratch_.busy_ = true;
        }

        ~Scope()
        {
            scratch_.busy_ = false;
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope(Scope&&) = delete;
        Scope& operator=(Scope&&) = delete;

    private:
        ReceiveScratch& scratch_;
    };

    template <abi::linux_user::Profile Target>
    u32 read_length() const
    {
        u32 value{};
        for (usize at = 0; at < length_.size(); ++at)
        {
            const usize shift = abi::linux_user::Codec<Target>::profile.big_endian ? 3 - at : at;
            value |= u32{std::to_integer<u8>(length_[at])} << (8 * shift);
        }
        return value;
    }

    template <abi::linux_user::Profile Target>
    void write_length(u32 value)
    {
        for (usize at = 0; at < length_.size(); ++at)
        {
            const usize shift = abi::linux_user::Codec<Target>::profile.big_endian ? 3 - at : at;
            length_[at] = std::byte{static_cast<u8>(value >> (8 * shift))};
        }
    }

    bool busy_{};
    std::array<std::byte, net::NativeUdpService::datagram_capacity> payload_{};
    abi::linux_user::SocketName source_{};
    std::array<std::byte, 4> length_{};
};

} // namespace ok::user::native::linux_udp
