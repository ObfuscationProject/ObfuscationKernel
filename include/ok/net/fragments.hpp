#pragma once
#include <ok/net/ip.hpp>

namespace ok::net
{
// Only the interface may pass partial packets here. Transports see a complete header.
class Ipv4Fragments
{
    static constexpr usize capacity = 4096 + 8;

    struct Slot
    {
        wire::Ipv4 source{}, destination{};
        u16 id{};
        u8 protocol{};
        u64 expires{};
        usize received{}, last{}, end{};
        std::array<u32, (capacity + 255) / 256> blocks{};
        std::array<std::byte, capacity + 20> bytes{};
    };

    std::array<Slot, 4> slots_{};

public:
    void clear()
    {
        for (auto& slot : slots_)
        {
            slot.expires = 0;
        }
    }

    // A result borrows the slot until the next fragment.
    Result<wire::Bytes> insert(wire::Bytes packet, const wire::Ipv4Packet& ip, u64 now)
    {
        if (packet.size() < 20)
        {
            return Status::invalid_argument("short IPv4 fragment");
        }
        const auto flags = wire::be16(packet, 6);
        const usize start = (flags & 0x1fff) * 8;
        const bool more = flags & 0x2000;
        const usize size = ip.payload.size();
        if (ip.dont_fragment || !size || (more && size % 8) || start >= capacity || size > capacity - start)
        {
            return Status::invalid_argument("invalid IPv4 fragment range");
        }
        auto* slot = &slots_[0];
        for (auto& s : slots_)
        {
            if (s.expires > now && s.id == ip.identification && s.source == ip.source && s.destination == ip.destination
                && s.protocol == ip.protocol)
            {
                slot = &s;
                break;
            }
            if (s.expires < slot->expires)
            {
                slot = &s;
            }
        }
        if (slot->expires <= now || slot->id != ip.identification || slot->source != ip.source
            || slot->destination != ip.destination || slot->protocol != ip.protocol)
        {
            slot->source = ip.source;
            slot->destination = ip.destination;
            slot->id = ip.identification;
            slot->protocol = ip.protocol;
            slot->expires = now > ~u64{0} - 30000 ? ~u64{0} : now + 30000;
            slot->received = slot->last = slot->end = 0;
            slot->blocks = {};
        }
        const auto discard = [&]() -> Result<wire::Bytes>
        {
            slot->expires = 0;
            return Status::invalid_argument("conflicting IPv4 fragments");
        };
        const usize end = start + size;
        if ((!more && (slot->last || end <= slot->end)) || (slot->last && end >= slot->last))
        {
            return discard();
        }
        for (usize i = start / 8; i < (end + 7) / 8; ++i)
        {
            auto& word = slot->blocks[i / 32];
            const u32 bit = u32{1} << (i % 32);
            if (word & bit)
            {
                return discard();
            }
            word |= bit;
        }
        if (!start)
        {
            bulk::copy(slot->bytes.data(), packet.data(), 20);
        }
        bulk::copy(slot->bytes.data() + 20 + start, ip.payload.data(), size);
        slot->received += size;
        if (end > slot->end)
        {
            slot->end = end;
        }
        if (!more)
        {
            slot->last = end;
        }
        if (slot->received != slot->last)
        {
            return wire::Bytes{};
        }
        slot->expires = 0;
        auto header = std::span{slot->bytes}.first(20);
        wire::be16(header, 2, static_cast<u16>(slot->last + 20));
        wire::be16(header, 6, 0);
        wire::be16(header, 10, 0);
        wire::be16(header, 10, wire::checksum(header));
        return wire::Bytes{slot->bytes.data(), slot->last + 20};
    }
};
} // namespace ok::net
