#pragma once
#include "ok/abi/linux_interface_ioctl.hpp"
#include "ok/abi/linux_tcp_data.hpp"
#include "ok/abi/linux_udp_call.hpp"
#include "ok/abi/linux_unix_rights.hpp"
#include "ok/core/kernel.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/user/linux_route_change.hpp"
#include "ok/user/tcp_timeout.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::linux_bootstrap
{
// The service gate serializes assignments. The description table guards
// the lifetime of other bindings during the scan, including inherited fds.
template <class Visit>
i64 route_bind(sched::RouteDump& socket, u32 wanted, u32 pid, Visit&& visit)
{
    if (socket.port)
    {
        return !wanted || wanted == socket.port ? 0 : -22;
    }
    constexpr usize count = sched::max_open_descriptions;
    std::array<u32, (count + 31) / 32> used{};
    const u32 preferred = wanted ? wanted : pid;
    bool collision = !preferred;
    visit(
        [&](const sched::RouteDump& other)
        {
            collision |= other.port == preferred;
            const u32 index = ~other.port;
            if (index < count)
            {
                used[index / 32] |= 1u << (index % 32);
            }
        }
    );
    if (!collision)
    {
        socket.port = preferred;
        return 0;
    }
    if (wanted)
    {
        return -98;
    }
    for (u32 i = 0; i < count; ++i)
    {
        if (!(used[i / 32] & (1u << (i % 32))))
        {
            socket.port = ~i;
            return 0;
        }
    }
    return -105;
}

template <abi::linux_user::Profile P, class Read, class Write, class Bind>
i64 route_name(
    sched::RouteDump& socket,
    abi::linux_user::TcpCall call,
    const std::array<u64, 6>& a,
    Read&& read,
    Write&& write,
    Bind&& bind
)
{
    using Call = abi::linux_user::TcpCall;
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    constexpr usize size = 12;
    if (call == Call::bind || call == Call::connect)
    {
        std::array<u8, 128> name{};
        if (a[2] < 2 || a[2] > name.size())
        {
            return -22;
        }
        if (!read(a[1], std::span{name}.first(a[2])))
        {
            return -14;
        }
        if (call == Call::connect && !L::load16(name, 0))
        {
            return 0;
        }
        if (a[2] < size || L::load16(name, 0) != 16)
        {
            return -22;
        }
        const u32 port = L::load(name, 4, 4);
        const u32 groups = L::load(name, 8, 4);
        if ((groups & ~socket.supported_groups) || (call == Call::connect && (port || groups)))
        {
            return -95;
        }
        const auto result = bind(port);
        if (!result && call == Call::bind)
        {
            socket.groups = groups;
        }
        return result;
    }
    std::array<u8, 4> length{};
    if (!read(a[2], length))
    {
        return -14;
    }
    const i32 room = L::load_int(length, 0);
    if (room < 0)
    {
        return -22;
    }
    std::array<u8, size> name{};
    L::store16(name, 0, 16);
    L::store(name, 4, 4, call == Call::getsockname ? socket.port : 0);
    if (call == Call::getsockname)
    {
        L::store(name, 8, 4, socket.groups);
    }
    L::store_int(length, 0, size);
    return (room && !write(a[1], std::span{name}.first(std::min<usize>(room, size)))) || !write(a[2], length) ? -14 : 0;
}

// Build the whole snapshot under the service gate before publishing any part.
struct RouteQueue
{
    sched::RouteDump& socket;
    using Packet = sched::RouteDump::Packet;
    Packet *head{}, *tail{};
    usize bytes{};
    u32 count{};
    bool failed{};

    ~RouteQueue()
    {
        while (head)
        {
            auto* packet = head;
            head = head->next;
            sched::release_file_page(socket.pool, packet);
        }
    }

    bool reserve(usize length)
    {
        if (failed || socket.queued + bytes + length > socket.rcvbuf || length > sizeof(Packet::bytes))
        {
            return false;
        }
        if (!tail || tail->length + length > tail->bytes.size())
        {
            if (socket.packets + count >= socket.max_packets)
            {
                return false;
            }
            auto* packet = sched::acquire_file_page<Packet>(socket.pool);
            if (!packet)
            {
                return false;
            }
            if (tail)
            {
                tail->next = packet;
            }
            else
            {
                head = packet;
            }
            tail = packet;
            ++count;
        }
        return true;
    }

    void append(std::span<const u8> record)
    {
        if (!reserve(record.size()))
        {
            failed = true;
            return;
        }
        std::copy(record.begin(), record.end(), tail->bytes.begin() + tail->length);
        tail->length += record.size();
        bytes += record.size();
    }

    bool commit()
    {
        if (failed)
        {
            return false;
        }
        if (bytes)
        {
            if (socket.tail)
            {
                socket.tail->next = head;
            }
            else
            {
                socket.head = head;
            }
            socket.tail = tail;
            socket.packets += count;
            socket.queued += bytes;
            head = nullptr;
            socket.publish();
        }
        return true;
    }
};

template <abi::linux_user::Profile P, bool Streaming = false, class Sink = RouteQueue>
struct RouteReply
{
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    std::array<u8, Streaming ? 128 : 16 * (92 + 60) + 20> bytes{};
    usize start{}, size{};
    u32 port{};
    Sink* output{};

    void begin(u16 type, u32 sequence, usize payload)
    {
        start = size;
        size += 16 + payload;
        L::store16(bytes, start + 4, type);
        L::store16(bytes, start + 6, 2);
        L::store(bytes, start + 8, 4, sequence);
        L::store(bytes, start + 12, 4, port);
    }

    void attribute(u16 type, std::span<const u8> value)
    {
        L::store16(bytes, size, static_cast<u16>(4 + value.size()));
        L::store16(bytes, size + 2, type);
        for (usize i = 0; i < value.size(); ++i)
        {
            bytes[size + 4 + i] = value[i];
        }
        size += (value.size() + 7) & ~usize{3};
    }

    void finish()
    {
        L::store(bytes, start, 4, size - start);
        if (output)
        {
            output->append(std::span{bytes}.first(size));
            std::fill_n(bytes.begin(), size, u8{});
            size = 0;
        }
    }

    void encode(
        const sched::RouteDump& request,
        const net::EthernetInterface& nic,
        u32 single_link = 0,
        u64 epoch = ~u64{0}
    )
    {
        port = request.port;
        constexpr std::array<u8, 5> ethernet{'e', 't', 'h', '0', 0};
        constexpr std::array<u8, 3> loop{'l', 'o', 0};
        const auto link = [&](bool local)
        {
            begin(16, request.sequence, 16);
            if (single_link)
            {
                L::store16(bytes, start + 6, 0);
            }
            L::store16(bytes, start + 18, local ? 772 : 1);
            L::store(bytes, start + 20, 4, local ? 2 : nic.index);
            // IFF_LOWER_UP (0x10000) does not fit SIOCGIFFLAGS; only this dump has it.
            const u32 state = nic.running() ? 0x11043 : nic.up() ? 0x1003 : 0x1002;
            L::store(bytes, start + 24, 4, local ? 0x10049 : state);
            attribute(3, local ? std::span<const u8>{loop} : std::span<const u8>{ethernet});
            attribute(1, local ? net::wire::Mac{} : nic.config().mac);
            if (!local)
            {
                attribute(2, net::wire::Mac{255, 255, 255, 255, 255, 255});
            }
            std::array<u8, 4> mtu{};
            L::store_int(mtu, 0, local ? 65536 : nic.config().mtu);
            attribute(4, mtu);
            finish();
        };
        const auto address = [&](u32 index, u8 prefix, std::span<const u8> ip, u8 scope)
        {
            begin(20, request.sequence, 8);
            bytes[start + 16] = ip.size() == 4 ? 2 : 10;
            bytes[start + 17] = prefix;
            bytes[start + 19] = scope;
            L::store(bytes, start + 20, 4, index);
            attribute(1, ip);
            if (ip.size() == 4)
            {
                attribute(2, ip);
                bytes[start + 18] = 128;
            }
        };
        const u64 base = epoch == ~u64{0} ? nic.now() : epoch;
        const auto seconds = [&](u64 until) -> u32
        {
            return until == ~u64{0} ? ~u32{0} : until <= base ? 0 : std::min<u64>((until - base) / 1000, ~u32{0} - 1);
        };
        if (request.type == 26)
        {
            const auto dump = [&](const auto& routes, u8 family)
            {
                routes.each(
                    [&](const auto& r)
                    {
                        begin(24, request.sequence, 12);
                        bytes[start + 16] = family;
                        bytes[start + 17] = r.length;
                        bytes[start + 20] = 254;
                        bytes[start + 21] = r.origin == net::RouteOrigin::router_advertisement ? 9
                                            : r.origin == net::RouteOrigin::configured         ? r.protocol
                                                                                               : 2;
                        bytes[start + 22] = r.gateway ? 0 : 253;
                        bytes[start + 23] = 1;
                        if (r.length)
                        {
                            attribute(1, r.prefix);
                        }
                        if (r.gateway)
                        {
                            attribute(5, *r.gateway);
                        }
                        if constexpr (sizeof(r.prefix) == 4)
                        {
                            if (r.origin == net::RouteOrigin::connected)
                            {
                                for (const auto& a : nic.addresses4())
                                {
                                    if (!a.secondary && a.covers(r.prefix, r.length))
                                    {
                                        attribute(7, a.address);
                                        break;
                                    }
                                }
                            }
                        }
                        std::array<u8, 4> word{};
                        L::store(word, 0, 4, nic.index);
                        attribute(4, word);
                        L::store(word, 0, 4, r.metric);
                        attribute(6, word);
                        if (r.expires != ~u64{0})
                        {
                            L::store(word, 0, 4, seconds(r.expires));
                            attribute(23, word);
                        }
                        finish();
                    }
                );
            };
            if (!request.family || request.family == 2)
            {
                dump(nic.routes4(), 2);
            }
            if (nic.config().ipv6 && (!request.family || request.family == 10))
            {
                dump(nic.routes6(), 10);
            }
        }
        else if (request.type == 34)
        {
            const auto rule = [&](u8 family, u8 table, u32 priority)
            {
                if (request.family && request.family != family)
                {
                    return;
                }
                begin(32, request.sequence, 12);
                bytes[start + 16] = family;
                bytes[start + 20] = table;
                bytes[start + 23] = 1; // FR_ACT_TO_TBL
                std::array<u8, 4> word{};
                L::store_int(word, 0, priority);
                attribute(6, word);
                L::store_int(word, 0, table);
                attribute(15, word);
                finish();
            };
            rule(2, 255, 0);
            rule(2, 254, 32766);
            rule(2, 253, 32767);
            rule(10, 255, 0);
            rule(10, 254, 32766);
        }
        else if (request.type == 30)
        {
            const auto dump = [&](const auto& cache, u8 family)
            {
                if (request.family && request.family != family)
                {
                    return;
                }
                cache.each(
                    [&](const auto& n)
                    {
                        constexpr std::array<u16, 6> states{1, 2, 4, 8, 16, 128};
                        begin(28, request.sequence, 12);
                        bytes[start + 16] = family;
                        L::store_int(bytes, start + 20, nic.index);
                        L::store16(bytes, start + 24, states[static_cast<usize>(n.state)]);
                        bytes[start + 26] = n.router ? 128 : 0;
                        bytes[start + 27] = 1;
                        attribute(1, n.address);
                        if (n.state != net::NeighbourState::incomplete)
                        {
                            attribute(2, n.mac);
                        }
                        finish();
                    }
                );
            };
            dump(nic.arp(), 2);
            if (nic.config().ipv6)
            {
                dump(nic.neighbours(), 10);
            }
        }
        else if (request.type == 68)
        {
            // Replay the current RTM_NEWNDUSEROPT records on demand.
            nic.each_server(
                [&](const auto& server)
                {
                    begin(68, request.sequence, 40);
                    bytes[start + 16] = 10;
                    L::store16(bytes, start + 18, 24);
                    L::store(bytes, start + 20, 4, nic.index);
                    bytes[start + 24] = 134;
                    bytes[start + 32] = 25;
                    bytes[start + 33] = 3;
                    for (usize i = 0; i < 4; ++i)
                    {
                        bytes[start + 36 + i] = static_cast<u8>(seconds(server.expires) >> (24 - 8 * i));
                    }
                    for (usize i = 0; i < 16; ++i)
                    {
                        bytes[start + 40 + i] = server.address[i];
                    }
                    attribute(1, server.router);
                    finish();
                }
            );
        }
        else if (request.type == 18)
        {
            if (nic.configured() && single_link != 2)
            {
                link(false);
            }
            if (!single_link || single_link == 2)
            {
                link(true);
            }
            if (single_link)
            {
                return;
            }
        }
        else
        {
            if (!request.family || request.family == 2)
            {
                for (const auto& v4 : nic.addresses4())
                {
                    address(nic.index, v4.prefix, v4.address, 0);
                    bytes[start + 18] = (v4.valid_until == ~u64{0} ? 128 : 0)
                                        | (v4.preferred_until <= nic.now() ? 32 : 0) | v4.secondary;
                    std::array<u8, 16> cache{};
                    L::store(cache, 0, 4, seconds(v4.preferred_until));
                    L::store(cache, 4, 4, seconds(v4.valid_until));
                    attribute(6, cache);
                    attribute(3, std::span{v4.label}.first(nic.label_of(v4).size() + 1));
                    if (v4.prefix < 31)
                    {
                        auto broadcast = v4.address;
                        for (usize bit = v4.prefix; bit < 32; ++bit)
                        {
                            broadcast[bit / 8] |= 0x80u >> (bit % 8);
                        }
                        attribute(4, broadcast);
                    }
                    finish();
                }
                address(2, 8, net::wire::Ipv4{127, 0, 0, 1}, 254);
                attribute(3, loop);
                finish();
            }
            if (nic.configured() && nic.config().ipv6 && (!request.family || request.family == 10))
            {
                static_assert(
                    net::EthernetInterface::max_ipv6_addresses * 72 + net::EthernetInterface::max_ipv4_addresses * 88
                        + 52
                    <= 16 * (92 + 60)
                );
                nic.each_ipv6(
                    [&](const auto& v6)
                    {
                        address(
                            nic.index,
                            v6.prefix,
                            v6.address,
                            v6.address[0] == 0xfe && (v6.address[1] & 0xc0) == 0x80 ? 253 : 0
                        );
                        bytes[start + 18] = (v6.temporary ? 1 : 0) | (v6.nodad ? 2 : 0)
                                            | (v6.state == net::Ipv6AddressState::deprecated ? 32 : 0)
                                            | (v6.state == net::Ipv6AddressState::tentative ? 64 : 0)
                                            | (v6.state == net::Ipv6AddressState::duplicated ? 72 : 0)
                                            | (v6.valid_until == ~u64{0} ? 128 : 0);
                        if (v6.no_prefix_route)
                        {
                            std::array<u8, 4> flags{};
                            L::store(flags, 0, 4, bytes[start + 18] | 512);
                            attribute(8, flags);
                        }
                        std::array<u8, 16> cache{};
                        L::store(cache, 0, 4, seconds(v6.preferred_until));
                        L::store(cache, 4, 4, seconds(v6.valid_until));
                        attribute(6, cache);
                        finish();
                    }
                );
            }
        }
        begin(3, request.sequence, 4);
        finish();
    }
};

// Compare snapshots only while someone is listening. Use one time origin
// so a lifetime counting down does not announce a change every second.
template <abi::linux_user::Profile P>
struct RouteNotifications
{
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    using Monitor = sched::DescriptionStore::RouteMonitor;
    using Image = Monitor::Image;
    using Bytes = std::span<const u8>;

    struct Writer
    {
        Image& image;

        void append(Bytes record)
        {
            if (L::load16(record, 4) == 3)
            {
                return;
            }
            std::copy(record.begin(), record.end(), image.bytes.begin() + image.size);
            image.size += record.size();
        }
    };

    static void sample(Image& image, const net::EthernetInterface& nic, u64 epoch)
    {
        static_assert(
            2 * 84 + 52 + net::EthernetInterface::max_ipv4_addresses * 88
                + net::EthernetInterface::max_ipv6_addresses * 72 + 16 * (92 + 60)
            <= sched::FilePages::page_size
        );
        image.size = 0;
        Writer sink{image};
        RouteReply<P, true, Writer> reply{.output = &sink};
        for (u16 type : {18, 22, 26})
        {
            reply.encode({.type = type}, nic, 0, epoch);
        }
    }

    static void subscription(Monitor& monitor, const net::EthernetInterface& nic, u32 before, u32 after)
    {
        if (!before && after && !monitor.count_listener(true))
        {
            monitor.epoch = nic.now();
            sample(monitor.images[monitor.current], nic, monitor.epoch);
        }
        if (before && !after)
        {
            monitor.count_listener(false);
        }
    }

    static void deliver(sched::RouteDump& socket, sched::FilePages* pool, u32 group, Bytes record)
    {
        if (!(socket.groups & group) || socket.overflow)
        {
            return;
        }
        socket.pool = pool;
        RouteQueue queue{socket};
        queue.append(record);
        if (queue.failed)
        {
            socket.overflow = true;
            socket.publish();
            return;
        }
        queue.tail->group = group;
        queue.commit();
    }

    static void emit(Bytes original, bool removing, u64 elapsed, auto&& send)
    {
        std::array<u8, 128> buffer{};
        auto msg = std::span{buffer}.first(original.size());
        std::copy(original.begin(), original.end(), msg.begin());
        const auto type = L::load16(msg, 4);
        const bool v6 = msg[16] == 10;
        const u32 group = type == 16 ? 1 : type == 20 ? (v6 ? 256 : 16) : (v6 ? 1024 : 64);
        L::store16(msg, 4, type + removing);
        L::store16(msg, 6, 0);
        for (usize at = type == 20   ? 24
                        : type == 24 ? 28
                                     : msg.size();
             at < msg.size();
             at += (L::load16(msg, at) + 3) & ~usize{3})
        {
            if (L::load16(msg, at + 2) != (type == 20 ? 6 : 23))
            {
                continue;
            }
            for (usize field = at + 4; field < at + (type == 20 ? 12 : 8); field += 4)
            {
                const auto seconds = L::load(msg, field, 4);
                if (seconds != ~u32{0})
                {
                    L::store(msg, field, 4, seconds > elapsed ? seconds - elapsed : 0);
                }
            }
        }
        send(group, Bytes{msg});
    }

    static void changes(Monitor& monitor, const net::EthernetInterface& nic, auto&& send)
    {
        if (!monitor.listeners.load(std::memory_order_acquire))
        {
            return;
        }
        auto& old = monitor.images[monitor.current];
        auto& next = monitor.images[monitor.current ^ 1];
        sample(next, nic, monitor.epoch);
        if (old.size == next.size && std::equal(old.bytes.begin(), old.bytes.begin() + old.size, next.bytes.begin()))
        {
            return;
        }
        const auto each = [](const Image& image, auto&& visit)
        {
            for (usize i = 0; i < image.size;)
            {
                const usize n = L::load(image.bytes, i, 4);
                visit(Bytes{image.bytes}.subspan(i, n));
                i += n;
            }
        };
        const auto difference = [&](const Image& from, const Image& to, bool removing)
        {
            each(
                from,
                [&](Bytes a)
                {
                    bool found = false;
                    each(
                        to,
                        [&](Bytes b)
                        {
                            if (found || L::load16(a, 4) != L::load16(b, 4))
                            {
                                return;
                            }
                            if (std::equal(a.begin(), a.end(), b.begin(), b.end()))
                            {
                                found = true;
                                return;
                            }
                            // Changes of link flags and address state update the existing entry.
                            if (!removing)
                            {
                                return;
                            }
                            if (L::load16(a, 4) == 16)
                            {
                                found = L::load(a, 20, 4) == L::load(b, 20, 4);
                            }
                            if (L::load16(a, 4) == 20 && a[16] == b[16] && a[17] == b[17])
                            {
                                found = std::equal(a.begin() + 20, a.begin() + (a[16] == 10 ? 44 : 32), b.begin() + 20);
                            }
                        }
                    );
                    if (!found)
                    {
                        emit(a, removing, (nic.now() - monitor.epoch) / 1000, send);
                    }
                }
            );
        };
        difference(old, next, true);
        difference(next, old, false);
        monitor.current ^= 1;
    }

    static void publish(Kernel& kernel)
    {
        auto& scheduler = kernel.scheduler();
        changes(
            scheduler.route_monitor(),
            kernel.network_interface(),
            [&](u32 group, Bytes msg)
            {
                u16 cursor{};
                while (auto pin = scheduler.next_route_listener(cursor, group))
                {
                    auto& socket = pin->route;
                    const auto ready = socket.ready();
                    deliver(socket, scheduler.file_pages(), group, msg);
                    if (ready != socket.ready())
                    {
                        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, sched::route_wait_key(pin.id()));
                    }
                }
            }
        );
    }
};

using RouteCall = abi::linux_user::TcpCall;

constexpr bool route_receive(RouteCall call)
{
    return call == RouteCall::recvmsg || call == RouteCall::recvfrom || call == RouteCall::read
           || call == RouteCall::readv;
}

constexpr bool route_data_call(RouteCall call)
{
    return route_receive(call) || call == RouteCall::sendmsg || call == RouteCall::sendto || call == RouteCall::write
           || call == RouteCall::writev;
}

template <abi::linux_user::Profile P>
struct RouteVectors
{
    using M = abi::linux_user::UnixMessageCodec<P>;
    std::array<abi::linux_user::UnixMessageVector, 8> vectors{};
    u64 header{}, size{};

    template <class Read>
    i64 decode(RouteCall call, std::array<u64, 6>& a, Read&& read)
    {
        constexpr auto stride = 2 * M::word_bytes;
        const bool message = call == RouteCall::sendmsg || call == RouteCall::recvmsg;
        const bool vectors_only = call == RouteCall::readv || call == RouteCall::writev;
        if (!message && !vectors_only)
        {
            if (call == RouteCall::read || call == RouteCall::write)
            {
                a[3] = a[4] = a[5] = 0;
            }
            return 0;
        }
        u64 ptr = a[1], count = a[2];
        if (message)
        {
            header = ptr;
            std::array<u8, M::header_bytes> bytes{};
            if (!M::range(header, bytes.size()) || !read(header, bytes))
            {
                return -14;
            }
            auto decoded = M::decode_header(bytes);
            if (!decoded)
            {
                return decoded.status().code() == StatusCode::message_size ? -90 : -14;
            }
            const auto& h = decoded.value();
            if (h.vector_count > vectors.size())
            {
                return -90;
            }
            if (call == RouteCall::sendmsg && h.control_length)
            {
                return -95;
            }
            ptr = h.vectors;
            count = h.vector_count;
            a[3] = a[2];
            a[4] = h.name;
            a[5] = call == RouteCall::sendmsg ? h.name_length : header + M::name_length_offset;
        }
        else
        {
            a[3] = a[4] = a[5] = 0;
        }
        if (count > vectors.size())
        {
            return -22;
        }
        if (!M::range(ptr, count * stride))
        {
            return -14;
        }
        for (usize i = 0; i < count; ++i)
        {
            std::array<u8, stride> bytes{};
            if (!read(ptr + i * stride, bytes))
            {
                return -14;
            }
            const auto v = M::decode_vector(bytes);
            if (!v)
            {
                return -14;
            }
            vectors[i] = v.value();
            if (vectors[i].length > (M::maximum_address >> 1) - size)
            {
                return -22;
            }
            size += vectors[i].length;
        }
        a[2] = size;
        return 0;
    }

    template <class Byte, class Copy>
    bool transfer(std::span<Byte> data, Copy&& copy) const
    {
        for (const auto& vector : vectors)
        {
            const auto n = std::min<u64>(data.size(), vector.length);
            if (n && !copy(vector.address, data.first(n)))
            {
                return false;
            }
            data = data.subspan(n);
            if (data.empty())
            {
                return true;
            }
        }
        return data.empty();
    }

    template <class Write>
    bool finish(bool named, u32 flags, Write&& write) const
    {
        std::array<u8, 4> word{};
        std::array<u8, M::word_bytes> empty{};
        if (!named && !write(header + M::name_length_offset, word))
        {
            return false;
        }
        M::store(word, flags);
        return write(header + M::control_length_offset, empty) && write(header + M::flags_offset, word);
    }
};

template <abi::linux_user::Profile P, class Read, class Write>
i64 route_option(sched::RouteDump& socket, bool set, const std::array<u64, 6>& a, Read&& read, Write&& write)
{
    namespace lu = abi::linux_user;
    using Timeout = native::TcpTimeout<P>;
    using L = lu::InterfaceIoctlLayout<P>;
    constexpr usize index = static_cast<usize>(P);
    const u32 option = a[2];
    const bool netlink = a[1] == 270;
    const bool membership = netlink && (option == 1 || option == 2);
    bool* toggle = nullptr;
    if (netlink)
    {
        if (option == 10)
        {
            toggle = &socket.cap_ack;
        }
        if (option == 11)
        {
            toggle = &socket.ext_ack;
        }
        if (option == 12)
        {
            toggle = &socket.strict_check;
        }
        if (!toggle && !(membership && set))
        {
            return -static_cast<i64>(lu::tcp_errno_enoprotoopt[index]);
        }
    }
    else if (a[1] != lu::tcp_sol_socket[index])
    {
        return -92;
    }
    const bool send = option == lu::tcp_so_sndbuf[index];
    const bool time = !netlink && Timeout::receive(option);
    if (!netlink && !time && !send && option != lu::tcp_so_rcvbuf[index])
    {
        return -92;
    }
    auto& limit = send ? socket.sndbuf : socket.rcvbuf;
    const usize size = time ? Timeout::size(a[1], option) : 4;
    std::array<u8, 16> storage{};
    auto value = std::span{storage}.first(size);
    if (set)
    {
        if (a[4] < size)
        {
            return -22;
        }
        if (!read(a[3], value))
        {
            return -14;
        }
        if (membership)
        {
            const auto group = L::load_int(value, 0);
            if (group < 1 || group > 32)
            {
                return -22;
            }
            const u32 mask = 1u << (group - 1);
            if (!(socket.supported_groups & mask))
            {
                return RouteChangeRequest<P>::unsupported;
            }
            if (option == 1)
            {
                socket.groups |= mask;
            }
            else
            {
                socket.groups &= ~mask;
            }
        }
        else if (toggle)
        {
            *toggle = L::load_int(value, 0) != 0;
        }
        else if (time)
        {
            auto result = Timeout::decode(std::as_bytes(value));
            if (!result)
            {
                return -33;
            }
            socket.timeout_us = result.value();
        }
        else
        {
            const u32 maximum = send ? sched::FilePages::page_size + 32 : socket.capacity;
            limit = std::clamp<u64>(2 * L::load(value, 0, 4), send ? 2048 : 2304, maximum);
        }
        return 0;
    }
    std::array<u8, 4> length{};
    if (!read(a[4], length))
    {
        return -14;
    }
    const auto capacity = L::load_int(length, 0);
    if (capacity < 0)
    {
        return -22;
    }
    if (time)
    {
        Timeout::encode(std::as_writable_bytes(value), socket.timeout_us);
    }
    else
    {
        L::store_int(value, 0, toggle ? *toggle : limit);
    }
    const usize count = std::min<usize>(size, capacity);
    L::store_int(length, 0, count);
    return (count && !write(a[3], value.first(count))) || !write(a[4], length) ? -14 : 0;
}

template <abi::linux_user::Profile P, class Read, class Write, class Changed = std::nullptr_t>
i64 route_transfer(
    sched::RouteDump& pending,
    net::EthernetInterface& nic,
    sched::FilePages* pool,
    bool sending,
    bool admin,
    u32 port,
    const std::array<u64, 6>& a,
    Read&& read,
    Write&& write,
    const RouteVectors<P>* vectors = nullptr,
    Changed changed = nullptr
)
{
    using C = abi::linux_user::UdpConstants<P>;
    using L = abi::linux_user::InterfaceIoctlLayout<P>;
    using Msg = abi::linux_user::UdpMessage;
    const u32 flags = static_cast<u32>(a[3]);
    // musl receives an mq_notify cookie as one datagram with both flags.
    constexpr auto receive = C::receive_flags_mask() | *C::message(Msg::nosignal) | *C::message(Msg::waitall);
    if (flags & ~(sending ? C::send_flags_mask() : receive))
    {
        return -95;
    }
    constexpr usize name_size = 12;
    if (sending)
    {
        if (a[2] < 16)
        {
            return -22;
        }
        if (a[2] > pending.sndbuf - 32)
        {
            return -90;
        }
        if (a[2] > sched::FilePages::page_size)
        {
            return -105;
        }
        if (a[4] && a[5])
        {
            std::array<u8, C::sockaddr_input_limit> address{};
            if (a[5] < name_size || a[5] > address.size())
            {
                return -22;
            }
            if (!read(a[4], std::span{address}.first(a[5])))
            {
                return -14;
            }
            if (L::load16(address, 0) != 16)
            {
                return -22;
            }
            if (L::load_int(address, 4) || L::load_int(address, 8))
            {
                return -95;
            }
        }
        if (!pending.buffer)
        {
            pending.pool = pool;
            pending.buffer = sched::acquire_file_page<sched::RouteDump::Buffer>(pool);
            if (!pending.buffer)
            {
                return -105;
            }
        }
        auto input = std::span{*pending.buffer}.last(a[2]);
        if (!(vectors ? vectors->transfer(input, read) : bool(read(a[1], input))))
        {
            return -14;
        }
        RouteQueue queue{pending};
        if (!queue.reserve(0))
        {
            return -105;
        }
        sched::RouteDump request{
            .port = port,
            .buffer = pending.buffer,
            .cap_ack = pending.cap_ack,
            .ext_ack = pending.ext_ack,
            .strict_check = pending.strict_check
        };
        u32 single_link{};
        const auto result = RouteChangeRequest<P>::send(
            request,
            nic,
            input.size(),
            admin,
            port,
            std::min<usize>(queue.tail->bytes.size(), pending.rcvbuf - pending.queued),
            &single_link,
            changed
        );
        if (result < 0)
        {
            return result;
        }
        if (request.type)
        {
            RouteReply<P, true> reply{.output = &queue};
            reply.encode(request, nic, single_link);
        }
        if (request.queued)
        {
            queue.append(std::span{*request.buffer}.first(request.queued));
        }
        return queue.commit() ? result : -105;
    }
    if (pending.overflow)
    {
        pending.overflow = false;
        pending.publish();
        return -105;
    }
    if (!pending.head)
    {
        return -11;
    }
    const auto bytes = std::span<const u8>{pending.head->bytes}.first(pending.head->length);
    const usize count = std::min<usize>(a[2], bytes.size());
    if (count && !(vectors ? vectors->transfer(bytes.first(count), write) : bool(write(a[1], bytes.first(count)))))
    {
        return -14;
    }
    if (a[4])
    {
        std::array<u8, 4> length{};
        if (!read(a[5], length))
        {
            return -14;
        }
        const auto room = L::load_int(length, 0);
        if (room < 0)
        {
            return -22;
        }
        std::array<u8, name_size> name{};
        L::store16(name, 0, 16);
        L::store(name, 8, 4, pending.head->group);
        L::store_int(length, 0, name_size);
        if ((room && !write(a[4], std::span{name}.first(std::min<usize>(room, name_size)))) || !write(a[5], length))
        {
            return -14;
        }
    }
    if (vectors && vectors->header
        && !vectors->finish(a[4] != 0, count < bytes.size() ? *C::message(Msg::trunc) : 0, write))
    {
        return -14;
    }
    if (!(flags & *C::message(Msg::peek)))
    {
        pending.consume();
    }
    return flags & *C::message(Msg::trunc) ? bytes.size() : count;
}

template <abi::linux_user::Profile P, class Read, class Write, class Changed = std::nullptr_t>
i64 route_io(
    sched::RouteDump& socket,
    net::EthernetInterface& nic,
    sched::FilePages* pool,
    bool admin,
    RouteCall call,
    std::array<u64, 6> a,
    Read&& read,
    Write&& write,
    Changed changed = nullptr
)
{
    RouteVectors<P> vectors{};
    if (const auto e = vectors.decode(call, a, read))
    {
        return e;
    }
    const bool multi = vectors.header || call == RouteCall::readv || call == RouteCall::writev;
    return route_transfer<P>(
        socket,
        nic,
        pool,
        !route_receive(call),
        admin,
        socket.port,
        a,
        read,
        write,
        multi ? &vectors : nullptr,
        changed
    );
}

template <abi::linux_user::Profile P>
i64 route_dump(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    abi::linux_user::TcpCall call,
    const std::array<u64, 6>& a
)
{
    using C = abi::linux_user::UdpConstants<P>;
    auto& scheduler = kernel.scheduler();
    auto& resources = process.resources();
    using Call = abi::linux_user::TcpCall;
    if (call == Call::socket)
    {
        const u32 type = a[1];
        if (a[2])
        {
            return -93;
        }
        if ((type & C::sock_type_mask) != 3 && (type & C::sock_type_mask) != C::sock_dgram)
        {
            return -94;
        }
        if (type & ~(C::sock_type_mask | C::sock_cloexec | C::sock_nonblock))
        {
            return -22;
        }
        auto reserved = scheduler.reserve_descriptor_slot(resources);
        if (!reserved)
        {
            return -syscall::ErrnoMapper::errno_for(reserved.status());
        }
        const auto fd = reserved.value().fd;
        auto open = scheduler.allocate_description(
            {.readable = true,
             .writable = true,
             .flags = posix::o_RDWR | (type & C::sock_nonblock ? posix::o_NONBLOCK : 0u),
             .route = {.socket = true}}
        );
        if (open)
        {
            auto status =
                scheduler
                    .install_reserved_descriptor(resources, reserved.value(), open.value(), type & C::sock_cloexec);
            if (status)
            {
                return fd;
            }
            scheduler.discard_description(open.value());
            scheduler.cancel_descriptor_slot(resources, reserved.value());
            return -syscall::ErrnoMapper::errno_for(status);
        }
        scheduler.cancel_descriptor_slot(resources, reserved.value());
        return -syscall::ErrnoMapper::errno_for(open.status());
    }
    auto pin = kernel.posix().pin(static_cast<i32>(a[0]));
    if (!pin || !pin->route.socket)
    {
        return -9;
    }
    const net::ServiceScope gate{net::ServiceScope::Access::update};
    auto& socket = pin.get()->route;
    const auto read = [&](u64 address, std::span<u8> bytes)
    { return uaccess::copy_from_user(resources.native_space, bytes.data(), address, bytes.size()); };
    const auto write = [&](u64 address, std::span<const u8> bytes)
    { return uaccess::copy_to_user(resources.native_space, address, bytes.data(), bytes.size()); };
    const auto bind = [&](u32 wanted)
    {
        return route_bind(
            socket,
            wanted,
            process.pid(),
            [&](auto&& visitor) { scheduler.visit_route_sockets(visitor); }
        );
    };
    const bool option = call == Call::getsockopt || call == Call::setsockopt;
    if (option || call == Call::bind || call == Call::connect || call == Call::getsockname || call == Call::getpeername)
    {
        const auto before = socket.groups;
        const auto result = option ? route_option<P>(socket, call == Call::setsockopt, a, read, write)
                                   : route_name<P>(socket, call, a, read, write, bind);
        RouteNotifications<P>::subscription(
            scheduler.route_monitor(),
            kernel.network_interface(),
            before,
            socket.groups
        );
        return result;
    }
    if (!route_data_call(call))
    {
        return -95;
    }
    if (!route_receive(call))
    {
        if (auto status = bind(0); status)
        {
            return status;
        }
    }
    const bool ready = socket.ready();
    const auto result = route_io<P>(
        socket,
        kernel.network_interface(),
        scheduler.file_pages(),
        process.credentials().euid == 0,
        call,
        a,
        read,
        write,
        [&](usize reserved)
        {
            // Preserve the sender's ACK allocation while announcing each
            // intermediate mutation, even when the sender also subscribes.
            socket.queued += reserved;
            ++socket.packets;
            RouteNotifications<P>::publish(kernel);
            --socket.packets;
            socket.queued -= reserved;
        }
    );
    if (!route_receive(call) && result >= 0)
    {
        RouteNotifications<P>::publish(kernel);
    }
    if (!ready && socket.ready())
    {
        scheduler.wake_waiters(sched::ThreadWaitReason::device_read, sched::route_wait_key(pin.id()));
    }
    return result;
}
} // namespace ok::user::linux_bootstrap
