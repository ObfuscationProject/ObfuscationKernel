// Real configured runtime/origin/OFD dispatch with explicit hosted trap and NIC models.
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_NATIVE_MODEL_MEMORY_BYTES 65536
#include "hosted_extension.hpp"
#include "native_udp_receive_model.hpp"
#include "ok/memory/physical_map.hpp"
#include "ok/net/native_tcp_sdk_profile.hpp"
#include "ok/sched/idle_window.hpp"

#include <algorithm>
#include <source_location>

namespace
{
usize checks{};

void expect(bool value, std::source_location where = std::source_location::current())
{
    ++checks;
    if (!value)
    {
        std::fprintf(stderr, "TCP_IMMEDIATE_RUNTIME_FAIL line=%u checks=%zu\n", where.line(), checks);
        std::abort();
    }
}

constexpr net::NativeUdpLink
    link{{2, 0x11, 0x22, 0x33, 0x44, 0x55}, {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}, {192, 0, 2, 2}, {192, 0, 2, 1}};
constexpr uptr address_pointer = hw::user_begin + 768;
constexpr uptr payload_pointer = hw::user_begin + 128;
using Peer = net::tcp::Connection<1024, 1024, 536>;

class Entropy final : public driver::EntropySource
{
public:
    Status fill(std::span<std::byte> output) override
    {
        for (auto& byte : output)
        {
            byte = std::byte{++value};
        }
        return {};
    }

    u8 value{};
};

class Link final : public HostedExtension
{
public:
    bool offline{};

    Status shutdown_capability(Kernel&) override
    {
        return offline ? Status{} : Status::unsupported();
    }

    Result<net::InterfaceConfig> network_interface(Kernel&) override
    {
        if (offline)
        {
            return Status::unsupported();
        }
        ++queries;
        return net::InterfaceConfig{
            link.local_mac,
            1500,
            net::Ipv4Configuration{link.local_ip, 24, link.peer_ip, link.peer_mac},
            true
        };
    }

    Result<net::NativeUdpTransmitState> network_poll_transmit(Kernel&, usize budget) override
    {
        expect(budget == 8);
        if (bounded && !failed)
        {
            expect(completed <= count);
            head = (head + completed) % outgoing.size();
            count -= completed;
            const net::NativeUdpTransmitState state{completed, outgoing.size() - count};
            completed = 0;
            return state;
        }
        return failed ? Result<net::NativeUdpTransmitState>{Status::io_error("hosted NIC failure")}
                      : Result<net::NativeUdpTransmitState>{net::NativeUdpTransmitState{0, 8}};
    }

    Result<usize> network_receive(Kernel&, std::span<std::byte> output) override
    {
        ++receives;
        if (!incoming_count)
        {
            return Status::would_block();
        }
        const auto size = incoming_lengths[incoming_head];
        expect(size <= output.size());
        std::copy_n(incoming[incoming_head].begin(), size, output.begin());
        incoming_head = (incoming_head + 1) % incoming.size();
        --incoming_count;
        return size;
    }

    Status network_try_transmit(Kernel&, std::span<const std::byte> frame) override
    {
        ++submissions;
        if (bounded && count == outgoing.size())
        {
            return Status::would_block();
        }
        expect(frame.size() <= outgoing[0].size() && count < outgoing.size());
        const usize slot = (head + count) % outgoing.size();
        std::copy(frame.begin(), frame.end(), outgoing[slot].begin());
        lengths[slot] = frame.size();
        ++count;
        return {};
    }

    // Immediate sends (native UDP sendto) take the same TX queue.
    Status network_transmit(Kernel& kernel, std::span<const std::byte> frame) override
    {
        return network_try_transmit(kernel, frame);
    }

    void receive_peer(Peer& peer)
    {
        if (!count)
        {
            std::fprintf(
                stderr,
                "TCP_IMMEDIATE_PEER_EMPTY submissions=%zu receives=%zu peer_state=%u\n",
                submissions,
                receives,
                static_cast<unsigned>(peer.snapshot().state)
            );
        }
        expect(count != 0);
        while (count)
        {
            auto ethernet = net::wire::ethernet({outgoing[head].data(), lengths[head]});
            CHECK(ethernet);
            auto accepted = peer.receive(ethernet.value().payload, mock::now / 1000000);
            CHECK(accepted);
            head = (head + 1) % outgoing.size();
            --count;
        }
    }

    void send_peer(Peer& peer, u16 type = 0x0800)
    {
        expect(!incoming_count);
        // ACK and data/FIN are distinct prepared packets. Retain every accepted
        // copied frame, matching the bounded NIC queue contract.
        while (incoming_count < incoming.size())
        {
            const usize slot = (incoming_head + incoming_count) % incoming.size();
            auto& bytes = incoming[slot];
            auto prepared = peer.prepare(std::span{bytes}.subspan(14), mock::now / 1000000);
            CHECK(prepared);
            if (!prepared.value())
            {
                break;
            }
            const auto packet = *prepared.value();
            for (usize at = 0; at < 6; ++at)
            {
                bytes[at] = std::byte{link.local_mac[at]};
                bytes[at + 6] = std::byte{link.peer_mac[at]};
            }
            net::wire::be16(bytes, 12, type);
            incoming_lengths[slot] = packet.length + 14;
            ++incoming_count;
            CHECK(peer.complete_transmit(packet.token, true, mock::now / 1000000));
        }
        expect(incoming_count != 0);
    }

    std::array<std::array<std::byte, 1514>, 8> incoming{};
    std::array<usize, 8> incoming_lengths{};
    std::array<std::array<std::byte, 1514>, 8> outgoing{};
    std::array<usize, 8> lengths{};
    usize queries{}, receives{}, submissions{}, incoming_head{}, incoming_count{}, head{}, count{};
    bool failed{};
    bool bounded{};
    usize completed{};
};

Entropy entropy;
Link extension;

struct Group
{
    u64 pid{};
    bool linux{};
};

Group create(Kernel& kernel, bool linux)
{
    auto made = kernel.scheduler().create_user_process(
        "tcp-immediate-host",
        kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 4096})
    );
    CHECK(made);
    auto* process = kernel.scheduler().find(made.value());
    process->resources().personality = linux ? sched::UserPersonality::linux : sched::UserPersonality::native;
    process->resources().native_space = {0x100000 + made.value() * 4096, static_cast<u32>(made.value() % 16), 1};
    auto& thread = process->leader();
    CHECK(native::prepare_native_thread(thread));
    // Keep SIGPIPE pending so the model can check both errno and delivery.
    thread.native_signal_mask.set(13);
    thread.native_active = true;
    CHECK(kernel.scheduler().set_runnable(made.value()));
    CHECK(kernel.scheduler().activate_thread(made.value(), made.value()));
    CHECK(kernel.posix().activate(made.value()));
    native::runtime_kernel = &kernel;
    native::started = true;
    return {made.value(), linux};
}

void retire(Kernel& kernel, Group group)
{
    native::release_process(kernel, group.pid);
    CHECK(kernel.scheduler().exit_process(group.pid, 0));
    CHECK(kernel.scheduler().reap_orphans());
    expect(native::runtime_status().ok() && native::entry_stacks.accounting().leased_slots == 0);
}

Group server_owner{}, client_owner{};

i64 invoke(
    Kernel& kernel,
    Group group,
    u32 number,
    std::array<uptr, 6> arguments,
    bool park = false,
    std::source_location where = std::source_location::current()
)
{
    auto* process = kernel.scheduler().find(group.pid);
    CHECK(process);
    auto* caller = kernel.scheduler().find_thread(group.pid, group.pid);
    CHECK(caller);
    if (client_owner.pid)
    {
        const auto other = group.pid == client_owner.pid ? server_owner.pid : client_owner.pid;
        auto* sibling = kernel.scheduler().find_thread(other, other);
        // Keep a parked peer active so housekeeping can wake its wait.
        sibling->native_active = sibling->syscall_pending;
        caller->native_active = true;
    }
    CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
    CHECK(kernel.posix().activate(group.pid));
    hw::UserFrame frame{};
    frame.pc = hw::user_begin + 256;
    frame.sp = hw::user_begin + 4096;
    frame.registers[14] = number;
    constexpr std::array<usize, 6> slots{9, 10, 11, 5, 7, 6};
    for (usize at = 0; at < slots.size(); ++at)
    {
        frame.registers[slots[at]] = arguments[at];
    }
    caller->native_frame = frame;
    caller->syscall_pending = false;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto entries = mock::entries;
    expect(native::step(kernel));
    expect(mock::entries == entries + 1);
    expect(native::runtime_status().ok() && caller->syscall_pending == park, where);
    expect(!native::TcpImmediateAccess<lu::Profile::x86_64>::acquire(native::syscall_origins, *process, *caller));
    return static_cast<i64>(caller->native_frame.registers[14]);
}

constexpr uptr name_length_pointer = hw::user_begin + 1000;

// A name call's copied record and reported length (x86_64: the native and
// Linux records share family, port and address offsets).
struct Name
{
    i64 result{};
    u32 length{};
    std::array<u8, 28> record{};
};

Name name_call(Kernel& kernel, Group group, u32 number, i32 fd, i32 capacity)
{
    std::memset(mock::memory.data() + 768, 0xa5, 28);
    std::memcpy(mock::memory.data() + 1000, &capacity, sizeof(capacity));
    Name out;
    out.result = invoke(kernel, group, number, {static_cast<uptr>(fd), address_pointer, name_length_pointer});
    std::memcpy(&out.length, mock::memory.data() + 1000, sizeof(out.length));
    std::memcpy(out.record.data(), mock::memory.data() + 768, out.record.size());
    return out;
}

// A zero-timeout poll of one descriptor: its revents, or the error.
i64 poll_now(Kernel& kernel, Group group, i32 fd, i16 events)
{
    ok_pollfd entry{fd, events, 0};
    std::memcpy(mock::memory.data() + 896, &entry, sizeof(entry));
    const auto ready = invoke(kernel, group, 7, {hw::user_begin + 896, 1, 0});
    std::memcpy(&entry, mock::memory.data() + 896, sizeof(entry));
    return ready < 0 ? ready : static_cast<u16>(entry.revents);
}

// getsockopt(fd, level, option) into a four-byte value with `capacity`.
struct Option
{
    i64 result{};
    u32 length{};
    u32 value{};
};

Option option_call(Kernel& kernel, Group group, i32 fd, u32 level, u32 option, i32 capacity = 4)
{
    std::memset(mock::memory.data() + 768, 0xa5, 4);
    std::memcpy(mock::memory.data() + 1000, &capacity, sizeof(capacity));
    Option out;
    out.result =
        invoke(kernel, group, 55, {static_cast<uptr>(fd), level, option, address_pointer, name_length_pointer});
    std::memcpy(&out.length, mock::memory.data() + 1000, sizeof(out.length));
    std::memcpy(&out.value, mock::memory.data() + 768, sizeof(out.value));
    return out;
}

void address(net::wire::Ipv4 ip, u16 port)
{
    std::array<u8, 16> encoded{};
    CHECK(lu::UdpWire<lu::Profile::x86_64>::encode_address(encoded, {2, port, ip}));
    std::memcpy(mock::memory.data() + 768, encoded.data(), encoded.size());
}

net::TcpStreamHandle stream(Kernel& kernel, Group group, i32 fd)
{
    const auto* process = kernel.scheduler().find(group.pid);
    CHECK(process);
    const auto* slot = process->fd_table().entry(fd);
    CHECK(slot && slot->used);
    const auto* description = kernel.scheduler().open_description(slot->description);
    CHECK(description);
    return description->native_tcp_handle;
}

void address6(u16 family, const net::wire::Ipv6& ip, u16 port)
{
    std::array<u8, 28> encoded{};
    CHECK(lu::Ipv6SocketAddressCodec<lu::Profile::x86_64>::encode(encoded, {family, port, 0x01020304u, ip, 9}));
    std::memcpy(mock::memory.data() + 768, encoded.data(), encoded.size());
}

// Feeds the peer only TCP segments; interface frames (DAD, ND) are dropped.
void receive_tcp6(Peer& peer)
{
    while (extension.count)
    {
        auto& frame = extension.outgoing[extension.head];
        auto ethernet = net::wire::ethernet({frame.data(), extension.lengths[extension.head]});
        CHECK(ethernet);
        if (ethernet.value().type == net::wire::ethertype_ipv6)
        {
            auto ip = net::wire::ipv6(ethernet.value().payload);
            CHECK(ip);
            if (ip.value().protocol == net::wire::protocol_tcp)
            {
                CHECK(peer.receive(ethernet.value().payload, mock::now / 1000000));
            }
        }
        extension.head = (extension.head + 1) % extension.outgoing.size();
        --extension.count;
    }
}

void poll6(Kernel& kernel, Peer* peer = nullptr)
{
    CHECK(kernel.poll_network());
    if (peer)
    {
        receive_tcp6(*peer);
    }
    else
    {
        extension.head = extension.count = 0;
    }
}

// AF_INET6 streams through the configured runtime: v6-only record rules for
// both personalities, then a connect and an accept over the hosted link.
void ipv6_exercise(Kernel& kernel, bool linux, u16 port)
{
    namespace wire = net::wire;
    const auto self = wire::link_local_from_mac(link.local_mac), router = wire::link_local_from_mac(link.peer_mac);
    const wire::Ipv6 remote{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9};
    const wire::Ipv6 mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 0, 2, 2};
    auto group = create(kernel, linux);
    const auto fd = invoke(kernel, group, 41, {10, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    const auto handle = stream(kernel, group, static_cast<i32>(fd));
    expect(kernel.native_tcp().snapshot(handle).value().family == net::Family::ipv6);
    const auto datagram = invoke(kernel, group, 41, {10, OK_SOCK_DGRAM | OK_SOCK_NONBLOCK, 0});
    expect(datagram >= 3);
    for (auto socket : {fd, datagram})
    {
        const auto domain = option_call(kernel, group, static_cast<i32>(socket), OK_SOL_SOCKET, OK_SO_DOMAIN);
        const auto protocol = option_call(kernel, group, static_cast<i32>(socket), OK_SOL_SOCKET, OK_SO_PROTOCOL);
        expect(domain.result == 0 && domain.length == 4 && domain.value == 10);
        expect(protocol.result == 0 && protocol.length == 4 && protocol.value == (socket == fd ? 6u : 17u));
    }
    expect(invoke(kernel, group, 3, {static_cast<uptr>(datagram)}) == 0);
    // Duplicate address detection settles the link-local address first.
    for (usize step = 0; step < 4 && !kernel.network_interface().local(self); ++step)
    {
        mock::now += 1000000000;
        poll6(kernel);
    }
    expect(kernel.network_interface().local(self));
    const auto at = static_cast<uptr>(fd);
    address6(10, self, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 16}) == -22);
    address6(2, self, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 28}) == -97);
    address6(10, mapped, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 28}) == -22);
    address6(10, remote, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 28}) == -99);
    // Linux admits the RFC 2133 length; the native record is exact.
    address6(10, self, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 24}) == (linux ? 0 : -22));
    if (!linux)
    {
        expect(invoke(kernel, group, 49, {at, address_pointer, 28}) == 0);
    }
    expect(kernel.native_tcp().snapshot(handle).value().local == (net::tcp::Endpoint{self, port}));
    address(link.peer_ip, 7000);
    expect(invoke(kernel, group, 42, {at, address_pointer, 16}) == -22);
    address6(2, router, 7000);
    expect(invoke(kernel, group, 42, {at, address_pointer, 28}) == -97);
    address6(10, mapped, 7000);
    expect(invoke(kernel, group, 42, {at, address_pointer, 28}) == -101);
    address6(10, remote, 7000);
    expect(invoke(kernel, group, 42, {at, address_pointer, 28}) == -101);
    address6(10, router, 7000);
    expect(invoke(kernel, group, 42, {at, address_pointer, 28}) == -115);
    // A first SYN waits for neighbour discovery; the router's advert releases it.
    Peer peer;
    CHECK(peer.passive_open({router, 7000}, 4000 + port, mock::now / 1000000));
    poll6(kernel, &peer);
    std::array<std::byte, 128> advert{};
    auto na = wire::build_neighbor_advertisement(
        std::span{advert}.subspan(14),
        router,
        self,
        router,
        true,
        true,
        true,
        link.peer_mac
    );
    CHECK(na && wire::build_ethernet(advert, link.local_mac, link.peer_mac, wire::ethertype_ipv6, na.value()));
    std::copy_n(advert.begin(), 14 + na.value(), extension.incoming[extension.incoming_head].begin());
    extension.incoming_lengths[extension.incoming_head] = 14 + na.value();
    extension.incoming_count = 1;
    poll6(kernel, &peer);
    poll6(kernel, &peer);
    extension.send_peer(peer, wire::ethertype_ipv6);
    poll6(kernel, &peer);
    expect(peer.snapshot().state == net::tcp::State::established);
    expect(peer.snapshot().peer_mss == 1440);
    const std::array<std::byte, 3> data{std::byte{'v'}, std::byte{'6'}, std::byte{'!'}};
    std::copy(data.begin(), data.end(), mock::memory.begin() + 128);
    expect(invoke(kernel, group, 1, {at, payload_pointer, data.size()}) == 3);
    poll6(kernel, &peer);
    std::array<std::byte, 8> received{};
    auto read = peer.read(received);
    CHECK(read);
    expect(read.value() == 3 && received[1] == std::byte{'6'});
    // Connected IPv6 names: 28 bytes, family 10, scope 1 for link-local.
    for (u32 number : {51u, 52u})
    {
        const auto name = name_call(kernel, group, number, static_cast<i32>(at), 28);
        const auto& ip = number == 51 ? self : router;
        const u16 expected_port = number == 51 ? port : 7000;
        expect(name.result == 0 && name.length == 28 && name.record[0] == 10 && name.record[1] == 0);
        expect(
            name.record[2] == static_cast<u8>(expected_port >> 8) && name.record[3] == static_cast<u8>(expected_port)
        );
        expect(std::equal(ip.begin(), ip.end(), name.record.begin() + 8) && name.record[24] == 1);
    }
    expect(invoke(kernel, group, 3, {at}) == 0);

    // A listener's accepted peer is a 28-byte sockaddr_in6 with scope 1.
    const auto listener = invoke(kernel, group, 41, {10, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(listener >= 3);
    const auto server = static_cast<uptr>(listener);
    address6(10, self, static_cast<u16>(port + 1));
    expect(invoke(kernel, group, 49, {server, address_pointer, 28}) == 0);
    expect(invoke(kernel, group, 50, {server, 2}) == 0);
    Peer client;
    CHECK(client.active_open({router, 7001}, {self, static_cast<u16>(port + 1)}, 9000 + port, mock::now / 1000000));
    extension.send_peer(client, wire::ethertype_ipv6);
    poll6(kernel, &client);
    extension.send_peer(client, wire::ethertype_ipv6);
    poll6(kernel, &client);
    expect(client.snapshot().state == net::tcp::State::established);
    constexpr uptr length_pointer = hw::user_begin + 896;
    const u32 capacity = 64;
    std::memcpy(mock::memory.data() + 896, &capacity, sizeof(capacity));
    std::fill_n(mock::memory.begin() + 768, 64, std::byte{0x5a});
    const auto accepted = invoke(kernel, group, 288, {server, address_pointer, length_pointer, 0});
    expect(accepted >= 3);
    u32 reported{};
    std::memcpy(&reported, mock::memory.data() + 896, sizeof(reported));
    expect(reported == 28);
    auto name = lu::Ipv6SocketAddressCodec<lu::Profile::x86_64>::decode(
        {reinterpret_cast<const u8*>(mock::memory.data() + 768), 28}
    );
    expect(name && name.value().family == 10 && name.value().port == 7001 && name.value().address == router);
    expect(name.value().scope_id == 1 && name.value().flowinfo == 0 && mock::memory[768 + 28] == std::byte{0x5a});
    expect(
        kernel.native_tcp().snapshot(stream(kernel, group, static_cast<i32>(accepted))).value().family
        == net::Family::ipv6
    );
    expect(invoke(kernel, group, 3, {static_cast<uptr>(accepted)}) == 0);
    expect(invoke(kernel, group, 3, {server}) == 0);
    retire(kernel, group);
}

// A blocking poll over a stream sleeps on the endpoint's wait queue: idle
// passes leave it unevaluated and the peer's data wakes it.
native::PollWait* poll_wait(sched::ProcessId pid)
{
    for (const auto& entry : native::poll_waits)
    {
        if (entry.pid == pid)
        {
            if (auto resolved = native::poll_objects.resolve(entry.object))
            {
                return resolved.value();
            }
        }
    }
    return nullptr;
}

// The poll's entries on the stream's wait channel (spec 4.3).
usize tcp_poll_links(Kernel& kernel, Group group, i32 fd)
{
    const auto* slot = kernel.scheduler().find(group.pid)->fd_table().entry(fd);
    const auto* open = slot && slot->used ? kernel.scheduler().open_description(slot->description) : nullptr;
    const auto key = open ? kernel.native_tcp_waits().poll_channel(open->native_tcp_handle) : std::nullopt;
    return key ? kernel.scheduler().wait_channels().linked(static_cast<u8>(sched::ThreadWaitReason::tcp_stream), *key)
               : 0;
}

void poll_until_data(Kernel& kernel, Group group, i32 fd, Peer& peer, std::span<const std::byte> data)
{
    auto* caller = kernel.scheduler().find_thread(group.pid, group.pid);
    CHECK(caller);
    constexpr uptr fds = hw::user_begin + 896;
    ok_pollfd entry{fd, OK_POLLIN, 0};
    std::memcpy(mock::memory.data() + 896, &entry, sizeof(entry));
    CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
    CHECK(kernel.posix().activate(group.pid));
    hw::UserFrame frame{};
    frame.pc = hw::user_begin + 256;
    frame.sp = hw::user_begin + 4096;
    frame.registers[14] = group.linux ? 7 : OK_SYS_POLL;
    frame.registers[9] = fds;
    frame.registers[10] = 1;
    frame.registers[11] = ~uptr{0};
    caller->native_frame = frame;
    caller->syscall_pending = false;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    expect(native::step(kernel));
    expect(caller->syscall_pending);
    mock::entry_trap = {hw::TrapKind::timer};
    auto* wait = poll_wait(group.pid);
    expect(wait && tcp_poll_links(kernel, group, fd) == 1);
    for (usize pass = 0; pass < 3; ++pass)
    {
        // An idle pass: nothing is due, so the step may report idle.
        static_cast<void>(native::step(kernel));
        expect(caller->syscall_pending && tcp_poll_links(kernel, group, fd) == 1);
    }
    CHECK(peer.write(data));
    extension.send_peer(peer);
    CHECK(kernel.poll_network());
    expect(extension.count == 1);
    extension.receive_peer(peer);
    expect(native::step(kernel));
    expect(
        !caller->syscall_pending && static_cast<i64>(caller->native_frame.registers[14]) == 1 && !poll_wait(group.pid)
    );
    std::memcpy(&entry, mock::memory.data() + 896, sizeof(entry));
    expect(entry.revents == OK_POLLIN);
}

// sendto/recvfrom on a connected stream are write/read with flags: TCP
// ignores a destination (after copying it) and names no source, so a
// requested source length becomes 0 (Linux __sys_sendto, __sys_recvfrom).
void stream_messages(Kernel& kernel, Group group, i32 fd, Peer& peer)
{
    const auto at = static_cast<uptr>(fd);
    const std::array<std::byte, 3> data{std::byte{'s'}, std::byte{'n'}, std::byte{'d'}};
    std::copy(data.begin(), data.end(), mock::memory.begin() + 128);
    expect(invoke(kernel, group, 44, {at, payload_pointer, 3, 0x100, 0, 0}) == -95); // MSG_WAITALL
    address(link.peer_ip, 9);
    expect(invoke(kernel, group, 44, {at, payload_pointer, 3, 0, address_pointer, 129}) == -22);
    expect(
        invoke(kernel, group, 44, {at, payload_pointer, 3, OK_MSG_NOSIGNAL | OK_MSG_DONTWAIT, address_pointer, 16}) == 3
    );
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    std::array<std::byte, 8> got{};
    auto read = peer.read(got);
    CHECK(read);
    expect(read.value() == 3 && got[0] == std::byte{'s'} && got[2] == std::byte{'d'});
    const auto deliver = [&]
    {
        CHECK(peer.write(data));
        extension.send_peer(peer);
        CHECK(kernel.poll_network());
        mock::now += Peer::ack_delay_ms * 1000000;
        CHECK(kernel.poll_network());
        extension.receive_peer(peer);
    };
    const auto capacity = [](i32 value) { std::memcpy(mock::memory.data() + 1000, &value, sizeof(value)); };
    const auto length = []
    {
        i32 value{};
        std::memcpy(&value, mock::memory.data() + 1000, sizeof(value));
        return value;
    };
    const auto mark = [&]
    {
        if (group.linux)
        {
            capacity(-1);
            expect(invoke(kernel, group, 16, {at, 0x8905, name_length_pointer}) == 0 && length() == 0);
        }
    };
    mark();
    expect(invoke(kernel, group, 44, {at, payload_pointer, 1, 1}) == -95);
    if (group.linux)
    {
        expect(invoke(kernel, group, 16, {at, 0x8905, 0}) == -14);
        std::fill_n(mock::memory.begin() + 2048, 64, std::byte{});
        expect(invoke(kernel, group, 299, {at, hw::user_begin + 2048, 1, 1, 0}) == -22);
        expect(invoke(kernel, group, 307, {at, hw::user_begin + 2048, 1, 1}) == -95);
        expect(invoke(kernel, group, 45, {at, payload_pointer, 1, 1}) == -22);
    }
    deliver();
    mark();
    expect(invoke(kernel, group, 45, {at, payload_pointer, 8, 0x1, 0, 0}) == (group.linux ? -22 : -95));
    capacity(16);
    expect(invoke(kernel, group, 45, {at, payload_pointer, 8, OK_MSG_PEEK, address_pointer, name_length_pointer}) == 3);
    expect(length() == 0);
    capacity(16);
    expect(
        invoke(kernel, group, 45, {at, payload_pointer, 8, OK_MSG_DONTWAIT, address_pointer, name_length_pointer}) == 3
    );
    expect(length() == 0 && mock::memory[128] == std::byte{'s'});
    expect(invoke(kernel, group, 45, {at, payload_pointer, 8, 0, 0, 0}) == -11);
    // A negative source length is EINVAL after the bytes were taken.
    deliver();
    capacity(-1);
    expect(invoke(kernel, group, 45, {at, payload_pointer, 8, 0, address_pointer, name_length_pointer}) == -22);
    expect(invoke(kernel, group, 45, {at, payload_pointer, 8, 0, 0, 0}) == -11);
}

// The router answers an IPv6 SYN with port unreachable: the executor routes
// the ICMPv6 error to the connection (after ipv6_exercise resolved the router).
void icmp6_refusal(Kernel& kernel, u16 port)
{
    namespace wire = net::wire;
    const auto self = wire::link_local_from_mac(link.local_mac), router = wire::link_local_from_mac(link.peer_mac);
    const auto group = create(kernel, true);
    const auto fd = invoke(kernel, group, 41, {10, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    const auto at = static_cast<uptr>(fd);
    address6(10, self, port);
    expect(invoke(kernel, group, 49, {at, address_pointer, 28}) == 0);
    address6(10, router, 7300);
    expect(invoke(kernel, group, 42, {at, address_pointer, 28}) == -115);
    CHECK(kernel.poll_network());
    bool quoted = false;
    for (; extension.count; extension.head = (extension.head + 1) % extension.outgoing.size(), --extension.count)
    {
        const auto& frame = extension.outgoing[extension.head];
        auto ethernet = wire::ethernet({frame.data(), extension.lengths[extension.head]});
        CHECK(ethernet);
        if (ethernet.value().type != wire::ethertype_ipv6)
        {
            continue;
        }
        auto ip = wire::ipv6(ethernet.value().payload);
        if (quoted || !ip || ip.value().protocol != wire::protocol_tcp)
        {
            continue;
        }
        // Only this connection's SYN; earlier connections may still send.
        auto segment = wire::tcp<wire::Ipv6Family>(ip.value());
        if (!segment || segment.value().fields.source_port != port)
        {
            continue;
        }
        auto& bytes = extension.incoming[extension.incoming_head];
        auto built = wire::build_icmp_error<wire::Ipv6Family>(
            std::span{bytes}.subspan(14),
            router,
            self,
            0,
            wire::icmpv6::unreachable,
            wire::icmpv6::port_unreachable,
            0,
            ethernet.value().payload
        );
        CHECK(built && wire::build_ethernet(bytes, link.local_mac, link.peer_mac, wire::ethertype_ipv6, built.value()));
        extension.incoming_lengths[extension.incoming_head] = built.value() + 14;
        extension.incoming_count = 1;
        quoted = true;
    }
    expect(quoted);
    const auto errors = kernel.native_ethernet_executor().state().icmp_errors;
    CHECK(kernel.poll_network());
    extension.head = extension.count = 0;
    expect(kernel.native_ethernet_executor().state().icmp_errors == errors + 1);
    expect(invoke(kernel, group, 0, {at, payload_pointer, 8}) == -111);
    expect(invoke(kernel, group, 0, {at, payload_pointer, 8}) == 0);
    expect(invoke(kernel, group, 3, {at}) == 0);
    retire(kernel, group);
}

void exercise(Kernel& kernel, bool linux, u16 port)
{
    auto group = create(kernel, linux);
    expect(invoke(kernel, group, 41, {3, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6}) == -97);
    auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK | OK_SOCK_CLOEXEC, 6});
    expect(fd >= 3);
    const auto handle = stream(kernel, group, static_cast<i32>(fd));
    expect(kernel.native_tcp().valid(handle));
    expect(kernel.native_udp().active_sockets() == 0);
    address(link.local_ip, port);
    expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    address(link.peer_ip, 7000);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -115);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -114);
    const auto pending = *kernel.native_tcp().snapshot(handle).value().endpoint;
    for (uptr how : {2, 0, 1})
    {
        expect(invoke(kernel, group, 48, {static_cast<uptr>(fd), how}) == -107);
        const auto state = kernel.native_tcp().endpoints().state(pending).value().transport;
        expect(!state.eof && !state.write_shutdown);
    }
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, 8}) == -11);
    Peer peer;
    CHECK(peer.passive_open({link.peer_ip, 7000}, 4000 + port, mock::now / 1000000));
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    extension.send_peer(peer);
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    expect(peer.snapshot().state == net::tcp::State::established);
    // The next connect observes the established attempt (0), then EISCONN.
    address(link.peer_ip, 7000);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -106);
    const std::array<std::byte, 5>
        english{std::byte{'h'}, std::byte{'e'}, std::byte{'l'}, std::byte{'l'}, std::byte{'o'}};
    std::copy(english.begin(), english.end(), mock::memory.begin() + 128);
    expect(invoke(kernel, group, 1, {static_cast<uptr>(fd), payload_pointer, english.size()}) == 5);
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    std::array<std::byte, 16> received{};
    auto read = peer.read(received);
    CHECK(read);
    expect(read.value() == 5);
    expect(std::equal(english.begin(), english.end(), received.begin()));
    poll_until_data(kernel, group, static_cast<i32>(fd), peer, english);
    const auto endpoint = *kernel.native_tcp().snapshot(handle).value().endpoint;
    expect(kernel.native_tcp().endpoints().state(endpoint).value().transport.receive_buffered == 5);
    mock::write_forbidden = payload_pointer;
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, english.size()}) == -14);
    expect(kernel.native_tcp().endpoints().state(endpoint).value().transport.receive_buffered == 5);
    mock::write_forbidden = 0;
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, english.size()}) == 5);
    expect(std::equal(english.begin(), english.end(), mock::memory.begin() + 128));
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), 0, 0}) == 0);
    stream_messages(kernel, group, static_cast<i32>(fd), peer);
    auto duplicate = invoke(kernel, group, 32, {static_cast<uptr>(fd)});
    expect(duplicate >= 3);
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    expect(kernel.native_tcp().valid(handle));
    CHECK(peer.shutdown_write());
    extension.send_peer(peer);
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    expect(invoke(kernel, group, 0, {static_cast<uptr>(duplicate), payload_pointer, 8}) == 0);
    expect(invoke(kernel, group, 48, {static_cast<uptr>(duplicate), OK_SHUT_WR}) == 0);
    CHECK(kernel.poll_network());
    extension.receive_peer(peer);
    extension.send_peer(peer);
    CHECK(kernel.poll_network());
    expect(invoke(kernel, group, 3, {static_cast<uptr>(duplicate)}) == 0);
    expect(!kernel.native_tcp().valid(handle));
    retire(kernel, group);
}

void listener_errors(Kernel& kernel, bool linux, u16 port)
{
    const auto group = create(kernel, linux);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    address(link.local_ip, port);
    expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    expect(invoke(kernel, group, 50, {static_cast<uptr>(fd), 2}) == 0);
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, 8}) == -107);
    // A send waits for a connection (sk_stream_wait_connect): EPIPE.
    expect(invoke(kernel, group, 1, {static_cast<uptr>(fd), payload_pointer, 8}) == -32);
    expect(invoke(kernel, group, 48, {static_cast<uptr>(fd), OK_SHUT_WR}) == -107);
    // __inet_stream_connect: a listening socket is EISCONN.
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -106);
    // Accept is implemented; an empty nonblocking listener would block.
    for (u32 accept : {43u, 288u})
    {
        expect(invoke(kernel, group, accept, {static_cast<uptr>(fd), 0, 0}) == -11);
    }
    expect(poll_now(kernel, group, static_cast<i32>(fd), OK_POLLIN | OK_POLLOUT) == 0);
    // getsockname reports the bound name; a short capacity copies a prefix
    // and still reports 16; a negative one is EINVAL. A listener has no peer.
    auto name = name_call(kernel, group, 51, static_cast<i32>(fd), 16);
    expect(name.result == 0 && name.length == 16 && name.record[0] == 2 && name.record[1] == 0);
    expect(name.record[2] == static_cast<u8>(port >> 8) && name.record[3] == static_cast<u8>(port));
    expect(std::equal(link.local_ip.begin(), link.local_ip.end(), name.record.begin() + 4) && name.record[16] == 0xa5);
    name = name_call(kernel, group, 51, static_cast<i32>(fd), 4);
    expect(name.result == 0 && name.length == 16 && name.record[3] == static_cast<u8>(port) && name.record[4] == 0xa5);
    name = name_call(kernel, group, 51, static_cast<i32>(fd), -1);
    expect(name.result == -22 && name.record[0] == 0xa5);
    expect(name_call(kernel, group, 52, static_cast<i32>(fd), 16).result == -107);
    expect(invoke(kernel, group, 51, {static_cast<uptr>(fd), 0, name_length_pointer}) == -14);
    // SOL_IP reads the length first (do_ip_getsockopt); a listener accepts.
    expect(invoke(kernel, group, 55, {static_cast<uptr>(fd), 0, 0}) == -14);
    const auto accepting = option_call(kernel, group, static_cast<i32>(fd), OK_SOL_SOCKET, OK_SO_ACCEPTCONN);
    expect(accepting.result == 0 && accepting.length == 4 && accepting.value == 1);
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}
// The gateway answers the SYN with an ICMP unreachable: the handshake fails
// with the errno Linux tcp_v4_err reports for it.
// `report` picks what reports the failure: a read, SO_ERROR or a second
// connect. Port 0 leaves the stream unbound, so connect binds it.
enum class Report
{
    read,
    option,
    connect
};

void icmp_refusal(Kernel& kernel, bool linux, u16 port, u8 code, i64 expected, Report report)
{
    const auto group = create(kernel, linux);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    constexpr i16 both = OK_POLLIN | OK_POLLOUT;
    // Unconnected is TCP_CLOSE: writable and hung up (Linux tcp_poll).
    expect(poll_now(kernel, group, static_cast<i32>(fd), both) == (OK_POLLOUT | OK_POLLHUP));
    if (port)
    {
        address(link.local_ip, port);
        expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    }
    address(link.peer_ip, 7100);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -115);
    expect(poll_now(kernel, group, static_cast<i32>(fd), both) == 0);
    CHECK(kernel.poll_network());
    bool quoted = false;
    for (; extension.count; extension.head = (extension.head + 1) % extension.outgoing.size(), --extension.count)
    {
        const auto& frame = extension.outgoing[extension.head];
        auto ethernet = net::wire::ethernet({frame.data(), extension.lengths[extension.head]});
        CHECK(ethernet);
        auto ip = net::wire::ipv4(ethernet.value().payload);
        if (quoted || !ip || ip.value().protocol != net::wire::protocol_tcp)
        {
            continue;
        }
        auto& bytes = extension.incoming[extension.incoming_head];
        auto built = net::wire::build_icmp_error<net::wire::Ipv4Family>(
            std::span{bytes}.subspan(14),
            link.peer_ip,
            link.local_ip,
            3,
            net::wire::icmpv4::unreachable,
            code,
            0,
            ethernet.value().payload
        );
        CHECK(built);
        for (usize at = 0; at < 6; ++at)
        {
            bytes[at] = std::byte{link.local_mac[at]};
            bytes[at + 6] = std::byte{link.peer_mac[at]};
        }
        net::wire::be16(bytes, 12, 0x0800);
        extension.incoming_lengths[extension.incoming_head] = built.value() + 14;
        extension.incoming_count = 1;
        quoted = true;
    }
    expect(quoted);
    const auto errors = kernel.native_ethernet_executor().state().icmp_errors;
    CHECK(kernel.poll_network());
    extension.head = extension.count = 0;
    expect(kernel.native_ethernet_executor().state().icmp_errors == errors + 1);
    // A refused connect is shut down both ways and failed.
    expect(poll_now(kernel, group, static_cast<i32>(fd), both) == (OK_POLLIN | OK_POLLOUT | OK_POLLERR | OK_POLLHUP));
    expect(invoke(kernel, group, 48, {static_cast<uptr>(fd), 2}) == -107);
    const auto f = static_cast<i32>(fd);
    // The failure is reported once (Linux sock_error).
    if (report == Report::read)
    {
        expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, 8}) == expected);
    }
    if (report == Report::connect)
    {
        address(link.peer_ip, 7100);
        expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == expected);
    }
    if (report == Report::option)
    {
        // A negative length is EINVAL before the error is taken (sk_getsockopt).
        expect(option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR, -1).result == -22);
        const auto taken = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR);
        expect(taken.result == 0 && taken.length == 4 && taken.value == static_cast<u32>(-expected));
    }
    auto none = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR);
    expect(none.result == 0 && none.length == 4 && none.value == 0);
    if (report != Report::connect)
    {
        // Then the closed connection reads EOF, writes EPIPE and has no POLLERR.
        expect(poll_now(kernel, group, f, both) == (OK_POLLIN | OK_POLLOUT | OK_POLLHUP));
        expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, 8}) == 0);
        expect(invoke(kernel, group, 1, {static_cast<uptr>(fd), payload_pointer, 8}) == -32);
        expect(name_call(kernel, group, 52, f, 16).result == -107);
        // A connect observes the closed attempt: its error was already
        // reported, so ECONNABORTED (sock_error), and it disconnects.
        address(link.peer_ip, 7100);
        expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -103);
    }
    // Disconnected (tcp_disconnect): unconnected again, so writable and hung
    // up, reads ENOTCONN and sends EPIPE. An explicit binding stays; the one
    // connect chose is dropped.
    expect(poll_now(kernel, group, f, both) == (OK_POLLOUT | OK_POLLHUP));
    expect(invoke(kernel, group, 0, {static_cast<uptr>(fd), payload_pointer, 8}) == -107);
    expect(invoke(kernel, group, 1, {static_cast<uptr>(fd), payload_pointer, 8}) == -32);
    expect(name_call(kernel, group, 52, f, 16).result == -107);
    const auto name = name_call(kernel, group, 51, f, 16);
    expect(name.result == 0 && name.record[2] == static_cast<u8>(port >> 8) && name.record[3] == static_cast<u8>(port));
    expect(std::all_of(name.record.begin() + 4, name.record.begin() + 8, [&](u8 byte) { return port || byte == 0; }));
    // SO_TYPE; a short capacity copies a prefix and reports it; negative is EINVAL.
    auto type = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_TYPE);
    expect(type.result == 0 && type.length == 4 && type.value == OK_SOCK_STREAM);
    type = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_TYPE, 1);
    expect(
        type.result == 0 && type.length == 1 && (type.value & 0xff) == OK_SOCK_STREAM && (type.value >> 8) == 0xa5a5a5
    );
    expect(option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_TYPE, -1).result == -22);
    // The next connect starts a new attempt from the same stream.
    address(link.peer_ip, 7100);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -115);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -114);
    CHECK(kernel.poll_network());
    extension.head = extension.count = 0;
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}

// A connected UDP socket whose peer refused a datagram: the next sendto
// reports ECONNREFUSED once (both personalities), and SO_ERROR takes it too.
void udp_refusal(Kernel& kernel, bool linux)
{
    const auto group = create(kernel, linux);
    // Nonblocking: a blocking Linux UDP send needs its captured continuation.
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_DGRAM | OK_SOCK_NONBLOCK, 0});
    expect(fd >= 3);
    const auto* process = kernel.scheduler().find(group.pid);
    CHECK(process);
    const auto* description =
        kernel.scheduler().open_description(process->fd_table().entry(static_cast<i32>(fd))->description);
    CHECK(description && description->native_udp_handle);
    const u32 udp = description->native_udp_handle;
    CHECK(kernel.native_udp().connect(udp, link.peer_ip, 7200));
    const auto binding = kernel.native_udp().binding(udp);
    CHECK(binding);
    const net::wire::IcmpErrorClass refused{net::wire::IcmpErrorKind::refused, true, 0};
    const auto refuse = [&]
    {
        auto taken =
            kernel.native_udp().icmp_error(binding.value().address, binding.value().port, link.peer_ip, 7200, refused);
        expect(taken && taken.value());
    };
    const std::array<std::byte, 3> bytes{std::byte{'u'}, std::byte{'d'}, std::byte{'p'}};
    std::copy(bytes.begin(), bytes.end(), mock::memory.begin() + 128);
    const auto send = [&]
    {
        address(link.peer_ip, 7200);
        return invoke(
            kernel,
            group,
            44,
            {static_cast<uptr>(fd), payload_pointer, bytes.size(), 0, address_pointer, 16}
        );
    };
    refuse();
    expect(send() == -111);
    expect(send() == 3);
    extension.head = extension.count = 0;
    const auto f = static_cast<i32>(fd);
    refuse();
    expect(option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR, -1).result == -22);
    auto taken = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR);
    expect(taken.result == 0 && taken.length == 4 && taken.value == 111);
    taken = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_ERROR);
    expect(taken.result == 0 && taken.value == 0);
    const auto type = option_call(kernel, group, f, OK_SOL_SOCKET, OK_SO_TYPE);
    expect(type.result == 0 && type.length == 4 && type.value == OK_SOCK_DGRAM);

    // The fixed queue and datagram sizes; UDP stores no options.
    struct Read
    {
        u32 option, value;
    };

    for (const auto& [option, value] :
         {Read{OK_SO_SNDBUF, 1472},
          Read{OK_SO_RCVBUF, net::NativeUdpService::burst_capacity * net::NativeUdpService::datagram_capacity},
          Read{OK_SO_PROTOCOL, 17},
          Read{OK_SO_DOMAIN, 2},
          Read{OK_SO_ACCEPTCONN, 0},
          Read{OK_SO_REUSEADDR, 0},
          Read{OK_SO_KEEPALIVE, 0}})
    {
        const auto got = option_call(kernel, group, f, OK_SOL_SOCKET, option);
        expect(got.result == 0 && got.length == 4 && got.value == value);
    }
    // SOL_IP and SOL_UDP read the length, then ENOPROTOOPT; another level is
    // EOPNOTSUPP (do_ip_getsockopt), TCP's included.
    expect(option_call(kernel, group, f, 0, 1).result == -92);
    expect(option_call(kernel, group, f, 17, 1).result == -92);
    expect(option_call(kernel, group, f, 17, 1, -1).result == -22);
    expect(option_call(kernel, group, f, OK_SOL_SOCKET, 1234).result == -92);
    expect(option_call(kernel, group, f, 6, 1).result == -95);
    expect(option_call(kernel, group, f, 41, 1).result == -95);
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}

// connect on an unbound stream binds it first (inet_autobind): the source
// address the interface selects and a port of the ephemeral range.
void autobind_connect(Kernel& kernel, bool linux)
{
    const auto group = create(kernel, linux);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    const auto f = static_cast<i32>(fd);
    auto name = name_call(kernel, group, 51, f, 16);
    expect(name.result == 0 && name.record[2] == 0 && name.record[3] == 0);
    address(link.peer_ip, 7400);
    expect(invoke(kernel, group, 42, {static_cast<uptr>(fd), address_pointer, 16}) == -115);
    name = name_call(kernel, group, 51, f, 16);
    const u16 port = static_cast<u16>((name.record[2] << 8) | name.record[3]);
    expect(name.result == 0 && name.length == 16 && port >= 49152);
    expect(std::equal(link.local_ip.begin(), link.local_ip.end(), name.record.begin() + 4));
    // A second unbound stream takes another port.
    const auto other = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(other >= 3);
    address(link.peer_ip, 7400); // name_call wrote its record over the address.
    expect(invoke(kernel, group, 42, {static_cast<uptr>(other), address_pointer, 16}) == -115);
    const auto second = name_call(kernel, group, 51, static_cast<i32>(other), 16);
    expect(second.result == 0 && static_cast<u16>((second.record[2] << 8) | second.record[3]) != port);
    CHECK(kernel.poll_network());
    extension.head = extension.count = 0;
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    expect(invoke(kernel, group, 3, {static_cast<uptr>(other)}) == 0);
    retire(kernel, group);
}

// setsockopt(fd, level, option, &value, length) with an int at the address.
i64 set_option(Kernel& kernel, Group group, i32 fd, u32 level, u32 option, i32 value, i32 length = 4)
{
    std::memcpy(mock::memory.data() + 768, &value, sizeof(value));
    return invoke(
        kernel,
        group,
        54,
        {static_cast<uptr>(fd), level, option, address_pointer, static_cast<uptr>(static_cast<u32>(length))}
    );
}

// The options a TCP socket reads and, through the Linux personality, sets.
void socket_options(Kernel& kernel, bool linux, u16 port)
{
    const auto group = create(kernel, linux);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    const auto f = static_cast<i32>(fd);
    const auto read = [&](u32 level, u32 option)
    {
        const auto got = option_call(kernel, group, f, level, option);
        expect(got.result == 0 && got.length == 4);
        return got.value;
    };
    expect(read(OK_SOL_SOCKET, OK_SO_SNDBUF) == 16384 && read(OK_SOL_SOCKET, OK_SO_RCVBUF) == 16384);
    expect(read(OK_SOL_SOCKET, OK_SO_PROTOCOL) == 6 && read(OK_SOL_SOCKET, OK_SO_DOMAIN) == 2);
    expect(read(OK_SOL_SOCKET, OK_SO_ACCEPTCONN) == 0 && read(OK_SOL_SOCKET, OK_SO_REUSEADDR) == 0);
    expect(read(OK_SOL_SOCKET, OK_SO_KEEPALIVE) == 0 && read(OK_IPPROTO_TCP, OK_TCP_NODELAY) == 0);
    // A known level's unknown option is ENOPROTOOPT after the length; a level
    // IPv4 TCP does not know is EOPNOTSUPP without reading it.
    expect(option_call(kernel, group, f, OK_SOL_SOCKET, 1234).result == -92);
    expect(option_call(kernel, group, f, OK_SOL_SOCKET, 1234, -1).result == -22);
    expect(option_call(kernel, group, f, OK_IPPROTO_TCP, 99).result == -92);
    expect(option_call(kernel, group, f, 0, 1).result == -92);
    expect(option_call(kernel, group, f, 41, 1).result == -95);
    expect(option_call(kernel, group, f, 17, 1).result == -95);
    expect(invoke(kernel, group, 55, {static_cast<uptr>(fd), OK_IPPROTO_TCP, 99, address_pointer, 0}) == -14);
    expect(invoke(kernel, group, 55, {static_cast<uptr>(fd), 41, 1, address_pointer, 0}) == -95);
    if (!linux)
    {
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_REUSEADDR, 1) == -38);
    }
    else
    {
        expect(read(OK_SOL_SOCKET, 10) == 0);
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, 10, 1, 3) == -22);
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, 10, 1) == 0 && read(OK_SOL_SOCKET, 10) == 1);
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, 10, 0) == 0 && read(OK_SOL_SOCKET, 10) == 0);
        expect(read(6, 4) == 7200 && read(6, 5) == 75 && read(6, 6) == 9);
        expect(set_option(kernel, group, f, 6, 6, 128) == -22 && set_option(kernel, group, f, 6, 4, 0) == -22);
        for (u32 option : {3u, 4u, 5u, 6u, 12u, 18u})
        {
            const u32 value = option == 18 ? 1200 : 1;
            expect(set_option(kernel, group, f, 6, option, value) == 0 && read(6, option) == value);
        }
        expect(set_option(kernel, group, f, 6, 18, -1) == -22 && read(6, 18) == 1200);
        expect(set_option(kernel, group, f, 6, 11, 1) == -92);
        const auto info = option_call(kernel, group, f, 6, 11, 256);
        expect(info.result == 0 && info.length == 104 && (info.value & 255) == 7);
        expect(option_call(kernel, group, f, 6, 11, 1).length == 1);
        // Flags are booleans. Buffer sizes are in whole pages.
        expect(
            set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_REUSEADDR, 1) == 0
            && read(OK_SOL_SOCKET, OK_SO_REUSEADDR) == 1
        );
        expect(
            set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_KEEPALIVE, 7) == 0
            && read(OK_SOL_SOCKET, OK_SO_KEEPALIVE) == 1
        );
        expect(
            set_option(kernel, group, f, OK_IPPROTO_TCP, OK_TCP_NODELAY, 1) == 0
            && read(OK_IPPROTO_TCP, OK_TCP_NODELAY) == 1
        );
        expect(
            set_option(kernel, group, f, OK_IPPROTO_TCP, OK_TCP_NODELAY, 0) == 0
            && read(OK_IPPROTO_TCP, OK_TCP_NODELAY) == 0
        );
        expect(
            set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_SNDBUF, 65536) == 0
            && read(OK_SOL_SOCKET, OK_SO_SNDBUF) == 65536
        );
        expect(
            set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_RCVBUF, 65537) == 0
            && read(OK_SOL_SOCKET, OK_SO_RCVBUF) == 69632
        );
        const auto options = kernel.native_tcp().snapshot(stream(kernel, group, f)).value().options;
        expect(options.reuse_address && options.keep_alive && !options.no_delay);
        // Read-only and unknown names are ENOPROTOOPT once an int was copied.
        for (u32 option : {OK_SO_TYPE, OK_SO_ERROR, OK_SO_ACCEPTCONN, OK_SO_PROTOCOL, OK_SO_DOMAIN, 1234u})
        {
            expect(set_option(kernel, group, f, OK_SOL_SOCKET, option, 1) == -92);
        }
        expect(set_option(kernel, group, f, OK_IPPROTO_TCP, 99, 1) == -92);
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, OK_SO_REUSEADDR, 0, 3) == -22);
        expect(set_option(kernel, group, f, OK_SOL_SOCKET, 1234, 0, -1) == -22);
        expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), OK_SOL_SOCKET, OK_SO_REUSEADDR, 0, 4}) == -14);
        expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), OK_SOL_SOCKET, 1234, 0, 4}) == -14);
        // Other levels are ENOPROTOOPT without reading (ip_setsockopt).
        expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), 0, 1, 0, 0}) == -92);
        expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), 41, 1, 0, 0}) == -92);
        expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), 17, 1, 0, 0}) == -92);
        expect(read(OK_SOL_SOCKET, OK_SO_REUSEADDR) == 1 && read(OK_SOL_SOCKET, OK_SO_KEEPALIVE) == 1);
    }
    address(link.local_ip, port);
    expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    expect(invoke(kernel, group, 50, {static_cast<uptr>(fd), 2}) == 0);
    expect(read(OK_SOL_SOCKET, OK_SO_ACCEPTCONN) == 1);
    if (linux)
    {
        expect((read(6, 11) & 255) == 10);
    }
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}

// The UDP paths a DHCP client takes through the configured runtime: UDP
// setsockopt (SO_BROADCAST, SO_REUSEADDR, SO_BINDTODEVICE), privileged ports
// for euid 0 only, broadcast with SO_BROADCAST (EACCES without), a blocking
// send, and the interface ioctls that apply a lease. The interface is the
// static link's 192.0.2.2/24 via 192.0.2.1 and is restored at the end.
constexpr uptr ifreq_pointer = hw::user_begin + 1200, value_pointer = hw::user_begin + 1300;

i64 interface_ioctl(Kernel& kernel, Group group, i32 fd, u32 request, net::wire::Ipv4 address = {}, u16 flags = 0)
{
    std::array<u8, 40> ifreq{};
    std::memcpy(ifreq.data(), "eth0", 4);
    if (request == 0x8914)
    {
        std::memcpy(ifreq.data() + 16, &flags, 2);
    }
    else
    {
        const u16 family = 2;
        std::memcpy(ifreq.data() + 16, &family, 2);
        std::copy(address.begin(), address.end(), ifreq.begin() + 20);
    }
    std::memcpy(mock::memory.data() + 1200, ifreq.data(), ifreq.size());
    return invoke(kernel, group, 16, {static_cast<uptr>(fd), request, ifreq_pointer});
}

net::wire::Ipv4 ifreq_address()
{
    net::wire::Ipv4 out{};
    std::memcpy(out.data(), mock::memory.data() + 1200 + 20, 4);
    return out;
}

i64 default_route(Kernel& kernel, Group group, i32 fd, bool add, net::wire::Ipv4 gateway)
{
    std::array<u8, 120> rt{};        // x86_64 struct rtentry
    const u16 family = 2, flags = 3; // RTF_UP | RTF_GATEWAY
    std::memcpy(rt.data() + 8, &family, 2);
    std::memcpy(rt.data() + 24, &family, 2);
    std::memcpy(rt.data() + 40, &family, 2);
    std::copy(gateway.begin(), gateway.end(), rt.begin() + 28);
    std::memcpy(rt.data() + 56, &flags, 2);
    std::memcpy(mock::memory.data() + 1200, rt.data(), rt.size());
    return invoke(kernel, group, 16, {static_cast<uptr>(fd), add ? 0x890bU : 0x890cU, ifreq_pointer});
}

struct Frame
{
    net::wire::Mac destination{};
    net::wire::Ipv4 source{}, target{};
    u16 port{};
};

Frame last_frame()
{
    expect(extension.count != 0);
    const usize slot = (extension.head + extension.count - 1) % extension.outgoing.size();
    auto eth = net::wire::ethernet({extension.outgoing[slot].data(), extension.lengths[slot]});
    CHECK(eth);
    auto ip = net::wire::ipv4(eth.value().payload);
    CHECK(ip);
    auto udp = net::wire::udp(ip.value());
    CHECK(udp);
    extension.head = extension.count = 0;
    return {eth.value().destination, ip.value().source, ip.value().destination, udp.value().destination_port};
}

void udp_configuration(Kernel& kernel)
{
    const auto group = create(kernel, true);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_DGRAM | OK_SOCK_NONBLOCK, 0});
    expect(fd >= 3);
    const auto f = static_cast<i32>(fd);
    auto* process = kernel.scheduler().find(group.pid);
    CHECK(process);
    const auto root = process->credentials();
    const auto setopt = [&](u32 level, u32 option, i32 value, i32 length = 4)
    { return set_option(kernel, group, f, level, option, value, length); };
    const auto getopt = [&](u32 level, u32 option)
    {
        const auto got = option_call(kernel, group, f, level, option);
        expect(got.result == 0);
        return got.value;
    };
    // UDP setsockopt: the length first, then the level, then the int.
    expect(setopt(OK_SOL_SOCKET, 6, 1, -1) == -22 && setopt(OK_SOL_SOCKET, 6, 1, 3) == -22);
    expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), OK_SOL_SOCKET, 6, 0, 4}) == -14);
    expect(invoke(kernel, group, 54, {static_cast<uptr>(fd), 0, 1, 0, 0}) == -92); // SOL_IP: no read
    expect(setopt(17, 1, 1, 3) == -22 && setopt(17, 1, 1) == -92);                 // SOL_UDP reads the int
    for (u32 option : {OK_SO_TYPE, OK_SO_ERROR, OK_SO_PROTOCOL, OK_SO_DOMAIN, OK_SO_ACCEPTCONN, 1234u})
    {
        expect(setopt(OK_SOL_SOCKET, option, 1) == -92);
    }
    expect(getopt(OK_SOL_SOCKET, 6) == 0);
    expect(setopt(OK_SOL_SOCKET, OK_SO_REUSEADDR, 1) == 0 && getopt(OK_SOL_SOCKET, OK_SO_REUSEADDR) == 1);
    expect(setopt(OK_SOL_SOCKET, OK_SO_KEEPALIVE, 9) == 0 && getopt(OK_SOL_SOCKET, OK_SO_KEEPALIVE) == 1);
    expect(setopt(OK_SOL_SOCKET, OK_SO_SNDBUF, 65536) == 0 && getopt(OK_SOL_SOCKET, OK_SO_SNDBUF) == 1472);
    // SO_BINDTODEVICE: the interface's name binds, "" unbinds, another is ENODEV.
    const auto device = [&](const char* name, i32 length)
    {
        std::memset(mock::memory.data() + 768, 0, 16);
        std::memcpy(mock::memory.data() + 768, name, std::strlen(name));
        return invoke(
            kernel,
            group,
            54,
            {static_cast<uptr>(fd), OK_SOL_SOCKET, 25, address_pointer, static_cast<uptr>(static_cast<u32>(length))}
        );
    };
    expect(device("wlan0", 6) == -19 && device("eth0", 5) == 0);
    {
        const auto got = option_call(kernel, group, f, OK_SOL_SOCKET, 25, 15);
        expect(got.result == -22);
        const auto named = option_call(kernel, group, f, OK_SOL_SOCKET, 25, 16);
        expect(named.result == 0 && named.length == 5 && std::memcmp(mock::memory.data() + 768, "eth0", 5) == 0);
    }
    process->set_credentials({.uid = 1000, .gid = 1000, .euid = 1000, .egid = 1000});
    expect(device("eth0", 5) == -1); // rebinding needs privilege
    process->set_credentials(root);
    expect(device("", 0) == 0 && option_call(kernel, group, f, OK_SOL_SOCKET, 25, 0).length == 0);
    // Port 68: EACCES for an unprivileged caller, bound for euid 0.
    process->set_credentials({.uid = 1000, .gid = 1000, .euid = 1000, .egid = 1000});
    address({}, 68);
    expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == -13);
    process->set_credentials(root);
    address({}, 68);
    expect(invoke(kernel, group, 49, {static_cast<uptr>(fd), address_pointer, 16}) == 0);
    // Broadcast needs SO_BROADCAST; it leaves on the Ethernet broadcast address.
    const std::array<std::byte, 4> bytes{std::byte{'d'}, std::byte{'h'}, std::byte{'c'}, std::byte{'p'}};
    std::copy(bytes.begin(), bytes.end(), mock::memory.begin() + 128);
    const auto send = [&](net::wire::Ipv4 to)
    {
        address(to, 67);
        return invoke(
            kernel,
            group,
            44,
            {static_cast<uptr>(fd), payload_pointer, bytes.size(), 0, address_pointer, 16}
        );
    };
    extension.head = extension.count = 0;
    expect(send({255, 255, 255, 255}) == -13 && send({192, 0, 2, 255}) == -13 && !extension.count);
    expect(setopt(OK_SOL_SOCKET, 6, 1) == 0 && getopt(OK_SOL_SOCKET, 6) == 1);
    expect(send({255, 255, 255, 255}) == 4);
    auto frame = last_frame();
    expect(frame.destination == net::wire::broadcast_mac && frame.source == link.local_ip && frame.port == 67);
    expect(send({192, 0, 2, 255}) == 4 && last_frame().destination == net::wire::broadcast_mac);
    // The interface ioctls (Linux personality only).
    expect(interface_ioctl(kernel, group, f, 0x8915) == 0 && ifreq_address() == link.local_ip);
    expect(interface_ioctl(kernel, group, 0, 0x8915) == -25); // not a socket: the terminal path
    process->set_credentials({.uid = 1000, .gid = 1000, .euid = 1000, .egid = 1000});
    expect(interface_ioctl(kernel, group, f, 0x8916, {192, 0, 2, 50}) == -1);
    process->set_credentials(root);
    // Release: without an address a broadcast leaves from 0.0.0.0, and a
    // broadcast datagram to port 68 reaches the wildcard socket.
    expect(interface_ioctl(kernel, group, f, 0x8916, {}) == 0 && interface_ioctl(kernel, group, f, 0x8915) == -99);
    expect(send({255, 255, 255, 255}) == 4);
    frame = last_frame();
    expect(frame.source == net::wire::Ipv4{} && frame.target == net::wire::Ipv4{255, 255, 255, 255});
    address(link.peer_ip, 67);
    expect(invoke(kernel, group, 44, {static_cast<uptr>(fd), payload_pointer, 4, 0, address_pointer, 16}) == -101);
    {
        auto& incoming =
            extension.incoming[(extension.incoming_head + extension.incoming_count) % extension.incoming.size()];
        auto built = net::wire::build_udp(
            std::span{incoming}.subspan(14),
            link.peer_ip,
            net::wire::Ipv4{255, 255, 255, 255},
            67,
            68,
            1,
            64,
            bytes
        );
        CHECK(
            built
            && net::wire::build_ethernet(
                incoming,
                net::wire::broadcast_mac,
                link.peer_mac,
                net::wire::ethertype_ipv4,
                built.value()
            )
        );
        extension.incoming_lengths[(extension.incoming_head + extension.incoming_count) % extension.incoming.size()] =
            60;
        ++extension.incoming_count;
        CHECK(kernel.poll_network());
        extension.head = extension.count = 0;
        std::memset(mock::memory.data() + 256, 0, 8);
        expect(invoke(kernel, group, 45, {static_cast<uptr>(fd), hw::user_begin + 256, 8, 0, 0, 0}) == 4);
        expect(std::memcmp(mock::memory.data() + 256, "dhcp", 4) == 0);
    }
    // The lease: address (classful /24 here), netmask, default route.
    expect(interface_ioctl(kernel, group, f, 0x8916, {192, 0, 2, 50}) == 0);
    expect(interface_ioctl(kernel, group, f, 0x891c, {255, 255, 255, 0}) == 0);
    expect(
        default_route(kernel, group, f, true, link.peer_ip) == 0
        && default_route(kernel, group, f, true, link.peer_ip) == -17
    );
    expect(interface_ioctl(kernel, group, f, 0x8915) == 0 && ifreq_address() == net::wire::Ipv4{192, 0, 2, 50});
    // A blocking send leaves at once from the lease.
    expect(interface_ioctl(kernel, group, f, 0x8913) == 0);
    const auto* slot = process->fd_table().entry(f);
    auto* open = kernel.scheduler().open_description(slot->description);
    CHECK(open);
    open->flags &= ~posix::o_NONBLOCK;
    address({198, 51, 100, 7}, 9);
    expect(invoke(kernel, group, 44, {static_cast<uptr>(fd), payload_pointer, 4, 0, address_pointer, 16}) == 4);
    frame = last_frame();
    expect(frame.source == net::wire::Ipv4{192, 0, 2, 50} && frame.destination == link.peer_mac);
    // Down and up, then the static configuration again for the later checks.
    expect(interface_ioctl(kernel, group, f, 0x8914, {}, 0) == 0 && !kernel.network_interface().up());
    expect(send({255, 255, 255, 255}) == -101);
    expect(interface_ioctl(kernel, group, f, 0x8914, {}, 1) == 0 && kernel.network_interface().up());
    expect(default_route(kernel, group, f, false, link.peer_ip) == -3);
    expect(
        interface_ioctl(kernel, group, f, 0x8916, link.local_ip) == 0
        && default_route(kernel, group, f, true, link.peer_ip) == 0
    );
    expect(
        kernel.network_interface().routes4().size() == 2
        && kernel.network_interface().routable(net::wire::Ipv4{198, 51, 100, 7})
    );
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}

void capture_trap(Kernel& kernel, Group group)
{
    auto& process = *kernel.scheduler().find(group.pid);
    auto& thread = process.leader();
    const auto view = native::entry_stacks.activate_entry(thread.entry_stack, {group.pid, group.pid}, 0);
    CHECK(view);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    CHECK(
        native::shared_capture.enter(
            native::syscall_origins,
            native::vfs_continuations,
            process,
            thread,
            view.value(),
            kernel.scheduler()
        )
    );
    CHECK(native::entry_stacks.deactivate_entry(thread.entry_stack, {group.pid, group.pid}, 0));
}

void native_stream_accounting(Kernel& kernel)
{
    const auto group = create(kernel, false);
    auto socket = kernel.native_tcp_operations().open(group.pid);
    CHECK(socket);
    const auto& named = smp::free_cpus[smp::current_cpu()].named;
    for (auto number : {OK_SYS_READ, OK_SYS_WRITE})
    {
        const auto name = number == OK_SYS_READ ? smp::FreeSyscall::read : smp::FreeSyscall::write;
        const auto& counter = named[static_cast<usize>(name)];
        const auto before = counter.load();
        static_cast<void>(invoke(kernel, group, number, {static_cast<uptr>(socket.value()), payload_pointer, 0}));
        expect(counter.load() == before + 1);
    }
    retire(kernel, group);
}

void deferred_socket(Kernel& kernel)
{
    enum class Change
    {
        replacement,
        none,
        frame,
        wait,
        space,
        epoch
    };
    enum class Provider
    {
        tcp,
        linux_tcp,
        linux_udp
    };
    for (auto provider : {Provider::tcp, Provider::linux_tcp, Provider::linux_udp})
    {
        const bool udp = provider == Provider::linux_udp;
        for (auto change :
             {Change::replacement, Change::none, Change::frame, Change::wait, Change::space, Change::epoch})
        {
            const auto group = create(kernel, provider != Provider::tcp);
            auto& process = *kernel.scheduler().find(group.pid);
            auto& thread = process.leader();
            const auto socket = [&]
            {
                if (!udp)
                {
                    return kernel.native_tcp_operations().open(group.pid);
                }
                auto handle = kernel.native_udp().open();
                CHECK(handle);
                return kernel.posix().install_native_udp(handle.value());
            }();
            CHECK(socket);
            auto& frame = thread.native_frame;
            frame = {};
            frame.pc = hw::user_begin + 256;
            frame.sp = hw::user_begin + 4096;
            frame.registers[14] = group.linux ? 51 : OK_SYS_GETSOCKNAME;
            frame.registers[9] = socket.value();
            frame.registers[10] = address_pointer;
            frame.registers[11] = name_length_pointer;
            std::memset(mock::memory.data() + 768, 0xa5, 16);
            const u32 capacity = 16;
            std::memcpy(mock::memory.data() + 1000, &capacity, sizeof(capacity));
            capture_trap(kernel, group);
            CHECK(
                udp ? native::syscall_origins.has_linux_udp_immediate(thread)
                    : native::syscall_origins.has_tcp_immediate(thread)
            );
            const auto dispatch = thread.dispatch_count;
            thread.syscall_pending = thread.syscall_deferred = true;
            if (change == Change::replacement)
            {
                auto local = kernel.posix().unix_socket();
                CHECK(local && kernel.posix().duplicate_to(local.value(), socket.value()));
                CHECK(native::unix_path_fd(kernel.scheduler(), process, socket.value()));
            }
            else if (change == Change::frame)
            {
                ++frame.registers[10];
            }
            else if (change == Change::wait)
            {
                CHECK(thread.wait_registration.arm(group.pid, thread.tid) && thread.wait_registration.cancel());
            }
            else if (change == Change::space)
            {
                ++process.resources().native_space.generation;
            }
            else if (change == Change::epoch)
            {
                CHECK(native::entry_stacks.activate_entry(thread.entry_stack, {group.pid, group.pid}, 0));
                CHECK(native::entry_stacks.deactivate_entry(thread.entry_stack, {group.pid, group.pid}, 0));
            }
            mock::entry_trap = {hw::TrapKind::timer};
            expect(native::step(kernel));
            expect(thread.dispatch_count > dispatch && native::started && native::runtime_status().ok());
            expect(!thread.syscall_pending && !thread.syscall_deferred);
            const i64 expected = change == Change::none ? 0 : change == Change::replacement ? -88 : -9;
            expect(static_cast<i64>(frame.registers[14]) == expected);
            expect(mock::memory[768] == (expected ? std::byte{0xa5} : std::byte{2}));
            expect(!native::syscall_origins.thread_ownership(thread).live);
            retire(kernel, group);
        }
    }
}

// Freeze after actual trap capture, replace the slot, then run locked dispatch.
void replaced_pipe(Kernel& kernel)
{
    const auto group = create(kernel, true);
    auto& process = *kernel.scheduler().find(group.pid);
    auto& thread = process.leader();
    auto pipe = kernel.posix().pipe(0);
    auto stream = kernel.native_tcp_operations().open(group.pid);
    CHECK(pipe && stream);
    const auto fd = pipe.value()[0];
    auto& frame = thread.native_frame;
    frame = {};
    frame.pc = hw::user_begin + 256;
    frame.sp = hw::user_begin + 4096;
    frame.registers[14] = 0; // Linux x86_64 read
    frame.registers[9] = fd;
    frame.registers[10] = payload_pointer;
    frame.registers[11] = 1;
    capture_trap(kernel, group);
    CHECK(!native::syscall_origins.has_tcp_immediate(thread));
    CHECK(kernel.posix().duplicate_to(stream.value(), fd));
    CHECK(native::tcp_immediate_frame(kernel, process, thread));
    thread.syscall_pending = thread.syscall_deferred = true;
    mock::entry_trap = {hw::TrapKind::timer};
    expect(native::step(kernel));
    expect(native::started && native::runtime_status().ok() && !thread.syscall_pending);
    expect(static_cast<i64>(frame.registers[14]) == -9);
    retire(kernel, group);
}

void transfer_races(Kernel& kernel)
{
    enum class Change
    {
        shutdown_signal,
        reinstall,
        frame,
        epoch
    };
    static Change change;
    static net::TcpStreamHandle handle;
    auto& ops = kernel.native_tcp_operations();
    auto& service = kernel.native_tcp();
    auto& table = service.endpoints();
    auto iss = [](net::tcp::Endpoint, net::tcp::Endpoint) { return Result<u32>{77}; };
    u16 port = 58500;
    for (auto variant : {Change::shutdown_signal, Change::reinstall, Change::frame, Change::epoch})
    {
        change = variant;
        const auto group = create(kernel, true);
        const auto pid = group.pid;
        auto& process = *kernel.scheduler().find(pid);
        auto& thread = process.leader();
        const net::tcp::Endpoint address{{127, 0, 0, 1}, port++};
        const auto listener = ops.open(pid).value();
        const auto fd = ops.open(pid).value();
        CHECK(ops.bind(pid, listener, address) && ops.listen(pid, listener, 1));
        CHECK(ops.bind(pid, fd, {address.address, port++}));
        CHECK(ops.connect(pid, fd, address, 123, service.now()) && table.loopback(service.now(), iss));
        const auto peer = ops.accept(pid, listener).value();
        const auto receiver = *service.snapshot(stream(kernel, group, peer)).value().endpoint;
        handle = stream(kernel, group, fd);
        const auto description = process.fd_table().entry(fd)->description;
        auto& frame = thread.native_frame;
        frame = {};
        frame.pc = hw::user_begin + 256;
        frame.sp = hw::user_begin + 4096;
        frame.registers[14] = 1;
        frame.registers[9] = fd;
        frame.registers[10] = payload_pointer;
        frame.registers[11] = 1;
        capture_trap(kernel, group);
        thread.syscall_pending = true;
        mock::after_usercopy = []
        {
            mock::after_usercopy = nullptr;
            auto& k = *native::runtime_kernel;
            auto& scheduler = k.scheduler();
            auto& current = *scheduler.current_thread();
            auto& owner = *scheduler.find(current.owner);
            const auto number = static_cast<i32>(current.native_frame.registers[9]);
            switch (change)
            {
                case Change::shutdown_signal:
                    expect(k.native_tcp().shutdown_write(handle).code() == StatusCode::busy);
                    expect(
                        native::private_generate_signal(k, owner, {{13, -6, 1, 0}, current.tid, true})
                        == native::JobSignalOutcome::accepted
                    );
                    break;
                case Change::reinstall:
                {
                    const auto id = owner.fd_table().entry(number)->description;
                    CHECK(scheduler.close_descriptor(owner.resources(), number));
                    CHECK(scheduler.install_descriptor(owner.resources(), number, id, false));
                    break;
                }
                case Change::frame:
                    current.native_frame.fp_state.back() ^= 1;
                    break;
                case Change::epoch:
                    CHECK(native::entry_stacks.activate_entry(current.entry_stack, {current.owner, current.tid}, 0));
                    CHECK(native::entry_stacks.deactivate_entry(current.entry_stack, {current.owner, current.tid}, 0));
                    break;
            }
        };
        {
            const native::SignalHold signals;
            const auto result = native::tcp_immediate_runtime.dispatch(kernel, process, thread);
            const bool completed = change == Change::shutdown_signal;
            expect(!mock::after_usercopy && bool(result) == completed && thread.syscall_pending != completed);
            expect(!native::syscall_origins.thread_ownership(thread).live);
            expect(table.state(receiver).value().transport.receive_buffered == (completed ? 1u : 0u));
            expect(kernel.scheduler().open_description(description)->references == 1);
            if (completed)
            {
                expect(native::private_signal_pending(kernel, process, thread).pending_mask().contains(13));
                CHECK(service.shutdown_write(handle));
            }
        }
        thread.syscall_pending = false;
        retire(kernel, group);
        CHECK(table.loopback(service.now(), iss));
    }
}

void original_guard_closes(Kernel& kernel)
{
    const auto group = create(kernel, false);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6});
    expect(fd >= 3);
    const auto duplicate = invoke(kernel, group, 32, {static_cast<uptr>(fd)});
    expect(duplicate >= 3);
    auto* process = kernel.scheduler().find(group.pid);
    CHECK(process);
    const auto description = process->fd_table().entry(static_cast<i32>(fd))->description;
    const auto handle = stream(kernel, group, static_cast<i32>(fd));
    Status cleanup{};
    native::TcpOriginalDescription original{kernel.scheduler(), kernel.native_tcp(), cleanup};
    auto selected = original.acquire(*process, static_cast<i32>(fd));
    CHECK(selected);
    expect(selected.value() == native::TcpDescriptionKind::retained_tcp && original.live());
    expect(kernel.scheduler().open_description(description)->references == 3);
    CHECK(kernel.scheduler().close_descriptor(process->resources(), static_cast<i32>(duplicate)));
    expect(original.live() && kernel.scheduler().open_description(description)->references == 2);
    CHECK(kernel.scheduler().close_descriptor(process->resources(), static_cast<i32>(fd)));
    expect(!original.live() && kernel.native_tcp().valid(handle));
    // Reinstalling the same held OFD at the original number cannot resurrect
    // the descriptor edge that the scheduler's close notification revoked.
    CHECK(kernel.scheduler().install_descriptor(process->resources(), static_cast<i32>(fd), description, false));
    expect(!original.live() && kernel.scheduler().open_description(description)->references == 2);
    CHECK(original.release());
    CHECK(original.release());
    expect(cleanup.ok() && kernel.native_tcp().valid(handle));
    expect(kernel.scheduler().open_description(description)->references == 1);
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    expect(!kernel.native_tcp().valid(handle) && !kernel.scheduler().open_description(description));
    retire(kernel, group);
}

void small_memory()
{
    constexpr usize pages = 64 * 1024 * 1024 / 4096;
    alignas(4096) static std::array<std::byte, pages * 4096> ram{};
    memory::MemoryManager manager;
    memory::PhysicalMemoryMap map;
    CHECK(map.add(
        {reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable},
        memory::MapSource::synthetic
    ));
    CHECK(map.normalize(4096));
    CHECK(manager.initialize(map, 4096));
    CHECK(manager.initialize_objects());
    auto& slab = manager.objects();
    std::printf(
        "TCP 64 MiB model: managed %zu frames, object allowance %zu pages, reserve %zu frames\n",
        manager.frames().total_frames(),
        slab.page_account().limit(),
        slab.reserve_frames()
    );
    net::NativeTcpStreamService service{net::tcp::TableIdentity{998}};
    auto& table = service.endpoints();
    CHECK(table.attach_storage(slab));
    expect(!slab.accounting().pages);
    const auto connect = [&](u16 port, u32 uid, net::tcp::BufferSizes sizes = {})
    { return table.connect({link.local_ip, port}, {link.peer_ip, 8000}, port, 0, uid, sizes); };
    std::array<net::tcp::Handle, 160> connections{};
    for (usize i = 0; i < connections.size(); ++i)
    {
        auto handle = connect(1000 + i, i < 128 ? 1 : 2);
        CHECK(handle);
        connections[i] = handle.value();
    }
    const auto full = slab.accounting();
    expect(full.large_pages == 1280 && full.pages == 1334);
    for (auto h : connections)
    {
        CHECK(table.release(h, 0));
    }
    const net::tcp::BufferSizes maximum{~u32{0}, ~u32{0}};
    auto first = connect(1000, 1, maximum);
    auto second = connect(1001, 1, maximum);
    CHECK(first && second);
    expect(connect(1002, 1).status().code() == StatusCode::no_memory);
    auto third = connect(1002, 2, maximum);
    CHECK(third);
    expect(connect(1003, 3).status().code() == StatusCode::no_memory);
    const auto peak = slab.accounting();
    expect(peak.large_pages == 1536 && peak.pages == 1538);
    CHECK(table.release(first.value(), 0));
    auto replacement = connect(1003, 1, maximum);
    CHECK(replacement);
    for (auto h : {second.value(), third.value(), replacement.value()})
    {
        CHECK(table.release(h, 0));
    }
    const auto idle = slab.accounting();
    expect(idle.pages == 1 && !idle.large_pages && !idle.classes.back().live_objects);
    std::printf(
        "TCP 64 MiB model: default slots %zu pages, ring limit %zu pages including cores, idle %zu page\n",
        full.pages,
        peak.pages,
        idle.pages
    );
}

void server_capacity(Kernel& kernel)
{
    // Eight ring pages per connection and three control blocks per slab.
    constexpr usize count = 136, pages = count * 8 + (count + 2) / 3;
    // Exhaust the page allowance independently of contiguous-frame fragmentation.
    constexpr usize backing = pages + 64;
    alignas(4096) static std::array<std::byte, backing * 4096> ram{};
    static memory::FrameMetadataStorage<backing> metadata;
    static memory::FrameAllocator frames;
    static memory::SlabAllocator slab;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(slab.initialize(frames, pages, 0));
    auto& service = kernel.native_tcp();
    CHECK(service.endpoints().attach_storage(slab));
    CHECK(kernel.activate_native_tcp());
    CHECK(kernel.shutdown_preflight_producers());
    const auto server = create(kernel, true);
    auto& operations = kernel.native_tcp_operations();
    auto listener = operations.open(server.pid);
    CHECK(listener);
    const net::tcp::Endpoint local{{127, 2, 3, 4}, 8877};
    CHECK(operations.bind(server.pid, listener.value(), local));
    CHECK(operations.listen(server.pid, listener.value(), 64));
    std::array<net::TcpStreamHandle, 48> clients{};
    std::array<i32, 48> children{};
    for (usize i = 0; i < clients.size(); ++i)
    {
        auto opened = service.open();
        CHECK(opened);
        clients[i] = opened.value();
        CHECK(service.bind(clients[i], {{127, 0, 0, 1}, static_cast<u16>(50000 + i)}));
        CHECK(service.connect(clients[i], local, 100 + i, service.now()));
    }
    CHECK(kernel.poll_network());
    expect(service.endpoints().pools().unaccepted < clients.size());
    for (usize pass = 0; pass < 6; ++pass)
    {
        CHECK(kernel.poll_network());
    }
    expect(service.endpoints().pools().unaccepted == clients.size());
    expect(slab.accounting().large_pages == clients.size() * 2 * 8);
    for (auto& fd : children)
    {
        auto accepted = operations.prepare_accept(server.pid, listener.value());
        CHECK(accepted);
        auto result = accepted.value().commit();
        CHECK(result);
        fd = result.value();
    }
    expect(children.back() >= 50 && service.endpoints().pools().unaccepted == 0);
    CHECK(kernel.posix().close(listener.value()));
    for (usize i = 0; i < clients.size(); ++i)
    {
        // Alternate the first close. Some pairs queue both FINs before a pass.
        if (i % 2)
        {
            CHECK(kernel.posix().close(children[i]));
        }
        else
        {
            CHECK(service.close(clients[i]));
        }
        if (i % 3)
        {
            CHECK(kernel.poll_network());
        }
        if (i % 2)
        {
            CHECK(service.close(clients[i]));
        }
        else
        {
            CHECK(kernel.posix().close(children[i]));
        }
    }
    for (usize pass = 0; pass < 8; ++pass)
    {
        CHECK(kernel.poll_network());
    }
    expect(
        service.endpoints().pools().connections == 0 && slab.accounting().pages == 1
        && !slab.accounting().classes.back().live_objects
    );
    retire(kernel, server);

    std::array<net::TcpStreamHandle, 128> owners{};
    for (usize i = 0; i < owners.size(); ++i)
    {
        auto opened = service.open(net::Family::ipv4, 42);
        CHECK(opened);
        owners[i] = opened.value();
        if (i <= 16)
        {
            CHECK(service.bind(owners[i], {{127, 0, 1, 2}, static_cast<u16>(4900 + i)}));
            expect(service.listen(owners[i], 64).ok() == (i < 16));
        }
    }
    expect(!service.open(net::Family::ipv4, 42));
    auto other = service.open(net::Family::ipv4, 43);
    CHECK(other);
    CHECK(service.bind(other.value(), {{127, 0, 1, 2}, 4999}));
    CHECK(service.listen(other.value(), 64));
    CHECK(service.close(other.value()));
    for (auto handle : owners)
    {
        CHECK(service.close(handle));
    }
    expect(!service.active_streams());

    auto& table = service.endpoints();
    auto start = [&](usize i, u32 uid)
    { return table.connect({{127, 0, 0, 1}, static_cast<u16>(51000 + i)}, local, 100 + i, service.now(), uid); };
    // The UID quota leaves room for another user. Once all the object
    // pages are charged, an allocation failure must leave the slot free.
    std::array<net::tcp::Handle, count> pending{};
    for (usize i = 0; i < pending.size(); ++i)
    {
        if (i == 128)
        {
            expect(start(i, 42).status().code() == StatusCode::no_memory);
        }
        auto connection = start(i, i < 128 ? 42 : 43);
        CHECK(connection);
        pending[i] = connection.value();
    }
    const auto group = create(kernel, true);
    const auto uid = kernel.scheduler().find(group.pid)->credentials().euid;
    std::array<net::tcp::Handle, 16> listeners{};
    for (usize i = 0; i < listeners.size(); ++i)
    {
        auto opened = table.listen({{}, static_cast<u16>(6000 + i)}, 1, uid);
        CHECK(opened);
        listeners[i] = opened.value();
    }
    for (bool bound : {false, true})
    {
        const auto fd = static_cast<uptr>(invoke(kernel, group, 41, {2, OK_SOCK_STREAM | OK_SOCK_NONBLOCK, 6}));
        expect(fd >= 3 && fd < 64);
        if (bound)
        {
            address({127, 0, 0, 1}, 0);
            expect(invoke(kernel, group, 49, {fd, address_pointer, 16}) == 0);
        }
        const auto handle = stream(kernel, group, fd);
        const auto original = service.snapshot(handle).value().local;
        auto unchanged = [&]
        {
            const auto state = service.snapshot(handle).value();
            expect(state.local == original && !state.endpoint && !state.automatic);
        };
        expect(invoke(kernel, group, 50, {fd, 1}) == -12);
        unchanged();
        address(local.address.ipv4(), local.port);
        expect(invoke(kernel, group, 42, {fd, address_pointer, 16}) == -12);
        unchanged();
        expect(invoke(kernel, group, 3, {fd}) == 0);
    }
    for (auto listener : listeners)
    {
        CHECK(table.release(listener, service.now()));
    }
    retire(kernel, group);
    expect(slab.accounting().pages == pages && slab.accounting().large_pages == count * 8);
    CHECK(kernel.shutdown_preflight_producers().code() == StatusCode::unsupported);
    expect(start(pending.size(), 43).status().code() == StatusCode::no_memory);
    expect(table.pools().connections == pending.size());
    CHECK(table.release(pending.back(), service.now()));
    auto replacement = start(pending.size(), 43);
    CHECK(replacement);
    pending.back() = replacement.value();
    for (auto connection : pending)
    {
        CHECK(table.release(connection, service.now()));
    }
    expect(
        !table.pools().connections && slab.accounting().pages == 1 && !slab.accounting().classes.back().live_objects
    );
    CHECK(kernel.shutdown_preflight_producers());
}

void udp_shutdown(Kernel& kernel)
{
    const auto group = create(kernel, true);
    auto call = [&](u32 number, std::array<uptr, 6> args) { return invoke(kernel, group, number, args); };
    constexpr u32 rdhup = 0x2000, interest = rdhup | OK_POLLIN | OK_POLLOUT;
    const auto open = [&] { return static_cast<uptr>(call(41, {2, 2})); };
    auto fd = open();
    expect(call(50, {fd, 4}) == -95 && call(43, {fd}) == -95);
    expect(call(288, {fd, 0, 0, OK_SOCK_NONBLOCK}) == -95 && call(288, {fd, 0, 0, 1}) == -22);
    expect(call(48, {fd, 3}) == -22 && poll_now(kernel, group, fd, interest) == OK_POLLOUT);
    expect(call(48, {fd, 2}) == -107);
    expect(poll_now(kernel, group, fd, interest) == (interest | OK_POLLHUP));
    address({}, 15670);
    expect(call(44, {fd, payload_pointer, 1, 0, address_pointer, 16}) == -32);
    expect(call(3, {fd}) == 0);
    for (uptr how : {0, 1, 2})
    {
        fd = open();
        address({127, 0, 0, 1}, 15671);
        expect(call(49, {fd, address_pointer, 16}) == 0);
        expect(call(42, {fd, address_pointer, 16}) == 0);
        const auto ep = static_cast<uptr>(call(291, {}));
        const u32 event[3]{interest | 0x80000000u, 23, 0};
        std::memcpy(mock::memory.data() + 128, event, 12);
        expect(call(233, {ep, 1, fd, payload_pointer}) == 0);
        auto edge = [&](u32 events)
        {
            expect(call(232, {ep, payload_pointer, 1, 0}) == 1);
            u32 actual{};
            std::memcpy(&actual, mock::memory.data() + 128, 4);
            expect(actual == events);
            expect(call(232, {ep, payload_pointer, 1, 0}) == 0);
        };
        edge(OK_POLLOUT);
        if (how == 2)
        {
            expect(call(44, {fd, payload_pointer, 1}) == 1);
        }
        expect(call(48, {fd, how}) == 0);
        const u32 events = how == 1 ? OK_POLLOUT : how == 0 ? interest : interest | OK_POLLHUP;
        expect(poll_now(kernel, group, fd, interest) == events);
        edge(events);
        if (how == 2)
        {
            expect(call(45, {fd, payload_pointer, 1}) == 1);
        }
        expect(call(45, {fd, payload_pointer, 1, 64}) == -11);
        if (how != 1)
        {
            expect(call(45, {fd, payload_pointer, 1}) == 0);
            constexpr auto batch = hw::user_begin + 2048;
            std::fill_n(mock::memory.begin() + 2048, 64, std::byte{});
            expect(call(299, {fd, batch, 1, 64}) == -11);
            expect(call(299, {fd, batch, 1, 0}) == 1);
            if (how == 2)
            {
                expect(call(307, {fd, batch, 1, 0}) == -32);
            }
        }
        expect(call(44, {fd, payload_pointer, 1}) == (how ? -32 : 1));
        if (!how)
        {
            expect(call(45, {fd, payload_pointer, 1}) == 1);
        }
        address({}, 15672);
        expect(call(42, {fd, address_pointer, 16}) == 0);
        if (how)
        {
            expect(call(44, {fd, payload_pointer, 1}) == -32);
        }
        expect(call(3, {ep}) == 0 && call(3, {fd}) == 0);
    }
    fd = open();
    address({}, 15672);
    expect(call(42, {fd, address_pointer, 16}) == 0);
    expect(call(44, {fd, payload_pointer, 1}) == 1 && call(48, {fd, 1}) == 0);
    expect(call(44, {fd, payload_pointer, 1}) == -111 && call(44, {fd, payload_pointer, 1}) == -32);
    expect(call(3, {fd}) == 0);
    fd = open();
    invoke(kernel, group, 45, {fd, payload_pointer, 1}, true);
    const auto owner =
        native::linux_udp_receive_objects.resolve(native::linux_udp_receive_object(group.pid, group.pid));
    CHECK(owner);
    const auto result = kernel.native_udp().shutdown(owner.value()->endpoint, 0);
    CHECK(result && !result.value() && native::notify_udp_receives(kernel));
    auto* thread = kernel.scheduler().find_thread(group.pid, group.pid);
    expect(thread->wait_registration.completion() == sched::WaitCompletion::ready);
    mock::entry_trap = {hw::TrapKind::timer};
    static_cast<void>(native::step(kernel));
    expect(!thread->syscall_pending && thread->native_frame.registers[14] == 0);
    retire(kernel, group);
}

void unspecified_peers(Kernel& kernel)
{
    auto group = create(kernel, true);
    for (uptr family : {2, 10})
    {
        const uptr length = family == 2 ? 16 : 28;
        auto any = [&](u16 port)
        {
            if (family == 2)
            {
                address({}, port);
            }
            else
            {
                address6(10, {}, port);
            }
        };
        for (uptr type : {1, 2})
        {
            const bool udp = type == 2;
            auto open = [&]
            {
                const auto fd = invoke(kernel, group, 41, {family, type, 0});
                expect(fd >= 3);
                return static_cast<uptr>(fd);
            };
            const auto server = open(), client = open();
            const u16 port = 15000 + family + type;
            any(port);
            expect(invoke(kernel, group, 49, {server, address_pointer, length}) == 0);
            if (udp)
            {
                any(0);
                expect(invoke(kernel, group, 44, {client, payload_pointer, 1, 0, address_pointer, length}) == -22);
                expect(invoke(kernel, group, 42, {client, address_pointer, length}) == 0);
                expect(name_call(kernel, group, 52, client, length).result == -107);
                any(port);
                expect(invoke(kernel, group, 44, {client, payload_pointer, 1, 0, address_pointer, length}) == 1);
                expect(invoke(kernel, group, 45, {server, payload_pointer, 1, 64}) == 1);
            }
            else
            {
                expect(invoke(kernel, group, 50, {server, 4}) == 0);
            }
            any(port);
            expect(invoke(kernel, group, 42, {client, address_pointer, length}) == 0);
            const auto receiver = udp ? server : static_cast<uptr>(invoke(kernel, group, 43, {server}));
            expect(receiver >= 3 && receiver < 64);
            for (u32 call : {51, 52})
            {
                auto name = name_call(kernel, group, call, client, length);
                expect(name.result == 0 && name.length == length && name.record[0] == family);
                expect(family == 2 ? name.record[4] == 127 && name.record[7] == 1 : name.record[23] == 1);
            }
            any(port);
            expect(invoke(kernel, group, 44, {client, payload_pointer, 1, 0, address_pointer, length}) == 1);
            expect(invoke(kernel, group, 45, {receiver, payload_pointer, 1, 64}) == 1);
            if (!udp)
            {
                expect(invoke(kernel, group, 3, {receiver}) == 0);
            }
            expect(invoke(kernel, group, 3, {client}) == 0);
            expect(invoke(kernel, group, 3, {server}) == 0);
        }
    }
    retire(kernel, group);
}

void local_sockets(Kernel& kernel, bool separate)
{
    const auto server = create(kernel, true);
    const auto client = separate ? create(kernel, true) : server;
    if (separate)
    {
        server_owner = server;
        client_owner = client;
    }
    const net::wire::Ipv4 alias{127, 19, 2, 4};
    auto open = [&](Group g, uptr type)
    {
        auto result = invoke(kernel, g, 41, {2, type, 0});
        expect(result >= 3);
        return static_cast<uptr>(result);
    };
    auto close = [&](Group g, uptr fd) { expect(invoke(kernel, g, 3, {fd}) == 0); };
    auto park_server = [&](uptr fd)
    {
        ok_pollfd watch{static_cast<i32>(fd), OK_POLLIN, 0};
        std::memcpy(mock::memory.data() + 896, &watch, sizeof(watch));
        invoke(kernel, server, 7, {hw::user_begin + 896, 1, ~uptr{0}}, true);
        expect(poll_wait(server.pid));
    };
    auto resume_server = [&](uptr result = 1, std::source_location where = std::source_location::current())
    {
        auto* thread = kernel.scheduler().find_thread(server.pid, server.pid);
        kernel.scheduler().find_thread(client.pid, client.pid)->native_active = false;
        // Local delivery must wake the channel before the next network pass.
        expect(thread->wait_registration.completion() == sched::WaitCompletion::ready, where);
        mock::entry_trap = {hw::TrapKind::timer};
        for (usize i = 0; i < 4 && thread->syscall_pending; ++i)
        {
            static_cast<void>(native::step(kernel));
        }
        expect(!thread->syscall_pending && !poll_wait(server.pid) && thread->native_frame.registers[14] == result);
        if (result != 1)
        {
            return;
        }
        ok_pollfd watch{};
        std::memcpy(&watch, mock::memory.data() + 896, sizeof(watch));
        expect(watch.revents == OK_POLLIN);
    };
    auto check_epoll = [&](uptr fd, u32 expected)
    {
        const auto ep = static_cast<uptr>(invoke(kernel, client, 291, {0}));
        expect(ep >= 3 && ep < 64);
        const u32 event[3]{OK_POLLOUT, 123, 0};
        std::memcpy(mock::memory.data() + 128, event, 12);
        expect(invoke(kernel, client, 233, {ep, 1, fd, payload_pointer}) == 0);
        expect(invoke(kernel, client, 232, {ep, payload_pointer, 1, 0}) == 1);
        expect((std::to_integer<u8>(mock::memory[128]) & (OK_POLLOUT | OK_POLLERR)) == expected);
        close(client, ep);
    };
    for (bool udp : {false, true})
    {
        auto type = udp ? OK_SOCK_DGRAM : OK_SOCK_STREAM;
        const auto listener = open(server, type);
        address(separate ? net::wire::Ipv4{} : alias, 0);
        expect(invoke(kernel, server, 49, {listener, address_pointer, 16}) == 0);
        auto name = name_call(kernel, server, 51, listener, 16);
        const auto port = static_cast<u16>(name.record[2] * 256 + name.record[3]);
        expect(name.result == 0 && port >= 49152);
        if (!udp)
        {
            expect(invoke(kernel, server, 50, {listener, 4096}) == 0);
            expect(set_option(kernel, server, listener, OK_SOL_SOCKET, OK_SO_SNDBUF, 16384) == 0);
        }
        const bool nonblocking = separate && !udp;
        const auto fd = open(client, type | (nonblocking ? OK_SOCK_NONBLOCK : 0));
        if (separate && !udp)
        {
            expect(set_option(kernel, client, fd, OK_SOL_SOCKET, OK_SO_RCVBUF, 16384) == 0);
            park_server(listener);
        }
        address(alias, port);
        expect(invoke(kernel, client, 42, {fd, address_pointer, 16}) == (nonblocking ? -115 : 0));
        if (nonblocking)
        {
            resume_server();
            check_epoll(fd, OK_POLLOUT);
        }
        expect(poll_now(kernel, client, fd, OK_POLLOUT) == OK_POLLOUT);
        expect(option_call(kernel, client, fd, 1, 4).value == 0);
        auto source = name_call(kernel, client, 51, fd, 16);
        expect(source.result == 0 && source.record[2] >= 192 && source.record[4] == 127 && source.record[7] == 1);
        auto peer = name_call(kernel, client, 52, fd, 16);
        expect(peer.result == 0 && std::equal(alias.begin(), alias.end(), peer.record.begin() + 4));
        const auto child = udp ? listener : static_cast<uptr>(invoke(kernel, server, 43, {listener, 0, 0}));
        expect(child >= 3 && child < 64);
        if (!udp)
        {
            expect(option_call(kernel, server, child, OK_SOL_SOCKET, OK_SO_SNDBUF).value == 16384);
            expect(name_call(kernel, server, 51, child, 16).record == peer.record);
            expect(name_call(kernel, server, 52, child, 16).record == source.record);
        }
        if (separate)
        {
            park_server(child);
        }
        mock::memory[128] = std::byte{77};
        if constexpr (smp::concurrent_locks)
        {
            mock::after_usercopy = []
            {
                mock::after_usercopy = nullptr;
                expect(!net::service_gate.owned_by_current_cpu() && !native::signal_gate.owned_by_current_cpu());
            };
        }
        expect(invoke(kernel, client, 44, {fd, payload_pointer, 1, 0, 0, 0}) == 1);
        expect(!mock::after_usercopy);
        if (separate)
        {
            resume_server();
        }
        expect(poll_now(kernel, server, child, OK_POLLIN) == OK_POLLIN);
        mock::memory[128] = {};
        expect(
            invoke(kernel, server, 45, {child, payload_pointer, 1, 0, 0, 0}) == 1 && mock::memory[128] == std::byte{77}
        );
        if (!udp)
        {
            if (separate)
            {
                constexpr uptr input = hw::user_begin + 4096;
                constexpr usize window = 16384, chunk = 4096, total = 2 * window + chunk;
                invoke(kernel, server, 1, {child, input, total}, true);
                CHECK(poll_wait(server.pid)->transfer.done == 2 * window);
                expect(tcp_poll_links(kernel, server, child) == 1);
                expect(invoke(kernel, client, 0, {fd, input, chunk}) == chunk);
                resume_server(total);
                for (usize i = chunk; i < total; i += chunk)
                {
                    expect(invoke(kernel, client, 0, {fd, input, chunk}) == chunk);
                }
            }
            close(server, listener);
            const auto first = separate ? server : client, second = separate ? client : server;
            const auto writer = separate ? child : fd, reader = separate ? fd : child;
            expect(invoke(kernel, first, 48, {writer, 1}) == 0);
            expect(invoke(kernel, second, 0, {reader, payload_pointer, 4}) == 0);
            expect(invoke(kernel, second, 1, {reader, payload_pointer, 1}) == 1);
            expect(invoke(kernel, first, 0, {writer, payload_pointer, 1}) == 1);
            expect(invoke(kernel, second, 48, {reader, 0}) == 0);
            expect(invoke(kernel, second, 48, {reader, 2}) == 0);
            expect(invoke(kernel, first, 0, {writer, payload_pointer, 4}) == 0);
        }
        close(server, child);
        if (udp)
        {
            expect(invoke(kernel, client, 44, {fd, payload_pointer, 1, 0, 0, 0}) == 1);
            expect(option_call(kernel, client, fd, 1, 4).value == 111);
        }
        close(client, fd);
        CHECK(kernel.poll_network());
        if (!udp)
        {
            expect(!kernel.native_tcp().endpoints().pools().connections);
            for (bool async : {false, true})
            {
                const auto refused = open(client, type | (async ? OK_SOCK_NONBLOCK : 0));
                address(alias, port);
                expect(invoke(kernel, client, 42, {refused, address_pointer, 16}) == (async ? -115 : -111));
                if (async)
                {
                    check_epoll(refused, OK_POLLOUT | OK_POLLERR);
                    expect(
                        (poll_now(kernel, client, refused, OK_POLLOUT) & (OK_POLLERR | OK_POLLOUT))
                        == (OK_POLLERR | OK_POLLOUT)
                    );
                    expect(option_call(kernel, client, refused, 1, 4).value == 111);
                }
                expect(option_call(kernel, client, refused, 1, 4).value == 0);
                close(client, refused);
            }
        }
    }
    if (separate)
    {
        client_owner = {};
        kernel.scheduler().find_thread(server.pid, server.pid)->native_active = true;
        kernel.scheduler().find_thread(client.pid, client.pid)->native_active = true;
        native::release_process(kernel, client.pid);
        CHECK(kernel.scheduler().exit_process(client.pid, 0));
        CHECK(kernel.scheduler().reap_orphans());
    }
    retire(kernel, server);
}

void blocking_streams(Kernel& kernel)
{
    const auto group = create(kernel, true);
    auto& service = kernel.native_tcp();
    auto* process = kernel.scheduler().find(group.pid);
    auto& thread = process->leader();
    auto resume = [&](i64 expected)
    {
        mock::entry_trap = {hw::TrapKind::timer};
        for (usize i = 0; i < 6 && thread.syscall_pending; ++i)
        {
            CHECK(kernel.poll_network());
            static_cast<void>(native::step(kernel));
        }
        expect(!thread.syscall_pending && !poll_wait(group.pid));
        CHECK(static_cast<i64>(thread.native_frame.registers[14]) == expected);
    };
    auto timeout = [&](uptr fd, u32 option, u64 usec)
    {
        const u64 value[2]{0, usec};
        std::memcpy(mock::memory.data() + 128, value, sizeof(value));
        expect(invoke(kernel, group, 54, {fd, 1, option, payload_pointer, 16}) == 0);
        const u32 length = 16;
        std::memcpy(mock::memory.data() + 1000, &length, 4);
        expect(invoke(kernel, group, 55, {fd, 1, option == 21 ? 67u : 66u, address_pointer, name_length_pointer}) == 0);
        expect(!std::memcmp(mock::memory.data() + 768, value, 16));
    };
    constexpr auto batch = lu::batch_numbers<lu::Profile::x86_64>;
    auto message = [&]
    {
        const u64 vector[]{payload_pointer, 4};
        const u64 header[]{0, 0, hw::user_begin + 512, 1, 0, 0, 0, 0};
        std::memcpy(mock::memory.data() + 512, vector, sizeof(vector));
        std::memcpy(mock::memory.data() + 768, header, sizeof(header));
    };
    auto batch_timeout = [&](uptr fd, u32 number)
    {
        message();
        invoke(kernel, group, number, {fd, address_pointer, 1}, true);
        const auto deadline = mock::now + 5000000;
        expect(thread.batch_socket_deadline == deadline);
        mock::now += 1000000;
        mock::entry_trap = {hw::TrapKind::timer};
        CHECK(native::step(kernel));
        expect(thread.syscall_pending && thread.batch_socket_deadline == deadline);
        mock::now = deadline;
        resume(-11);
    };
    const auto udp = static_cast<uptr>(invoke(kernel, group, 41, {2, 2, 0}));
    address({127, 0, 0, 1}, 7202);
    expect(invoke(kernel, group, 49, {udp, address_pointer, 16}) == 0);
    timeout(udp, 20, 5000);
    sched::idle_window.begin();
    invoke(kernel, group, 45, {udp, payload_pointer, 4}, true);
    expect(!sched::idle_window.valid() && kernel.scheduler().earliest_deadline() == mock::now + 5000000);
    sched::idle_window.end();
    auto owner = native::linux_udp_receive_objects.resolve(native::linux_udp_receive_object(group.pid, group.pid));
    CHECK(owner && owner.value()->deadline == mock::now + 5000000);
    mock::now += 5000001;
    resume(-11);
    expect(!native::linux_udp_receive_objects.accounting().live_objects);
    batch_timeout(udp, batch.receive);
    for (u64 nanos : {250000u, 9000000u})
    {
        const u64 duration[]{0, nanos};
        std::memcpy(mock::memory.data() + 1024, duration, sizeof(duration));
        message();
        invoke(kernel, group, batch.receive, {udp, address_pointer, 1, 0, hw::user_begin + 1024}, true);
        const bool explicit_first = nanos < 5000000;
        expect(kernel.scheduler().earliest_deadline() == mock::now + (explicit_first ? nanos : 1000000));
        mock::now += 10000000;
        resume(explicit_first ? 0 : -11);
    }
    expect(invoke(kernel, group, 3, {udp}) == 0);

    const auto listener = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
    address({127, 0, 0, 1}, 7203);
    expect(invoke(kernel, group, 49, {listener, address_pointer, 16}) == 0);
    expect(invoke(kernel, group, 50, {listener, 4}) == 0);
    expect(set_option(kernel, group, listener, OK_SOL_SOCKET, OK_SO_RCVBUF, 16384) == 0);
    timeout(listener, 66, 5000);
    sched::idle_window.begin();
    invoke(kernel, group, 43, {listener}, true);
    expect(poll_wait(group.pid)->timeout.deadline() == mock::now + 5000000);
    expect(!sched::idle_window.valid() && kernel.scheduler().earliest_deadline() == mock::now + 5000000);
    sched::idle_window.end();
    mock::now += 5000001;
    resume(-11);
    timeout(listener, 20, 0);
    const auto client = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
    const auto peer = stream(kernel, group, client);
    const auto id = process->fd_table().entry(listener)->description;
    invoke(kernel, group, 288, {listener, 0, 0, OK_SOCK_CLOEXEC}, true);
    expect(!service.prepared_accepts() && !service.endpoints().pools().accept_holds);
    expect(kernel.scheduler().open_description(id)->references == 2);
    CHECK(service.bind(peer, {{127, 0, 0, 1}, 7204}));
    CHECK(service.connect(peer, {{127, 0, 0, 1}, 7203}, 300, service.now()));
    const uptr child = client + 1;
    resume(child);
    expect(process->fd_table().entry(child)->close_on_exec);
    expect(kernel.scheduler().open_description(id)->references == 1);
    const auto accepted = stream(kernel, group, child);
    expect(option_call(kernel, group, child, OK_SOL_SOCKET, OK_SO_RCVBUF).value == 16384);
    expect(set_option(kernel, group, child, OK_SOL_SOCKET, OK_SO_SNDBUF, 131072) == 0);
    expect(option_call(kernel, group, child, OK_SOL_SOCKET, OK_SO_SNDBUF).value == 131072);
    expect(set_option(kernel, group, child, OK_SOL_SOCKET, OK_SO_SNDBUF, 16384) == 0);
    expect(set_option(kernel, group, client, OK_SOL_SOCKET, OK_SO_RCVBUF, 16384) == 0);
    expect(option_call(kernel, group, client, OK_SOL_SOCKET, OK_SO_RCVBUF).value == 16384);
    const auto ep = *service.snapshot(accepted).value().endpoint;
    expect(service.endpoints().state(ep).value().transport.peer_mss == 1460);
    const auto& stats = smp::free_cpus[smp::current_cpu()];
    constexpr auto net_family = static_cast<usize>(smp::KernelFamily::net);
    const auto free_before = stats.free_families[net_family].load();
    const auto bail_before = stats.bail_families[net_family].load();
    constexpr usize chunk = 4096;
    for (usize offset = 0; offset < 65536; offset += chunk)
    {
        expect(invoke(kernel, group, 1, {client, hw::user_begin + 4096, chunk}) == chunk);
        expect(invoke(kernel, group, 0, {child, hw::user_begin + 8192, chunk}) == chunk);
    }
    expect(stats.free_families[net_family].load() - free_before == 32);
    expect(stats.bail_families[net_family].load() == bail_before);
    const auto held_before = stats.bkl_families[net_family].load();
    {
        const smp::BklGuard held;
        expect(invoke(kernel, group, 0, {child, payload_pointer, 0}) == 0);
    }
    expect(stats.bkl_families[net_family].load() == held_before + 1);
    const std::array<std::byte, 4> bytes{std::byte{11}, std::byte{12}, std::byte{13}, std::byte{14}};
    {
        CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
        CHECK(kernel.posix().activate(group.pid));
        const auto file = kernel.posix().open("/tcp-source", posix::o_CREAT | posix::o_RDWR, 0600);
        CHECK(file && kernel.posix().unlink("/tcp-source"));
        const auto fd = static_cast<uptr>(file.value());
        const u64 parts[]{payload_pointer, 2, payload_pointer + 2, 2};
        std::memcpy(mock::memory.data() + 512, parts, sizeof(parts));
        std::memcpy(mock::memory.data() + 128, bytes.data(), bytes.size());
        expect(invoke(kernel, group, 328, {fd, hw::user_begin + 512, 2, 0, 0, 2}) == 4);
        expect(invoke(kernel, group, 40, {child, fd, 0, 4}) == 4);
        CHECK(kernel.poll_network());
        expect(invoke(kernel, group, 0, {client, payload_pointer + 8, 4}) == 4);
        expect(!std::memcmp(mock::memory.data() + 136, bytes.data(), 4));
        expect(invoke(kernel, group, 3, {fd}) == 0);
    }
    auto deliver = [&](usize start, usize size)
    {
        CHECK(service.write(peer, std::span{bytes}.subspan(start, size)).value() == size);
        CHECK(kernel.poll_network());
    };
    deliver(0, 4);
    mock::partial_output = 1;
    expect(invoke(kernel, group, 0, {child, payload_pointer, 4}) == -14);
    mock::partial_output = 0;
    expect(service.readiness(accepted).value().readable_bytes == 4);
    mock::write_forbidden = name_length_pointer;
    const u32 length = 16;
    std::memcpy(mock::memory.data() + 1000, &length, 4);
    expect(invoke(kernel, group, 45, {child, payload_pointer, 4, 0, address_pointer, name_length_pointer}) == -14);
    mock::write_forbidden = 0;
    expect(service.readiness(accepted).value().readable_bytes == 4);
    expect(invoke(kernel, group, 0, {child, payload_pointer, 4}) == 4);
    expect(!std::memcmp(mock::memory.data() + 128, bytes.data(), 4));
    const uptr vectors = hw::user_begin + 512;
    const u64 iov[]{payload_pointer, 2, payload_pointer + 8, 2};
    const u64 msg[]{0, 0, vectors, 2, 0, 0, 0};
    auto prepare = [&]
    {
        std::memcpy(mock::memory.data() + 512, iov, sizeof(iov));
        std::memcpy(mock::memory.data() + 768, msg, sizeof(msg));
    };
    for (u32 call : {0u, 19u, 45u, 47u})
    {
        prepare();
        const bool vec = call == 19 || call == 47;
        invoke(
            kernel,
            group,
            call,
            {child,
             call == 19   ? vectors
             : call == 47 ? address_pointer
                          : payload_pointer,
             call == 19   ? 2u
             : call == 47 ? 0u
                          : 4u},
            true
        );
        std::memset(mock::memory.data() + 512, 0, sizeof(iov));
        deliver(0, 4);
        resume(4);
        expect(mock::memory[128] == bytes[0] && mock::memory[vec ? 137 : 131] == bytes[3]);
    }
    expect(invoke(kernel, group, 45, {child, payload_pointer, 4, OK_MSG_DONTWAIT}) == -11);
    for (unsigned peek : {0u, 2u})
    {
        deliver(0, 2);
        invoke(kernel, group, 45, {child, payload_pointer, 4, 0x100u | peek}, true);
        expect(poll_wait(group.pid)->transfer.done == 2);
        deliver(2, 1);
        mock::entry_trap = {hw::TrapKind::timer};
        static_cast<void>(native::step(kernel));
        CHECK(thread.syscall_pending && poll_wait(group.pid)->transfer.done == 3);
        deliver(3, 1);
        resume(4);
        expect(!std::memcmp(mock::memory.data() + 128, bytes.data(), 4));
        expect(service.readiness(accepted).value().readable_bytes == (peek ? 4u : 0u));
        if (peek)
        {
            expect(invoke(kernel, group, 0, {child, payload_pointer, 4}) == 4);
        }
    }
    for (usize arriving : {0, 2, 4})
    {
        deliver(0, 2);
        invoke(kernel, group, 45, {child, payload_pointer, 4, 0x102}, true);
        CHECK(poll_wait(group.pid)->transfer.done == 2);
        std::array<std::byte, 4> competing{};
        CHECK(service.read(accepted, competing).value() == 2);
        if (arriving)
        {
            deliver(0, arriving);
        }
        resume(2);
        expect(!std::memcmp(mock::memory.data() + 128, bytes.data(), 2));
        if (arriving)
        {
            CHECK(service.read(accepted, competing).value() == arriving);
        }
    }
    // A peek cannot wait for a refill in withheld window space.
    constexpr usize capacity = net::NativeTcpStreamService::Table::receive_bytes;
    constexpr uptr buffer = hw::user_begin + 4096;
    const usize offered = service.endpoints().state(ep).value().transport.receive_window;
    expect(offered > capacity - 1024);
    expect(invoke(kernel, group, 1, {client, buffer, offered}) == static_cast<i64>(offered));
    expect(service.readiness(accepted).value().readable_bytes == offered);
    const usize consume = offered - (capacity - 1024);
    expect(invoke(kernel, group, 0, {child, buffer, consume}) == static_cast<i64>(consume));
    expect(invoke(kernel, group, 45, {child, buffer, capacity, 0x102}) == capacity - 1024);
    expect(invoke(kernel, group, 0, {child, buffer, 436}) == 436);
    invoke(kernel, group, 45, {child, buffer, capacity, 0x102}, true);
    expect(poll_wait(group.pid)->transfer.done == capacity - 1460);
    std::array<std::byte, 1460> refill{};
    CHECK(service.write(peer, refill).value() == refill.size());
    CHECK(kernel.poll_network());
    expect(service.readiness(accepted).value().readable_bytes == capacity);
    resume(capacity);
    expect(invoke(kernel, group, 0, {child, buffer, capacity}) == capacity);
    timeout(child, 20, 5000);
    batch_timeout(child, batch.receive);
    sched::idle_window.begin();
    invoke(kernel, group, 0, {child, payload_pointer, 4}, true);
    expect(!sched::idle_window.valid() && kernel.scheduler().earliest_deadline() == mock::now + 5000000);
    sched::idle_window.end();
    mock::now += 5000001;
    resume(-11);
    deliver(0, 2);
    invoke(kernel, group, 45, {child, payload_pointer, 4, 0x100}, true);
    mock::now += 5000001;
    resume(2);
    timeout(child, 20, 0);
    constexpr usize block = 16384;
    constexpr uptr input = hw::user_begin + 4096;
    for (usize i = 0; i < 3 * block; ++i)
    {
        mock::memory[4096 + i] = std::byte(i % 251);
    }
    for (unsigned call : {1u, 20u, 44u, 46u})
    {
        prepare();
        const u64 spans[]{input, block + 51, input + block + 51, 2 * block - 51};
        std::memcpy(mock::memory.data() + 512, spans, sizeof(spans));
        invoke(
            kernel,
            group,
            call,
            {child,
             call == 20   ? vectors
             : call == 46 ? address_pointer
                          : input,
             call == 20   ? 2u
             : call == 46 ? 0u
                          : 3 * block},
            true
        );
        auto* wait = poll_wait(group.pid);
        CHECK(wait && wait->transfer.done >= block && wait->transfer.done < 3 * block);
        std::memset(mock::memory.data() + 512, 0, sizeof(spans));
        std::array<std::byte, block> drained{};
        usize total{};
        for (usize pass = 0; pass < 20 && total < 3 * block; ++pass)
        {
            auto got = service.read(peer, drained);
            if (got)
            {
                expect(got.value() && !std::memcmp(drained.data(), mock::memory.data() + 4096 + total, got.value()));
                total += got.value();
            }
            CHECK(kernel.poll_network());
            mock::entry_trap = {hw::TrapKind::timer};
            if (thread.syscall_pending)
            {
                static_cast<void>(native::step(kernel));
            }
        }
        expect(total == 3 * block);
        resume(3 * block);
    }
    timeout(child, 21, 5000);
    sched::idle_window.begin();
    invoke(kernel, group, 1, {child, input, 3 * block}, true);
    expect(!sched::idle_window.valid() && kernel.scheduler().earliest_deadline() == mock::now + 5000000);
    sched::idle_window.end();
    const auto partial = poll_wait(group.pid)->transfer.done;
    CHECK(partial && partial < 3 * block);
    mock::now += 5000001;
    resume(partial);
    expect(invoke(kernel, group, 44, {child, input, 1, OK_MSG_DONTWAIT}) == -11);
    batch_timeout(child, batch.send);
    invoke(kernel, group, 1, {child, input, 1}, true);
    mock::now += 5000001;
    resume(-11);

    // The peer window and the sender ring are both full.
    {
        CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
        CHECK(kernel.posix().activate(group.pid));
        const auto file = kernel.posix().open("/tcp-blocked", posix::o_CREAT | posix::o_RDWR, 0600);
        CHECK(file && kernel.posix().unlink("/tcp-blocked"));
        const auto fd = static_cast<uptr>(file.value());
        CHECK(kernel.posix().pwrite(file.value(), bytes, 0).value() == bytes.size());
        // Only sendfile can park on a stream destination.
        expect(invoke(kernel, group, 326, {fd, 0, child, 0, bytes.size(), 0}) == -22);
        invoke(kernel, group, 40, {child, fd, 0, bytes.size()}, true);
        expect(native::file_request_count() == 1);
        std::array<std::byte, block> drained{};
        for (usize left = partial; left;)
        {
            auto got = service.read(peer, std::span{drained}.first(std::min(left, block)));
            CHECK(got && got.value());
            left -= got.value();
            CHECK(kernel.poll_network());
        }
        resume(bytes.size());
        expect(!native::file_request_count());
        CHECK(kernel.poll_network());
        expect(invoke(kernel, group, 0, {client, payload_pointer, bytes.size()}) == 4);
        expect(!std::memcmp(mock::memory.data() + 128, bytes.data(), bytes.size()));
        expect(invoke(kernel, group, 3, {fd}) == 0);
    }

    const auto dup = static_cast<uptr>(invoke(kernel, group, 32, {child}));
    {
        CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
        const native::SignalHold signals;
        const net::ServiceScope gate;
        Status failure{};
        native::TcpOriginalDescription held{kernel.scheduler(), service, failure};
        CHECK(held.acquire(*process, child).value() == native::TcpDescriptionKind::retained_tcp);
        const auto id = process->fd_table().entry(child)->description;
        CHECK(kernel.scheduler().close_descriptor(process->resources(), child));
        CHECK(kernel.scheduler().install_descriptor(process->resources(), child, id));
        const ok_pollfd item{static_cast<i32>(child), OK_POLLIN, 0};
        native::PollRequest request{};
        request.descriptors = {&item, 1};
        request.immediate = true;
        native::TcpTransfer transfer{};
        bool complete = true;
        expect(native::begin_readiness_wait(kernel, group.pid, request, complete, nullptr, ep, &transfer, &held) == -9);
        CHECK(held.release() && failure);
        expect(complete && !poll_wait(group.pid) && kernel.scheduler().open_description(id)->references == 2);
    }
    invoke(kernel, group, 0, {child, payload_pointer, 1}, true);
    const auto original = process->fd_table().entry(child)->description;
    CHECK(kernel.scheduler().close_descriptor(process->resources(), child));
    CHECK(kernel.scheduler().install_descriptor(process->resources(), child, original, false));
    resume(-9);
    expect(kernel.scheduler().open_description(original)->references == 2);
    invoke(kernel, group, 0, {dup, payload_pointer, 1}, true);
    CHECK(kernel.scheduler().close_descriptor(process->resources(), child));
    CHECK(service.shutdown_write(peer));
    resume(0);
    expect(invoke(kernel, group, 3, {dup}) == 0);
    expect(invoke(kernel, group, 3, {client}) == 0);
    {
        // Both ends are watched. Last close must send FIN before the waiter resumes.
        const auto writer = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
        address({127, 0, 0, 1}, 7203);
        expect(invoke(kernel, group, 42, {writer, address_pointer, 16}) == 0);
        const auto reader = static_cast<uptr>(invoke(kernel, group, 43, {listener}));
        const auto set = static_cast<uptr>(invoke(kernel, group, 291, {0}));
        for (auto fd : {writer, reader})
        {
            const u32 event[3]{OK_POLLIN, static_cast<u32>(fd), 0};
            std::memcpy(mock::memory.data() + 128, event, sizeof(event));
            expect(invoke(kernel, group, 233, {set, 1, fd, payload_pointer}) == 0);
        }
        const auto handle = stream(kernel, group, writer);
        invoke(kernel, group, 232, {set, payload_pointer, 2, ~uptr{0}}, true);
        // The instance owns the endpoint watches. Only its channel parks the caller.
        auto* wait = poll_wait(group.pid);
        const auto* instance = process->fd_table().entry(set);
        CHECK(instance && instance->open && wait && wait->epoll && wait->epoll_description == instance->description);
        CHECK(
            kernel.scheduler().wait_channels().linked(
                static_cast<u8>(sched::ThreadWaitReason::device_read),
                sched::epoll_wait_key(instance->open->desktop)
            )
            == 1
        );
        CHECK(!tcp_poll_links(kernel, group, writer) && !tcp_poll_links(kernel, group, reader));
        CHECK(kernel.scheduler().close_descriptor(process->resources(), writer));
        CHECK(!service.valid(handle));
        resume(1);
        u32 event[3]{};
        std::memcpy(event, mock::memory.data() + 128, sizeof(event));
        expect((event[0] & OK_POLLIN) && event[1] == reader);
        expect(invoke(kernel, group, 0, {reader, payload_pointer, 1}) == 0);
        expect(invoke(kernel, group, 3, {reader}) == 0);
        expect(invoke(kernel, group, 3, {set}) == 0);
    }
    {
        const auto writer = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
        address({127, 0, 0, 1}, 7203);
        expect(invoke(kernel, group, 42, {writer, address_pointer, 16}) == 0);
        const auto reader = static_cast<uptr>(invoke(kernel, group, 43, {listener}));
        expect(invoke(kernel, group, 48, {writer, 1}) == 0);
        message();
        auto* queue = native::private_signal_queue(thread);
        expect(invoke(kernel, group, batch.send, {writer, address_pointer, 1, OK_MSG_NOSIGNAL}) == -32);
        expect(!queue->pending_mask().contains(13));
        expect(invoke(kernel, group, batch.send, {writer, address_pointer, 1}) == -32);
        expect(queue->pending_mask().contains(13));
        native::PrivateSignalQueue::Delivery pending;
        CHECK(queue->peek({}, pending) && queue->consume(pending));
        expect(invoke(kernel, group, 3, {writer}) == 0);
        expect(invoke(kernel, group, 3, {reader}) == 0);
    }
    for (bool unread : {false, true})
    {
        const auto writer = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
        address({127, 0, 0, 1}, 7203);
        expect(invoke(kernel, group, 42, {writer, address_pointer, 16}) == 0);
        const auto reader = static_cast<uptr>(invoke(kernel, group, 43, {listener}));
        expect(invoke(kernel, group, 48, {reader, 0}) == 0);
        expect(invoke(kernel, group, 0, {reader, payload_pointer, 1}) == 0);
        expect(invoke(kernel, group, 1, {writer, input, 1}) == 1);
        if (!unread)
        {
            expect(invoke(kernel, group, 0, {reader, payload_pointer, 1}) == 1);
        }
        expect(invoke(kernel, group, 3, {reader}) == 0);
        if (!unread)
        {
            expect(invoke(kernel, group, 1, {writer, input, 1}) == 1);
        }
        expect(invoke(kernel, group, 1, {writer, input, 1}) == -104);
        expect(invoke(kernel, group, 44, {writer, input, 1, OK_MSG_NOSIGNAL}) == -32);
        if (unread)
        {
            expect(!native::private_signal_queue(thread)->pending_mask().contains(13));
            expect(invoke(kernel, group, 1, {writer, input, 1}) == -32);
            expect(native::private_signal_queue(thread)->pending_mask().contains(13));
        }
        expect(invoke(kernel, group, 3, {writer}) == 0);
    }
    // A valid in-window reset follows data already accepted by the receiver.
    for (u16 port : {7210, 7211})
    {
        const auto remote = service.open().value();
        CHECK(service.bind(remote, {{127, 0, 0, 1}, port}));
        CHECK(service.connect(remote, {{127, 0, 0, 1}, 7203}, 500, service.now()));
        CHECK(kernel.poll_network());
        const auto receiver = static_cast<uptr>(invoke(kernel, group, 43, {listener}));
        const auto endpoint = *service.snapshot(stream(kernel, group, receiver)).value().endpoint;
        invoke(kernel, group, 0, {receiver, payload_pointer, 4}, true);
        if (port == 7210)
        {
            CHECK(service.write(remote, bytes));
            CHECK(kernel.poll_network());
        }
        const auto seq = service.endpoints().state(endpoint).value().transport.receive_next;
        std::array<std::byte, 64> rst{};
        const net::wire::Ipv4 loop{127, 0, 0, 1};
        const auto length =
            net::wire::build_tcp(rst, loop, loop, 0, 64, {port, 7203, seq, 0, net::wire::tcp_rst}, {}, {});
        CHECK(length);
        auto iss = [](auto, auto) -> Result<u32> { return 100; };
        CHECK(service.endpoints().ingest(std::span{rst}.first(length.value()), service.now(), iss));
        if (port == 7210)
        {
            resume(4);
            expect(invoke(kernel, group, 0, {receiver, payload_pointer, 4}) == -104);
        }
        else
        {
            resume(-104);
        }
        expect(invoke(kernel, group, 0, {receiver, payload_pointer, 4}) == 0);
        expect(invoke(kernel, group, 44, {receiver, payload_pointer, 4, OK_MSG_NOSIGNAL}) == -32);
        expect(option_call(kernel, group, receiver, 1, 4).value == 0);
        CHECK(service.endpoints().abort(*service.snapshot(remote).value().endpoint, service.now()));
        CHECK(service.close(remote));
        expect(invoke(kernel, group, 3, {receiver}) == 0);
    }
    invoke(kernel, group, 43, {listener}, true);
    retire(kernel, group);
    expect(!native::poll_objects.accounting().live_objects);
    CHECK(kernel.poll_network());
}

void late_interface(Kernel& kernel)
{
    const auto group = create(kernel, true);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_DGRAM, 0});
    expect(fd >= 3 && extension.queries == 1 && kernel.native_udp().configured());
    expect(kernel.native_udp().reachable(link.peer_ip));

    // The FIFO admits sends even before the first NIC sample.
    expect(poll_now(kernel, group, fd, OK_POLLOUT) == OK_POLLOUT);
    extension.bounded = true;
    extension.count = extension.outgoing.size();
    const std::array<std::byte, 64> frame{};
    for (usize i = 0; i < 4; ++i)
    {
        CHECK(kernel.transmit_datagram(frame));
    }
    expect(poll_now(kernel, group, fd, OK_POLLOUT) == 0);
    CHECK(native::notify_udp_receives(kernel));
    ok_pollfd watch{static_cast<i32>(fd), OK_POLLOUT, 0};
    std::memcpy(mock::memory.data() + 896, &watch, sizeof(watch));
    invoke(kernel, group, 7, {hw::user_begin + 896, 1, ~uptr{0}}, true);
    auto* wait = poll_wait(group.pid);
    CHECK(wait);
    const auto endpoint = kernel.scheduler().open_description(wait->descriptions[0])->native_udp_handle;
    CHECK(kernel.native_udp().connect(endpoint, {127, 0, 0, 1}, 9000));
    expect(!native::udp_executor_wake_owed(kernel));
    CHECK(native::notify_udp_receives(kernel));
    auto* thread = kernel.scheduler().find_thread(group.pid, group.pid);
    expect(thread->wait_registration.completion() == sched::WaitCompletion::ready);
    mock::entry_trap = {hw::TrapKind::timer};
    static_cast<void>(native::step(kernel));
    std::memcpy(&watch, mock::memory.data() + 896, sizeof(watch));
    expect(!thread->syscall_pending && watch.revents == OK_POLLOUT);
    extension.completed = extension.count;
    CHECK(kernel.poll_network() && !kernel.transmit_backlog().pending);
    extension.bounded = false;
    extension.head = extension.count = 0;
    expect(invoke(kernel, group, 3, {static_cast<uptr>(fd)}) == 0);
    retire(kernel, group);
}

void udp_backlog(Kernel& kernel)
{
    const auto group = create(kernel, true);
    const auto fd = invoke(kernel, group, 41, {2, OK_SOCK_DGRAM, 0});
    CHECK(fd >= 3);
    extension.head = extension.count = 0;
    CHECK(kernel.poll_network());
    extension.bounded = true;
    extension.head = extension.count = 0;
    interrupt::drive_events(interrupt::EventSource::network);
    address(link.peer_ip, 9000);
    const auto send = [&]
    { return invoke(kernel, group, 44, {static_cast<uptr>(fd), payload_pointer, 1, 0, address_pointer, 16}); };
    for (usize i = 0; i < 12; ++i)
    {
        expect(send() == 1);
    }
    CHECK(kernel.transmit_backlog().pending == 4);
    for (bool posted : {true, false})
    {
        CHECK(kernel.poll_network());
        expect(poll_now(kernel, group, fd, OK_POLLOUT) == 0);
        invoke(kernel, group, 7, {hw::user_begin + 896, 1, ~uptr{0}}, true);
        auto* thread = kernel.scheduler().find_thread(group.pid, group.pid);
        CHECK(thread && thread->wait_registration.active());
        if (posted)
        {
            interrupt::post_event(interrupt::EventSource::network);
        }
        extension.completed = 1;
        CHECK(kernel.poll_network() && kernel.transmit_backlog().pending == 3);
        // A later pass with no readiness change must preserve the wake source.
        if (!posted)
        {
            interrupt::post_event(interrupt::EventSource::network);
            CHECK(kernel.poll_network());
        }
        const auto interrupts = kernel.scheduler().wakes(sched::WakeSource::interrupt);
        const auto polls = kernel.scheduler().wakes(sched::WakeSource::poll);
        CHECK(native::notify_udp_receives(kernel));
        expect(thread->wait_registration.completion() == sched::WaitCompletion::ready);
        expect(thread->wait_registration.source() == (posted ? sched::WakeSource::interrupt : sched::WakeSource::poll));
        expect(kernel.scheduler().wakes(sched::WakeSource::interrupt) == interrupts + posted);
        expect(kernel.scheduler().wakes(sched::WakeSource::poll) == polls + !posted);
        // A second TX sample sees no descriptor before the waiter resumes.
        CHECK(kernel.poll_network() && !kernel.native_ethernet_executor().state().credit);
        mock::entry_trap = {hw::TrapKind::timer};
        static_cast<void>(native::step(kernel));
        ok_pollfd watch{};
        std::memcpy(&watch, mock::memory.data() + 896, sizeof(watch));
        expect(!thread->syscall_pending && watch.revents == OK_POLLOUT);
        expect(send() == 1 && kernel.transmit_backlog().pending == 4);
        expect(poll_now(kernel, group, fd, OK_POLLOUT) == 0);
    }
    extension.completed = extension.count;
    CHECK(kernel.poll_network() && !kernel.transmit_backlog().pending);
    extension.bounded = false;
    extension.head = extension.count = 0;
    retire(kernel, group);
}

void blocking_connect(Kernel& kernel)
{
    enum class Timeout
    {
        short_wait,
        saturated,
        none
    };
    for (auto timeout : {Timeout::short_wait, Timeout::saturated, Timeout::none})
    {
        const bool timed = timeout != Timeout::none;
        const bool expires = timeout == Timeout::short_wait;
        const auto group = create(kernel, true);
        const auto fd = static_cast<uptr>(invoke(kernel, group, 41, {2, 1, 0}));
        expect(fd >= 3 && fd < 64);
        if (timed)
        {
            const u64 invalid[2]{0, 1000000};
            std::memcpy(mock::memory.data() + 128, invalid, sizeof(invalid));
            expect(invoke(kernel, group, 54, {fd, 1, 21, payload_pointer, 16}) == -33);
            expect(invoke(kernel, group, 54, {fd, 1, 67, payload_pointer, 8}) == -22);
            const u64 tv[2]{expires ? 0ULL : 18446744072ULL, expires ? 12500u : 0u};
            std::memcpy(mock::memory.data() + 128, tv, sizeof(tv));
            expect(invoke(kernel, group, 54, {fd, 1, expires ? 21u : 67u, payload_pointer, 16}) == 0);
            u32 length = 16;
            std::memcpy(mock::memory.data() + 1000, &length, sizeof(length));
            expect(invoke(kernel, group, 55, {fd, 1, 67, address_pointer, name_length_pointer}) == 0);
            expect(!std::memcmp(mock::memory.data() + 768, tv, 16));
        }
        address(link.peer_ip, 7001);
        invoke(kernel, group, 42, {fd, address_pointer, 16}, true);
        auto* wait = poll_wait(group.pid);
        expect(wait && wait->tcp_endpoint.generation && tcp_poll_links(kernel, group, fd) == 1);
        const auto pending = native::poll_ready(kernel, *wait);
        CHECK(pending && pending.value() == 0);
        ++wait->tcp_endpoint.generation;
        const auto replaced = native::poll_ready(kernel, *wait);
        --wait->tcp_endpoint.generation;
        CHECK(replaced && replaced.value() == 1);
        mock::entry_trap = {hw::TrapKind::timer};
        if (expires)
        {
            expect(wait->timeout.deadline() == mock::now + 12500000);
            mock::now += 12500001;
        }
        else
        {
            if (timed)
            {
                expect(wait->timeout.armed() && wait->timeout.deadline() == ~u64{0});
            }
            Peer peer;
            CHECK(peer.passive_open({link.peer_ip, 7001}, 1234, mock::now / 1000000));
            CHECK(kernel.poll_network());
            extension.receive_peer(peer);
            extension.send_peer(peer);
            CHECK(kernel.poll_network());
            extension.receive_peer(peer);
            // A second writer consumes all space before the connecting thread resumes.
            const auto handle = stream(kernel, group, fd);
            auto& service = kernel.native_tcp();
            static std::array<std::byte, net::native_tcp_send_capacity> data{};
            const auto written = service.write(handle, data);
            CHECK(written && written.value() == data.size());
            const auto events = net::native_tcp_descriptor_readiness(service, handle, posix::ReadyEvents::writable);
            CHECK(events && events.value().events == posix::ReadyEvents::none);
            const auto ready = native::poll_ready(kernel, *wait);
            CHECK(ready && ready.value() == 1);
        }
        for (usize i = 0; i < 4 && poll_wait(group.pid); ++i)
        {
            static_cast<void>(native::step(kernel));
        }
        auto* thread = kernel.scheduler().find_thread(group.pid, group.pid);
        expect(!poll_wait(group.pid) && !thread->syscall_pending);
        expect(static_cast<i64>(thread->native_frame.registers[14]) == (expires ? -115 : 0));
        expect(
            kernel.native_tcp().snapshot(stream(kernel, group, fd)).value().state
            == (expires ? net::TcpSocketState::connecting : net::TcpSocketState::connected)
        );
        retire(kernel, group);
    }
}
} // namespace

int main()
{
    static Kernel kernel;
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    extension.offline = true;
    small_memory();
    server_capacity(kernel);
    unspecified_peers(kernel);
    udp_shutdown(kernel);
    local_sockets(kernel, false);
    local_sockets(kernel, true);
    expect(!kernel.native_udp().configured() && !extension.submissions);
    extension.offline = false;
    late_interface(kernel);
    kernel.posix().set_entropy_source(&entropy);
    replaced_pipe(kernel);
    native_stream_accounting(kernel);
    deferred_socket(kernel);
    transfer_races(kernel);
    original_guard_closes(kernel);
    CHECK(kernel.activate_network());
    local_sockets(kernel, false);
    ipv6_exercise(kernel, false, 56001);
    ipv6_exercise(kernel, true, 56011);
    icmp6_refusal(kernel, 56021);
    listener_errors(kernel, false, 55001);
    listener_errors(kernel, true, 55002);
    exercise(kernel, false, 54001);
    exercise(kernel, true, 54002);
    icmp_refusal(kernel, false, 53001, net::wire::icmpv4::port_unreachable, -111, Report::read);
    icmp_refusal(kernel, true, 53002, net::wire::icmpv4::port_unreachable, -111, Report::option);
    icmp_refusal(kernel, false, 53005, net::wire::icmpv4::port_unreachable, -111, Report::option);
    icmp_refusal(kernel, true, 53003, 10, -113, Report::connect);
    icmp_refusal(kernel, true, 53004, 6, -101, Report::read);
    icmp_refusal(kernel, true, 0, net::wire::icmpv4::port_unreachable, -111, Report::option);
    icmp_refusal(kernel, false, 0, net::wire::icmpv4::port_unreachable, -111, Report::connect);
    socket_options(kernel, false, 52001);
    socket_options(kernel, true, 52002);
    udp_refusal(kernel, false);
    udp_refusal(kernel, true);
    autobind_connect(kernel, false);
    autobind_connect(kernel, true);
    udp_configuration(kernel);
    blocking_streams(kernel);
    blocking_connect(kernel);
    udp_backlog(kernel);
    const auto before = kernel.native_udp_executor().state();
    expect(before.active && !before.failed);
    extension.failed = true;
    interrupt::post_event(interrupt::EventSource::network);
    expect(!kernel.poll_network());
    const auto after = kernel.native_udp_executor().state();
    expect(after.failed && after.readiness_sequence > before.readiness_sequence);
    expect(kernel.native_tcp().endpoints().pools().retired);
    std::printf(
        "TCP_IMMEDIATE_RUNTIME_HOSTED_PASS checks=%zu real_runtime=1 real_origin=1 guest_execution=0 "
        "socket_execution=0 nic_execution=0\n",
        checks
    );
}
