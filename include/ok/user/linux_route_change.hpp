#pragma once
#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/net/interface.hpp"
#include "ok/sched/resources.hpp"

namespace ok::user::linux_bootstrap
{
template <abi::linux_user::Profile P>
struct RouteChangeRequest
{
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    using Bytes = std::span<const u8>;
    using Error = abi::linux_user::UdpErrno;
    static constexpr u16 request = 1, ack = 4, replace = 0x100, exclusive = 0x200, create = 0x400;
    static constexpr u16 new_address = 20, del_address = 21, new_route = 24, del_route = 25;

    static constexpr i32 error(Error e)
    {
        return -static_cast<i32>(*abi::linux_user::UdpConstants<P>::errno_number(e));
    }

    static constexpr i32 unsupported = error(Error::e_opnotsupp);

    static constexpr usize align(usize n)
    {
        return (n + 3) & ~usize{3};
    }

    Bytes message;
    u16 type{}, flags{};
    bool ipv6{};
    std::array<Bytes, 16> attrs{};

    u32 word(usize attr, u32 fallback = 0) const
    {
        return attrs[attr].empty() ? fallback : static_cast<u32>(L::load(attrs[attr], 0, 4));
    }

    static i32 query(Bytes msg, u16 type, bool single, u32& index)
    {
        // The short rtgenmsg form has up to three bytes of padding.
        if (!single && msg.size() <= 20)
        {
            return 0;
        }
        const usize fixed = type == 18 ? 32 : type == 22 ? 24 : 28;
        if (msg.size() < fixed)
        {
            return -22;
        }
        if (type == 18)
        {
            index = L::load(msg, 20, 4);
        }
        if (!single && index)
        {
            return unsupported;
        }
        if (type == 26 && msg[20] && msg[20] != 254)
        {
            return unsupported;
        }
        auto tail = msg.subspan(fixed);
        while (!tail.empty())
        {
            if (tail.size() < 4)
            {
                return -22;
            }
            const usize len = L::load16(tail, 0), id = L::load16(tail, 2);
            if (len < 4 || len > tail.size() || (len != tail.size() && align(len) > tail.size()))
            {
                return -22;
            }
            auto value = tail.subspan(4, len - 4);
            if (type == 18 && id == 29)
            {
                if (value.size() != 4)
                {
                    return -22;
                }
                if (L::load(value, 0, 4) & ~9u)
                {
                    return unsupported;
                }
            }
            else if (type == 18 && single && id == 3)
            {
                if (value.empty() || value.size() > 16 || value.back())
                {
                    return -22;
                }
                const std::string_view name{reinterpret_cast<const char*>(value.data()), value.size() - 1};
                const u32 named = name == "eth0" ? 1 : name == "lo" ? 2 : 0;
                if (!named || (index && index != named))
                {
                    return -19;
                }
                index = named;
            }
            else if (type == 26 && id == 15)
            {
                if (value.size() != 4)
                {
                    return -22;
                }
                if (L::load(value, 0, 4) != 254)
                {
                    return unsupported;
                }
            }
            else
            {
                return unsupported;
            }
            tail = tail.subspan(std::min(align(len), tail.size()));
        }
        return single && !index ? -22 : 0;
    }

    i32 parse()
    {
        if (message.size() < 16)
        {
            return -22;
        }
        type = L::load16(message, 4);
        flags = L::load16(message, 6);
        if (type == 16 || type == 19)
        {
            if (message.size() < 32 || !(flags & request))
            {
                return -22;
            }
            if (message.size() != 32 || (flags & ~(request | ack)) || L::load(message, 28, 4) != 1
                || (L::load(message, 24, 4) & ~1u))
            {
                return unsupported;
            }
            return 0;
        }
        const bool address = type == new_address || type == del_address;
        if (!address && type != new_route && type != del_route)
        {
            return unsupported;
        }
        const usize start = address ? 24 : 28;
        if (message.size() < start || !(flags & request))
        {
            return -22;
        }
        const bool adding = type == new_address || type == new_route;
        if (flags & ~(request | ack | (adding ? create | exclusive | replace : 0)))
        {
            return unsupported;
        }
        if ((flags & exclusive) && (flags & replace))
        {
            return -22;
        }
        ipv6 = message[16] == 10;
        if (!ipv6 && message[16] != 2)
        {
            return error(Error::e_afnosupport);
        }
        const usize width = ipv6 ? 16 : 4;
        if (message[17] > width * 8)
        {
            return -22;
        }
        auto tail = message.subspan(start);
        while (!tail.empty())
        {
            if (tail.size() < 4)
            {
                return -22;
            }
            const usize len = L::load16(tail, 0);
            const usize id = L::load16(tail, 2);
            if (len < 4 || len > tail.size() || (len != tail.size() && align(len) > tail.size()))
            {
                return -22;
            }
            const auto value = tail.subspan(4, len - 4);
            usize required{};
            if (address)
            {
                switch (id)
                {
                    case 1:
                    case 2:
                    case 4:
                        required = width;
                        break;
                    case 3:
                        if (value.empty() || value.size() > 16 || value.back())
                        {
                            return -22;
                        }
                        required = value.size();
                        break;
                    case 6:
                        required = 16;
                        break;
                    case 8:
                        required = 4;
                        break;
                    default:
                        return unsupported;
                }
            }
            else
            {
                switch (id)
                {
                    case 1:
                    case 5:
                        required = width;
                        break;
                    case 4:
                    case 6:
                    case 15:
                        required = 4;
                        break;
                    default:
                        return unsupported;
                }
            }
            if (!attrs[id].empty() || value.size() != required)
            {
                return -22;
            }
            attrs[id] = value;
            tail = tail.subspan(std::min(align(len), tail.size()));
        }
        if (type == new_address && !attrs[6].empty())
        {
            const u32 preferred = L::load(attrs[6], 0, 4), valid = L::load(attrs[6], 4, 4);
            if (!valid || preferred > valid)
            {
                return -22;
            }
        }
        if (address)
        {
            if (attrs[1].empty() && attrs[2].empty())
            {
                return -22;
            }
            if (!attrs[1].empty() && !attrs[2].empty()
                && !std::equal(attrs[1].begin(), attrs[1].end(), attrs[2].begin()))
            {
                return unsupported;
            }
        }
        else if (message[17] && attrs[1].empty())
        {
            return -22;
        }
        return 0;
    }

    static i32 result(Status status)
    {
        switch (status.code())
        {
            case StatusCode::ok:
                return 0;
            case StatusCode::already_exists:
                return -17;
            case StatusCode::not_initialized:
                return error(Error::e_netdown);
            case StatusCode::not_found:
                return error(Error::e_netunreach);
            case StatusCode::no_memory:
                return error(Error::e_nobufs);
            case StatusCode::unsupported:
                return unsupported;
            default:
                return -22;
        }
    }

    i32 address(net::EthernetInterface& nic) const
    {
        if (L::load(message, 20, 4) != nic.index)
        {
            return -19;
        }
        const Bytes ip = attrs[2].empty() ? attrs[1] : attrs[2];
        if (!attrs[3].empty()
            && (attrs[3].size() != nic.name.size() + 1
                || !std::equal(nic.name.begin(), nic.name.end(), attrs[3].begin())))
        {
            return unsupported;
        }
        const auto prefix = message[17];
        const u32 mode = word(8, message[18]);
        const bool replacing = flags & replace;
        net::ManualAddressOptions options{
            .replace = replacing,
            .nodad = bool(mode & 2),
            .no_prefix_route = bool(mode & 512)
        };
        if (type == new_address && !attrs[6].empty())
        {
            options.preferred = L::load(attrs[6], 0, 4);
            options.valid = L::load(attrs[6], 4, 4);
        }
        if (ipv6)
        {
            if (message[19] && !(message[19] == 253 && net::wire::link_local(L::ipv6(ip, 0))))
            {
                return unsupported;
            }
            // Flush requests can carry the state flags from a dump.
            const u32 state = type == del_address ? 1u | 8u | 32u | 64u : 0;
            if ((mode & ~(128u | 2u | 512u | state)) || !attrs[4].empty())
            {
                return unsupported;
            }
            const auto value = L::ipv6(ip, 0);
            if (type == del_address)
            {
                return nic.remove_ipv6(value, prefix) ? 0 : error(Error::e_addrnotavail);
            }
            return result(nic.add_ipv6(value, prefix, options));
        }
        if ((mode & ~(type == del_address ? 160u : 128u)) || message[19])
        {
            return unsupported;
        }
        const net::wire::Ipv4 value{ip[0], ip[1], ip[2], ip[3]};
        if (!attrs[4].empty())
        {
            auto broadcast = value;
            for (usize bit = prefix; bit < 32; ++bit)
            {
                broadcast[bit / 8] |= 0x80u >> (bit % 8);
            }
            if (prefix >= 31 || !std::equal(broadcast.begin(), broadcast.end(), attrs[4].begin()))
            {
                return unsupported;
            }
        }
        const auto& current = nic.config().ipv4;
        if (type == del_address)
        {
            return current && current->address == value && current->prefix == prefix ? result(nic.clear_ipv4())
                                                                                     : error(Error::e_addrnotavail);
        }
        if (current && current->address != value)
        {
            return -28;
        }
        if (current && !replacing)
        {
            return -17;
        }
        return result(nic.set_ipv4(value, prefix, options.valid, options.preferred));
    }

    template <class Address>
    i32 route(net::EthernetInterface& nic, const net::RouteTable<Address>& routes) const
    {
        const u8 length = message[17], protocol = message[21], scope = message[22];
        const u32 table = word(15, message[20]);
        if ((table && table != 254) || message[18] || message[19] || message[23] > 1 || L::load(message, 24, 4)
            || (scope && scope != 253 && !(type == del_route && scope == 255)))
        {
            return unsupported;
        }
        if (word(4) && word(4) != nic.index)
        {
            return -19;
        }
        Address dst{};
        std::optional<Address> gateway;
        if (!attrs[1].empty())
        {
            std::copy(attrs[1].begin(), attrs[1].end(), dst.begin());
        }
        if (net::mask_prefix(dst, length) != dst)
        {
            return -22;
        }
        if (!attrs[5].empty())
        {
            gateway.emplace();
            std::copy(attrs[5].begin(), attrs[5].end(), gateway->begin());
        }
        if (type == del_route)
        {
            const auto metric = attrs[6].empty() ? std::nullopt : std::optional<u32>{word(6)};
            if constexpr (sizeof(Address) == 4)
            {
                return nic.remove_route4(dst, length, gateway, metric, protocol) ? 0 : -3;
            }
            else
            {
                return nic.remove_route6(dst, length, gateway, metric, protocol) ? 0 : -3;
            }
        }
        if (!gateway && !word(4))
        {
            return -19;
        }
        const u32 metric = ipv6 && !word(6) ? 1024 : word(6);
        const net::RouteChange
            change{bool(flags & create), bool(flags & replace), bool(flags & exclusive), protocol ? protocol : u8{3}};
        if (!change.create)
        {
            bool found = false;
            routes.each(
                [&](const auto& r)
                {
                    found |= r.origin == net::RouteOrigin::configured && r.length == length && r.prefix == dst
                             && r.metric == metric;
                }
            );
            if (!found)
            {
                return -2;
            }
        }
        if constexpr (sizeof(Address) == 4)
        {
            return result(nic.add_route4(dst, length, gateway, metric, change));
        }
        else
        {
            return result(nic.add_route6(dst, length, gateway, metric, change));
        }
    }

    i32 apply(net::EthernetInterface& nic) const
    {
        if (!nic.configured())
        {
            return -19;
        }
        if (type == 16 || type == 19)
        {
            if (L::load(message, 20, 4) != nic.index)
            {
                return -19;
            }
            return result(nic.set_up(L::load(message, 24, 4) & 1));
        }
        if (type == new_address || type == del_address)
        {
            return address(nic);
        }
        return ipv6 ? route(nic, nic.routes6()) : route(nic, nic.routes4());
    }

    // Success is capped to the header. Errors echo the original request.
    static void reply(sched::RouteDump& pending, Bytes msg, i32 code, u32 port)
    {
        auto out = std::span{*pending.buffer}.subspan(pending.queued);
        const usize len = code ? msg.size() : 16;
        L::store(out, 0, 4, 20 + len);
        L::store16(out, 4, 2);
        L::store16(out, 6, code ? 0 : 0x100);
        L::store(out, 8, 4, L::load(msg, 8, 4));
        L::store(out, 12, 4, port);
        L::store_int(out, 16, code);
        for (usize i = 0; i < len; ++i)
        {
            out[20 + i] = msg[i];
        }
        for (usize i = len; i < align(len); ++i)
        {
            out[20 + i] = 0;
        }
        pending.queued += 20 + align(len);
    }

    // Requests occupy the tail of the page. Reserve every possible echo
    // before writing replies from the front, so unread input stays intact.
    template <class Changed = std::nullptr_t>
    static i64 send(
        sched::RouteDump& pending,
        net::EthernetInterface& nic,
        usize count,
        bool admin,
        u32 port,
        usize room = sched::FilePages::page_size,
        u32* single_link = nullptr,
        Changed changed = nullptr
    )
    {
        if (pending.type || pending.queued)
        {
            return -16;
        }
        if (!pending.buffer)
        {
            return -105;
        }
        if (count < 16 || count > pending.buffer->size())
        {
            return -22;
        }
        const Bytes input = std::span{*pending.buffer}.last(count);
        usize budget = 0;
        Bytes bad{};
        i32 failure{};
        for (auto tail = input; !tail.empty();)
        {
            if (tail.size() < 16)
            {
                return -22;
            }
            const usize len = L::load(tail, 0, 4);
            if (len < 16 || len > tail.size() || (align(len) > tail.size() && len != tail.size()))
            {
                return -22;
            }
            const auto msg = tail.first(len);
            const auto type = L::load16(msg, 4);
            if (type == 18 || type == 22 || type == 26 || type == 30 || type == 68)
            {
                if (len < 17 || budget || align(len) < count)
                {
                    return -22;
                }
                const auto options = L::load16(msg, 6);
                const bool single = type == 18 && single_link && (options == request || options == (request | ack));
                if (!single && options != 0x301)
                {
                    return -95;
                }
                u32 index{};
                auto code = type == 68 ? 0 : query(msg, type, single, index);
                if (single && !code && index != 2 && (index != nic.index || !nic.configured()))
                {
                    code = -19;
                }
                if (code || (single && (options & ack)))
                {
                    if (20 + align(len) > room)
                    {
                        return -105;
                    }
                    reply(pending, msg, code, port);
                    if (code)
                    {
                        return count;
                    }
                }
                if (single)
                {
                    *single_link = index;
                }
                pending.sequence = L::load(msg, 8, 4);
                pending.family = msg[16];
                pending.type = type;
                return count;
            }
            budget += 20 + align(len);
            if (budget > room)
            {
                return -105;
            }
            if (!failure)
            {
                failure = RouteChangeRequest{msg}.parse();
                bad = msg;
            }
            tail = tail.subspan(std::min(align(len), tail.size()));
        }
        if (failure)
        {
            reply(pending, bad, failure, port);
            return count;
        }
        for (auto tail = input; !tail.empty();)
        {
            const usize len = L::load(tail, 0, 4);
            RouteChangeRequest change{tail.first(len)};
            const auto parsed = change.parse();
            const i32 code = parsed ? parsed : admin ? change.apply(nic) : -1;
            if (code || (change.flags & ack))
            {
                reply(pending, change.message, code, port);
            }
            tail = tail.subspan(std::min(align(len), tail.size()));
            if constexpr (!std::is_same_v<Changed, std::nullptr_t>)
            {
                if (!code && !tail.empty())
                {
                    changed(budget);
                }
            }
        }
        return count;
    }
};
} // namespace ok::user::linux_bootstrap
