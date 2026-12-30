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
    static constexpr u16 new_address = 20, del_address = 21, new_route = 24, del_route = 25, new_neighbour = 28,
                         del_neighbour = 29;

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

    static i32 query(Bytes msg, u16 type, bool single, u32& index, bool strict)
    {
        // The short rtgenmsg form has up to three bytes of padding.
        if (!single && !strict && msg.size() <= 20)
        {
            return 0;
        }
        const usize fixed = type == 18 ? 32 : type == 22 ? 24 : 28;
        if (msg.size() < fixed)
        {
            return -22;
        }
        if (strict)
        {
            // Reject reserved header fields and filters we cannot apply.
            for (usize i = 17; i < fixed; ++i)
            {
                if ((type == 18 && single && i >= 20 && i < 24) || (type == 26 && i == 20))
                {
                    continue;
                }
                if (msg[i])
                {
                    return -22;
                }
            }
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
        const bool neighbour = type == new_neighbour || type == del_neighbour;
        if (!address && !neighbour && type != new_route && type != del_route)
        {
            return unsupported;
        }
        const usize start = address ? 24 : 28;
        if (message.size() < start || !(flags & request))
        {
            return -22;
        }
        const bool adding = type == new_address || type == new_route || type == new_neighbour;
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
            if (neighbour)
            {
                if (id != 1 && id != 2)
                {
                    return unsupported;
                }
                required = id == 1 ? width : 6;
            }
            else if (address)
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
        if (neighbour)
        {
            if (attrs[1].empty() || (adding && attrs[2].empty()))
            {
                return -22;
            }
            if (message[17] || L::load16(message, 18) || (message[26] & ~128u) || message[27] > 1)
            {
                return unsupported;
            }
            const auto state = L::load16(message, 24);
            if (adding && state != 128 && state != 2 && state != 4)
            {
                return unsupported;
            }
            return 0;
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
        std::string_view label;
        if (!attrs[3].empty())
        {
            label = {reinterpret_cast<const char*>(attrs[3].data()), attrs[3].size() - 1};
            if (!nic.valid_label(label) || (ipv6 && label != nic.name))
            {
                return unsupported;
            }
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
        if ((mode & ~(type == del_address ? 161u : 128u)) || message[19])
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
        if (type == del_address)
        {
            for (const auto& a : nic.addresses4())
            {
                if (a.address == value && a.prefix == prefix && (label.empty() || nic.label_of(a) == label))
                {
                    return result(nic.remove_ipv4(value, prefix));
                }
            }
            return error(Error::e_addrnotavail);
        }
        return result(nic.add_ipv4(value, prefix, options, label));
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

    template <class Address>
    i32 neighbour(net::EthernetInterface& nic) const
    {
        if (L::load(message, 20, 4) != nic.index)
        {
            return -19;
        }
        if (ipv6 && !nic.config().ipv6)
        {
            return error(Error::e_afnosupport);
        }
        Address ip{};
        std::copy(attrs[1].begin(), attrs[1].end(), ip.begin());
        std::optional<net::wire::Mac> mac;
        if (type == new_neighbour)
        {
            mac.emplace();
            std::copy(attrs[2].begin(), attrs[2].end(), mac->begin());
        }
        using State = net::NeighbourState;
        const auto state = L::load16(message, 24);
        const auto status = nic.change_neighbour(
            ip,
            mac,
            state == 128 ? State::permanent
            : state == 2 ? State::reachable
                         : State::stale,
            message[26] & 128,
            flags & create,
            flags & replace
        );
        return status.code() == StatusCode::not_found ? -2 : result(status);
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
        if (type == new_neighbour || type == del_neighbour)
        {
            return ipv6 ? neighbour<net::wire::Ipv6>(nic) : neighbour<net::wire::Ipv4>(nic);
        }
        return ipv6 ? route(nic, nic.routes6()) : route(nic, nic.routes4());
    }

    // A route get resolves one host. No forwarding or policy selectors.
    template <class Address>
    static i32 lookup(
        Bytes msg,
        const net::EthernetInterface& nic,
        const net::RouteTable<Address>& routes,
        std::span<u8> out,
        u32 port
    )
    {
        constexpr usize width = sizeof(Address);
        if (msg.size() < 28 || msg[17] != width * 8 || (msg[18] && msg[18] != width * 8))
        {
            return -22;
        }
        if ((msg[20] && msg[20] != 254) || msg[19] || msg[21] || msg[22] || msg[23] || (L::load(msg, 24, 4) & ~0x1000u))
        {
            return unsupported;
        }
        Address dst{}, from{};
        u32 oif{}, seen{};
        for (auto tail = msg.subspan(28); !tail.empty();)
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
            if (id != 1 && id != 2 && id != 4 && id != 25)
            {
                return unsupported;
            }
            if ((seen & (1u << id)) || len != 4 + (id <= 2 ? width : 4))
            {
                return -22;
            }
            seen |= 1u << id;
            if (id <= 2)
            {
                std::copy_n(tail.begin() + 4, width, (id == 1 ? dst : from).begin());
            }
            else if (id == 4)
            {
                oif = L::load(tail, 4, 4);
            }
            // RTA_UID cannot affect a policy-free lookup.
            tail = tail.subspan(std::min(align(len), tail.size()));
        }
        if (!(seen & 2) || bool(seen & 4) != bool(msg[18]))
        {
            return -22;
        }
        const bool local = net::wire::loopback(dst) || nic.local(dst);
        const u32 index = local ? 2 : nic.index;
        const auto route = routes.lookup(dst, nic.now());
        if ((oif && oif != index) || (!local && (!route || !nic.routable(dst))))
        {
            return error(Error::e_netunreach);
        }
        if (!net::wire::unspecified(from))
        {
            if (!nic.local(from) && !(local && net::wire::loopback(from)))
            {
                return error(Error::e_addrnotavail);
            }
        }
        else if (local)
        {
            from = dst;
            if constexpr (width == 4)
            {
                if (net::wire::loopback(dst))
                {
                    from = {127, 0, 0, 1};
                }
            }
        }
        else
        {
            auto source = nic.source(dst);
            if (!source)
            {
                return error(Error::e_netunreach);
            }
            from = source.value();
        }
        L::store16(out, 4, 24);
        L::store(out, 8, 4, L::load(msg, 8, 4));
        L::store(out, 12, 4, port);
        out[16] = msg[16];
        out[17] = width * 8;
        out[20] = local ? 255 : 254;
        out[22] = local ? 254 : 0;
        out[23] = local ? 2 : 1;
        L::store_int(out, 24, 0x200); // RTM_F_CLONED
        usize size = 28;
        const auto attr = [&](u16 type, Bytes value)
        {
            L::store16(out, size, 4 + value.size());
            L::store16(out, size + 2, type);
            std::copy(value.begin(), value.end(), out.begin() + size + 4);
            size += 4 + value.size();
        };
        attr(1, dst);
        if (!local && route.value().gateway)
        {
            attr(5, route.value().next_hop);
        }
        attr(7, from);
        std::array<u8, 4> word{};
        L::store_int(word, 0, index);
        attr(4, word);
        L::store(out, 0, 4, size);
        return 0;
    }

    static constexpr usize ext_space = 32;

    static usize reply_space(const sched::RouteDump& pending, usize len)
    {
        return 20 + (pending.cap_ack ? 16 : align(len)) + (pending.ext_ack ? ext_space : 0);
    }

    static void reply(sched::RouteDump& pending, Bytes msg, i32 code, u32 port)
    {
        auto out = std::span{*pending.buffer}.subspan(pending.queued);
        const bool capped = !code || pending.cap_ack;
        const bool extended = code && pending.ext_ack;
        const usize len = capped ? 16 : msg.size();
        const auto sequence = L::load(msg, 8, 4);
        // A large capped input may overlap its own reply header.
        if (out.data() + 20 > msg.data())
        {
            std::copy_backward(msg.begin(), msg.begin() + len, out.begin() + 20 + len);
        }
        else if (out.data() + 20 != msg.data())
        {
            std::copy(msg.begin(), msg.begin() + len, out.begin() + 20);
        }
        L::store16(out, 4, 2);
        L::store16(out, 6, (capped ? 0x100 : 0) | (extended ? 0x200 : 0));
        L::store(out, 8, 4, sequence);
        L::store(out, 12, 4, port);
        L::store_int(out, 16, code);
        usize size = 20 + align(len);
        std::fill(out.begin() + 20 + len, out.begin() + size, 0);
        if (extended)
        {
            const std::string_view text = code == -22           ? "Invalid request"
                                          : code == unsupported ? "Unsupported request"
                                          : code == -1          ? "Permission denied"
                                          : code == -17         ? "Entry already exists"
                                                                : "Route request failed";
            const auto length = 5 + text.size();
            L::store16(out, size, length);
            L::store16(out, size + 2, 1); // NLMSGERR_ATTR_MSG
            std::copy(text.begin(), text.end(), out.begin() + size + 4);
            std::fill(out.begin() + size + length - 1, out.begin() + size + align(length), 0);
            size += align(length);
        }
        L::store(out, 0, 4, extended ? size : 20 + len);
        pending.queued += size;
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
            if (type == 18 || type == 22 || type == 26 || type == 30 || type == 34 || type == 68)
            {
                if (len < 17 || budget || align(len) < count)
                {
                    return -22;
                }
                const auto options = L::load16(msg, 6);
                const bool get = options == request || options == (request | ack);
                if (type == 26 && get)
                {
                    std::array<u8, 96> answer{};
                    const auto code = msg[16] == 2    ? lookup(msg, nic, nic.routes4(), answer, port)
                                      : msg[16] == 10 ? lookup(msg, nic, nic.routes6(), answer, port)
                                                      : error(Error::e_afnosupport);
                    const usize size = L::load(answer, 0, 4);
                    if ((code ? reply_space(pending, len) : size + ((options & ack) ? 36 : 0)) > room)
                    {
                        return -105;
                    }
                    if (code)
                    {
                        reply(pending, msg, code, port);
                        return count;
                    }
                    pending.queued = size;
                    if (options & ack)
                    {
                        reply(pending, msg, 0, port);
                    }
                    std::copy_n(answer.begin(), size, pending.buffer->begin());
                    return count;
                }
                const bool single = type == 18 && single_link && get;
                if (!single && options != 0x301)
                {
                    return -95;
                }
                u32 index{};
                auto code = type == 68 ? 0 : query(msg, type, single, index, pending.strict_check);
                if (single && !code && index != 2 && (index != nic.index || !nic.configured()))
                {
                    code = -19;
                }
                const auto sequence = L::load(msg, 8, 4);
                const auto family = msg[16];
                if (code || (single && (options & ack)))
                {
                    if (reply_space(pending, len) > room)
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
                pending.sequence = sequence;
                pending.family = family;
                pending.type = type;
                return count;
            }
            budget += reply_space(pending, len);
            if (budget > room || budget + tail.size() - std::min(align(len), tail.size()) > pending.buffer->size())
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
