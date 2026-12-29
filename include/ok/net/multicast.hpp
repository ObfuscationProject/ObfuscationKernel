#pragma once
#include <ok/net/address.hpp>

#include <optional>

namespace ok::net
{
enum class Membership : u8
{
    join,
    leave,
    block,
    unblock
};

// A socket owns one bit. A filter has meaning only while its owner is in the group.
class Multicast
{
    struct Group
    {
        IpAddress address{};
        u32 any{}, include{};
        u64 due{};
        u8 reports{};
        bool changing{};
    };

    struct Filter
    {
        IpAddress source{};
        u32 owner{};
        u8 group{};
    };

    std::array<Group, 16> groups_{};
    std::array<Filter, 32> filters_{};

    std::optional<u64> next_{};

    void changed(Group& group, u64 now)
    {
        next_ = now;
        group.changing = true;
        group.reports = 2;
        group.due = now;
    }

    void drop(Group& g, u32 owner, u64 now)
    {
        for (auto& f : filters_)
        {
            if (f.owner == owner && &groups_[f.group] == &g)
            {
                f.owner = 0;
            }
        }
        g.any &= ~owner;
        g.include &= ~owner;
        changed(g, now);
    }

public:
    Status update(u32 owner, Membership action, IpAddress address, std::optional<IpAddress> source, u64 now)
    {
        const bool block = action == Membership::block || action == Membership::unblock;
        const bool adding = action == Membership::join || action == Membership::block;
        if (!address.multicast() || (block && !source)
            || (source && (!source->unicast() || source->family != address.family || source->loopback())))
        {
            return Status::invalid_argument("invalid multicast group or source");
        }
        Group* group = nullptr;
        Group* empty = nullptr;
        for (auto& g : groups_)
        {
            if (g.address == address)
            {
                group = &g;
            }
            if (!(g.any | g.include) && (!empty || !g.reports || g.due < empty->due))
            {
                empty = &g;
            }
        }
        if (!group)
        {
            if (action != Membership::join)
            {
                return Status::not_found();
            }
            if (!empty)
            {
                return Status::no_space();
            }
            group = empty;
            *group = {address};
        }
        auto& g = *group;
        if (!source)
        {
            if (adding)
            {
                if ((g.any | g.include) & owner)
                {
                    return Status::already_exists();
                }
                g.any |= owner;
                changed(g, now);
            }
            else
            {
                if (!((g.any | g.include) & owner))
                {
                    return Status::not_found();
                }
                drop(g, owner, now);
            }
            return {};
        }
        if (block != bool(g.any & owner))
        {
            return Status::invalid_argument("conflicting multicast filter mode");
        }
        Filter* free = nullptr;
        for (auto& f : filters_)
        {
            if (!f.owner)
            {
                free = &f;
            }
            if (f.owner != owner || &groups_[f.group] != group || f.source != *source)
            {
                continue;
            }
            if (adding)
            {
                return Status::already_exists();
            }
            f.owner = 0;
            g.include &= ~owner;
            if (!block)
            {
                for (const auto& other : filters_)
                {
                    if (other.owner == owner && &groups_[other.group] == group)
                    {
                        g.include |= owner;
                    }
                }
            }
            changed(g, now);
            return {};
        }
        if (!adding)
        {
            return Status::not_found();
        }
        if (!free)
        {
            return Status::no_space();
        }
        *free = {*source, owner, static_cast<u8>(group - groups_.data())};
        if (!block)
        {
            g.include |= owner;
        }
        changed(g, now);
        return {};
    }

    void close(u32 owner, u64 now)
    {
        for (auto& g : groups_)
        {
            if ((g.any | g.include) & owner)
            {
                drop(g, owner, now);
            }
        }
    }

    [[nodiscard]] bool joined(IpAddress address) const
    {
        for (const auto& g : groups_)
        {
            if ((g.any | g.include) && g.address == address)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] u32 receivers(IpAddress address, IpAddress source) const
    {
        for (const auto& g : groups_)
        {
            if (g.address != address)
            {
                continue;
            }
            u32 match{};
            for (const auto& f : filters_)
            {
                if (f.owner && &groups_[f.group] == &g && f.source == source)
                {
                    match |= f.owner;
                }
            }
            return (g.any & ~match) | (g.include & match);
        }
        return 0;
    }

    bool query(wire::Bytes body, bool v6, IpAddress destination, u64 now)
    {
        const usize width = v6 ? 16 : 4, fixed = v6 ? 28 : 12;
        if (body.size() < fixed || body.size() != fixed + width * wire::be16(body, fixed - 2))
        {
            return false;
        }
        IpAddress address = v6 ? IpAddress{wire::Ipv6{}} : IpAddress{};
        for (usize i = 0; i < width; ++i)
        {
            address.bytes[i] = wire::byte(body, (v6 ? 8 : 4) + i);
        }
        const auto all = v6 ? IpAddress{wire::all_nodes} : IpAddress{224, 0, 0, 1};
        if (address.unspecified() ? destination != all : !address.multicast() || destination != address)
        {
            return false;
        }
        for (auto& g : groups_)
        {
            if (!(g.any | g.include) || v6 != g.address.v6() || (!address.unspecified() && g.address != address))
            {
                continue;
            }
            if (!g.reports)
            {
                g.reports = 1;
            }
            next_ = now;
            g.due = now;
        }
        return true;
    }

    [[nodiscard]] std::optional<u64> deadline() const
    {
        return next_;
    }

    [[nodiscard]] bool due(u64 now) const
    {
        return next_ && *next_ <= now;
    }

private:
    void reschedule()
    {
        next_.reset();
        for (const auto& g : groups_)
        {
            if (g.reports && (!next_ || g.due < *next_))
            {
                next_ = g.due;
            }
        }
    }

public:
    template <class Emit>
    void report(u64 now, std::span<std::byte> output, wire::Ipv4 local4, wire::Ipv6 local6, Emit&& emit)
    {
        for (auto& g : groups_)
        {
            if (!g.reports || g.due > now)
            {
                continue;
            }
            const bool v6 = g.address.v6();
            const usize width = v6 ? 16 : 4, header = v6 ? 48 : 24;
            const auto target4 = wire::Ipv4{224, 0, 0, 22};
            const auto target6 = wire::Ipv6{255, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 22};
            if (output.size() < header + 12 + width * (1 + filters_.size()))
            {
                return;
            }
            auto body = output.subspan(header);
            bulk::fill(body.data(), 0, 12);
            body[0] = v6 ? std::byte{143} : std::byte{34};
            wire::be16(body, 6, 1);
            body[8] = std::byte((g.any ? 2 : 1) + (g.changing ? 2 : 0));
            for (usize i = 0; i < width; ++i)
            {
                body[12 + i] = std::byte{g.address[i]};
            }
            usize length = 12 + width;
            for (usize i = 0; i < filters_.size(); ++i)
            {
                const auto& f = filters_[i];
                if (!f.owner || &groups_[f.group] != &g)
                {
                    continue;
                }
                bool seen = false;
                for (usize j = 0; j < i; ++j)
                {
                    if (filters_[j].owner && filters_[j].group == f.group && filters_[j].source == f.source)
                    {
                        seen = true;
                    }
                }
                if (seen || (g.any && receivers(g.address, f.source)))
                {
                    continue;
                }
                for (usize j = 0; j < width; ++j)
                {
                    body[length++] = std::byte{f.source[j]};
                }
            }
            wire::be16(body, 10, static_cast<u16>((length - 12 - width) / width));
            if (v6)
            {
                wire::Ipv6Family::header(output, local6, target6, 0, length + 8, 1, 0);
                wire::tcp_detail::be32(output, 40, 0x3a000502);
                wire::tcp_detail::be32(output, 44, 0x00000100);
                wire::be16(
                    body,
                    2,
                    static_cast<u16>(
                        ~wire::sum(body.first(length), wire::Ipv6Family::icmp_initial(local6, target6, length))
                    )
                );
            }
            else
            {
                wire::Ipv4Family::header(output, local4, target4, 2, length + 4, 1, 0);
                output[0] = std::byte{0x46};
                wire::tcp_detail::be32(output, 20, 0x94040000);
                wire::be16(output, 10, 0);
                wire::be16(output, 10, wire::checksum(output.first(header)));
                wire::be16(body, 2, wire::checksum(body.first(length)));
            }
            if (!emit(header + length))
            {
                return;
            }
            --g.reports;
            if (!g.reports)
            {
                g.changing = false;
            }
            g.due = std::min(now, ~u64{0} - 1000) + 1000;
            if (!g.reports && !(g.any | g.include))
            {
                g = {};
            }
        }
        reschedule();
    }
};
} // namespace ok::net
