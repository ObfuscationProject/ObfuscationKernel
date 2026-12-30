#include <ok/net/native_tcp_ethernet.hpp>
#include <ok/net/tcp_stream_checked.hpp>
#include <ok/sched/idle_window.hpp>
#include "../../src/user/tcp_immediate_operation.hpp"
#include "tcp_test_storage.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <type_traits>
using namespace ok;
using namespace ok::net;
using wire::tcp_ack;
using wire::tcp_syn;

namespace
{
usize checks{};
u64 next_identity{10000};
#define CHECK(value)                                                                                                   \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(value))                                                                                 \
        {                                                                                                              \
            std::fprintf(stderr, "TCP_STREAM_FAIL line=%d check=%zu: %s\n", __LINE__, checks, #value);                 \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)
constexpr tcp::Endpoint local{{192, 0, 2, 2}, 32001}, peer{{192, 0, 2, 1}, 8080};
constexpr NativeUdpLink link{{2, 1, 2, 3, 4, 5}, {2, 6, 7, 8, 9, 10}, local.address.ipv4(), peer.address.ipv4()};

struct Iss
{
    Result<u32> operator()(tcp::Endpoint, tcp::Endpoint)
    {
        return u32{700};
    }
};

struct Packet
{
    std::array<std::byte, 1514> bytes{};
    usize length{};

    wire::Bytes view() const
    {
        return {bytes.data(), length};
    }
};

Packet packet(
    tcp::Endpoint from,
    tcp::Endpoint to,
    u32 seq,
    u32 ack,
    u8 flags,
    wire::Bytes payload = {},
    wire::Bytes options = {}
)
{
    Packet out;
    auto built = wire::build_tcp(
        out.bytes,
        from.address.ipv4(),
        to.address.ipv4(),
        23,
        64,
        {from.port, to.port, seq, ack, flags, 4096},
        options,
        payload
    );
    CHECK(built);
    out.length = built.value();
    return out;
}

Packet ethernet(const Packet& ip, bool wrong_peer = false)
{
    Packet out;
    out.length = ip.length + 14;
    for (usize byte = 0; byte < 6; ++byte)
    {
        out.bytes[byte] = std::byte{link.local_mac[byte]};
        out.bytes[byte + 6] = std::byte{link.peer_mac[byte]};
    }
    // Addressed to another station: the interface filters it.
    if (wrong_peer)
    {
        out.bytes[1] ^= std::byte{1};
    }
    wire::be16(out.bytes, 12, 0x0800);
    for (usize byte = 0; byte < ip.length; ++byte)
    {
        out.bytes[byte + 14] = ip.bytes[byte];
    }
    return out;
}

Packet arp_request()
{
    Packet out;
    out.length = 42;
    for (usize byte = 0; byte < 6; ++byte)
    {
        out.bytes[byte] = std::byte{0xff};
        out.bytes[byte + 6] = std::byte{link.peer_mac[byte]};
        out.bytes[22 + byte] = std::byte{link.peer_mac[byte]};
    }
    wire::be16(out.bytes, 12, 0x0806);
    wire::be16(out.bytes, 14, 1);
    wire::be16(out.bytes, 16, 0x0800);
    out.bytes[18] = std::byte{6};
    out.bytes[19] = std::byte{4};
    wire::be16(out.bytes, 20, 1);
    for (usize byte = 0; byte < 4; ++byte)
    {
        out.bytes[28 + byte] = std::byte{link.peer_ip[byte]};
        out.bytes[38 + byte] = std::byte{link.local_ip[byte]};
    }
    return out;
}

struct Copy
{
    std::array<std::byte, 4096> bytes{};
    bool preflight_fail{}, read_fail{}, write_fail{};
    usize preflights{}, reads{}, writes{};

    Status preflight(u64 address, usize length, bool)
    {
        ++preflights;
        return !preflight_fail && address >= 4096 && address - 4096 <= bytes.size()
                       && length <= bytes.size() - static_cast<usize>(address - 4096)
                   ? Status{}
                   : Status::fault("copy preflight failure");
    }

    Status read(u64 address, std::span<std::byte> output)
    {
        ++reads;
        if (read_fail)
        {
            return Status::fault("copy read failure");
        }
        const usize at = static_cast<usize>(address - 4096);
        for (usize i = 0; i < output.size(); ++i)
        {
            output[i] = bytes[at + i];
        }
        return {};
    }

    Status write(u64 address, wire::Bytes input)
    {
        ++writes;
        if (write_fail)
        {
            return Status::fault("copy write failure");
        }
        const usize at = static_cast<usize>(address - 4096);
        for (usize i = 0; i < input.size(); ++i)
        {
            bytes[at + i] = input[i];
        }
        return {};
    }
};

struct Fixture
{
    sched::Scheduler scheduler{};
    NativeTcpStreamService service{tcp::TableIdentity{next_identity++}};
    HostedTcpStorage storage{service};
    TcpStreamWaits waits{scheduler, service};
    TcpStreamOperations operations{scheduler, service};
    EthernetInterface nic{};
    NativeUdpService udp{};
    NativeTcpEthernetExecutor executor{};
    Iss iss{};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(4096, 32768)};
    u64 pid{};

    explicit Fixture(bool ipv6 = false, u16 mtu = 1500)
    {
        CHECK(scheduler.set_native_tcp_service(service));
        CHECK(waits.status());
        CHECK(udp.attach_interface(nic));
        // Keep autoconfiguration frames out of IPv4 tests.
        CHECK(nic.configure(
            {link.local_mac, mtu, Ipv4Configuration{link.local_ip, 24, link.peer_ip, link.peer_mac}, ipv6}
        ));
        CHECK(udp.configure(link));
        auto created = scheduler.create_process("tcp-owner", context);
        CHECK(created);
        pid = created.value();
        CHECK(scheduler.set_runnable(pid));
        CHECK(scheduler.activate(pid));
    }

    ~Fixture()
    {
        CHECK(waits.shutdown());
        CHECK(scheduler.drain_all_resources());
        CHECK(service.endpoints().retire());
    }

    sched::ProcessControlBlock& process()
    {
        return *scheduler.find(pid);
    }

    TcpStreamHandle stream(i32 fd)
    {
        auto* slot = process().fd_table().entry(fd);
        CHECK(slot && slot->used);
        return scheduler.open_description(slot->description)->native_tcp_handle;
    }

    u16 description(i32 fd)
    {
        return process().fd_table().entry(fd)->description;
    }

    Packet take(u64 now)
    {
        Packet out;
        auto prepared = service.endpoints().prepare(out.bytes, now);
        CHECK(prepared && prepared.value());
        out.length = prepared.value()->length;
        CHECK(service.endpoints().complete(prepared.value()->ticket, true, now));
        return out;
    }

    void ingress(const Packet& bytes, u64 now)
    {
        CHECK(service.endpoints().ingest(bytes.view(), now, iss));
    }

    i32 connected()
    {
        auto opened = operations.open(pid);
        CHECK(opened);
        const i32 fd = opened.value();
        CHECK(operations.bind(pid, fd, local));
        CHECK(operations.connect(pid, fd, peer, 100, 0));
        take(0);
        ingress(packet(peer, local, 200, 101, tcp_syn | tcp_ack), 1);
        take(1);
        CHECK(service.readiness(stream(fd)).value().connect_complete);
        return fd;
    }

    sched::WaitTicket wait(i32 fd, u8 interests = tcp::Readiness::read_interest, std::optional<u64> deadline = {})
    {
        CHECK(scheduler.activate(pid));
        auto ticket = waits.arm(pid, fd, interests, deadline);
        CHECK(ticket);
        return ticket.value();
    }
};

std::unique_ptr<Fixture> fixture()
{
    return std::make_unique<Fixture>();
}

void descriptor_lifecycle()
{
    static_assert(
        !std::is_copy_constructible_v<NativeTcpStreamService> && !std::is_move_constructible_v<NativeTcpStreamService>
    );
    static_assert(!std::is_copy_constructible_v<TcpStreamOperations> && !std::is_move_constructible_v<TcpStreamWaits>);
    auto owner = fixture();
    auto& f = *owner;
    auto opened = f.operations.open(f.pid);
    CHECK(opened);
    auto h = f.stream(opened.value());
    const auto id = f.description(opened.value());
    CHECK(f.scheduler.open_description(id)->references == 1 && f.service.active_streams() == 1);
    CHECK(!f.scheduler.allocate_description(*f.scheduler.open_description(id)));
    // A write-only UNIX provider field cannot accompany canonical TCP ownership.
    CHECK(user::native::canonical_tcp_fd(f.scheduler, f.process(), opened.value()));
    const auto descriptions_before = f.scheduler.open_description_count();
    auto mixed = *f.scheduler.open_description(id);
    mixed.unix_write_pipe = 0;
    const auto rejected = f.scheduler.allocate_description(mixed);
    CHECK(!rejected && rejected.status().code() == StatusCode::invalid_argument);
    CHECK(f.scheduler.open_description_count() == descriptions_before && f.service.valid(h));
    auto* description = f.scheduler.open_description(id);
    description->unix_write_pipe = 0;
    CHECK(!user::native::canonical_tcp_fd(f.scheduler, f.process(), opened.value()));
    description->unix_write_pipe = sched::invalid_description;
    CHECK(user::native::canonical_tcp_fd(f.scheduler, f.process(), opened.value()) && f.service.valid(h));
    CHECK(f.scheduler.install_descriptor(f.process().resources(), 4, id));
    CHECK(f.scheduler.open_description(id)->references == 2);
    auto child = f.scheduler.fork_process(f.pid);
    CHECK(child);
    CHECK(f.scheduler.open_description(id)->references == 4 && f.service.active_streams() == 1);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), opened.value()));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), 4));
    CHECK(f.service.valid(h));
    CHECK(f.scheduler.exit_process(child.value(), 0));
    CHECK(!f.service.valid(h) && f.service.active_streams() == 0 && !f.scheduler.open_description(id));
    auto next = f.operations.open(f.pid);
    CHECK(next);
    auto reused = f.stream(next.value());
    CHECK(reused.slot == h.slot && reused.generation > h.generation && !f.service.close(h));
    NativeTcpStreamService replacement{tcp::TableIdentity{next_identity++}};
    CHECK(!f.scheduler.set_native_tcp_service(replacement));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), next.value()));
    CHECK(f.scheduler.set_native_tcp_service(replacement));
    CHECK(!replacement.valid(reused));
    CHECK(!f.operations.open(f.pid));
    CHECK(f.scheduler.set_native_tcp_service(f.service));
    for (usize iteration = 0; iteration < 64; ++iteration)
    {
        auto a = f.operations.open(f.pid);
        CHECK(a);
        const auto old = f.stream(a.value());
        CHECK(f.scheduler.close_descriptor(f.process().resources(), a.value()));
        CHECK(!f.service.valid(old) && !f.service.snapshot(old));
    }
}

void capacity_and_publication()
{
    auto scheduler_owner = std::make_unique<sched::Scheduler>();
    auto& scheduler = *scheduler_owner;
    auto service_owner = std::make_unique<NativeTcpStreamService>(tcp::TableIdentity{900}, TcpStreamCapacity{2, 1});
    auto& service = *service_owner;
    CHECK(scheduler.set_native_tcp_service(service));
    TcpStreamOperations operations{scheduler, service};
    auto process =
        scheduler.create_process("capacity", arch::configured_arch_operations().make_kernel_context(4096, 32768));
    CHECK(process);
    for (usize iteration = 0; iteration < 2; ++iteration)
    {
        auto fd = operations.open(process.value());
        CHECK(fd);
        CHECK(!operations.open(process.value()));
        CHECK(scheduler.close_descriptor(scheduler.find(process.value())->resources(), fd.value()));
    }
    CHECK(!operations.open(process.value()) && service.active_streams() == 0);
    CHECK(scheduler.open_description_count() == 3);
    CHECK(scheduler.drain_all_resources());
    auto owner = fixture();
    auto& f = *owner;
    // A late TCP rollback must leave a reused slot alone.
    auto fresh = f.service.open();
    CHECK(fresh);
    auto unpublished = f.scheduler.allocate_description({.native_tcp_handle = fresh.value()});
    CHECK(unpublished && f.scheduler.discard_description(unpublished.value(), fresh.value()));
    CHECK(f.service.close(fresh.value()));
    auto reused = f.scheduler.allocate_description({.readable = true});
    CHECK(reused && reused.value() == unpublished.value());
    CHECK(!f.scheduler.discard_description(unpublished.value(), fresh.value()));
    CHECK(f.scheduler.open_description(reused.value()));
    f.scheduler.discard_description(reused.value());
    for (i32 fd = 3; fd < static_cast<i32>(sched::max_process_fds); ++fd)
    {
        CHECK(f.scheduler.install_descriptor(f.process().resources(), fd, 1));
    }
    const auto before = f.service.active_streams();
    auto failed = f.operations.open(f.pid);
    CHECK(!failed && failed.status().code() == StatusCode::process_file_limit);
    CHECK(f.service.active_streams() == before);
    // A closed standard descriptor's number is as good as any.
    CHECK(f.scheduler.close_descriptor(f.process().resources(), 0));
    CHECK(f.operations.open(f.pid).value() == 0);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), 0));
    CHECK(f.scheduler.install_descriptor(f.process().resources(), 0, 1));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), 3));
    for (usize i = f.scheduler.open_description_count(); i < sched::max_open_descriptions; ++i)
    {
        auto reserved = f.scheduler.allocate_description({});
        CHECK(reserved);
    }
    failed = f.operations.open(f.pid);
    CHECK(!failed && failed.status().code() == StatusCode::system_file_limit);
    CHECK(f.service.active_streams() == before);
    for (u16 id = 3; id < sched::max_open_descriptions; ++id)
    {
        if (auto* open = f.scheduler.open_description(id); open && !open->references)
        {
            f.scheduler.discard_description(id);
        }
    }
}

void waiter_copy_and_close()
{
    auto owner = fixture();
    auto& f = *owner;
    const auto fd = f.connected();
    const auto stream = f.stream(fd);
    const auto id = f.description(fd);
    CHECK(f.scheduler.install_descriptor(f.process().resources(), 4, id));
    auto ticket = f.wait(fd);
    CHECK(f.scheduler.open_description(id)->references == 3);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), 4));
    CHECK(!f.waits.observe(ticket) && f.scheduler.open_description(id)->references == 2);
    auto forged = ticket;
    ++forged.generation;
    CHECK(!f.waits.observe(forged) && !f.waits.cancel(forged));
    const std::array payload{std::byte{'a'}, std::byte{'b'}, std::byte{'c'}};
    // The waiter sits in its endpoint's queue: passes without a readiness
    // change evaluate nothing; the segment's edge evaluates it exactly once.
    CHECK(f.waits.stats().queued >= 1 && f.waits.poll() && f.waits.poll());
    const auto evaluated = f.waits.stats().evaluated;
    CHECK(f.waits.poll() && f.waits.stats().evaluated == evaluated);
    CHECK(f.waits.observe(ticket).status().code() == StatusCode::would_block);
    f.ingress(packet(peer, local, 201, 101, tcp_ack, payload), 2);
    CHECK(f.waits.poll());
    CHECK(f.waits.stats().evaluated == evaluated + 1);
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    Copy copy;
    copy.preflight_fail = true;
    CHECK(!f.operations.read(f.pid, fd, 4096, 3, copy));
    CHECK(f.service.readiness(stream).value().readable_bytes == 3);
    CHECK(f.waits.observe(ticket).value().owns_description);
    copy.preflight_fail = false;
    copy.write_fail = true;
    CHECK(!f.operations.read(f.pid, fd, 4096, 3, copy));
    CHECK(f.service.readiness(stream).value().readable_bytes == 3);
    CHECK(f.waits.observe(ticket).value().owns_description);
    copy.write_fail = false;
    auto read = f.operations.read(f.pid, fd, 4096, 3, copy);
    CHECK(read && read.value() == 3);
    CHECK(copy.bytes[0] == payload[0] && copy.bytes[2] == payload[2]);
    CHECK(f.operations.write(f.pid, fd, 4096, copy.bytes.size(), copy).value() == copy.bytes.size());
    CHECK(f.waits.finish(ticket));
    CHECK(!f.waits.finish(ticket) && f.scheduler.open_description(id)->references == 1);
    ticket = f.wait(fd);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd));
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::cancelled);
    CHECK(!f.waits.observe(ticket).value().owns_description && f.service.active_streams() == 0);
    CHECK(!f.scheduler.open_description(id));
    CHECK(f.waits.finish(ticket));
    const auto calls = copy.preflights;
    CHECK(!f.operations.read(f.pid, fd, 4096, 1, copy));
    CHECK(copy.preflights == calls);
}

void waiter_completion_controls()
{
    auto owner = fixture();
    auto& f = *owner;
    const auto fd = f.connected();
    const auto id = f.description(fd);
    sched::idle_window.begin();
    auto ticket = f.wait(fd, tcp::Readiness::read_interest, 20);
    sched::WaitRegistration stale{};
    CHECK(stale.arm(f.pid, 999, ticket.index));
    CHECK(!f.waits.watch(f.stream(fd), stale));
    CHECK(!sched::idle_window.valid() && f.scheduler.earliest_deadline() == 20'000'000);
    sched::idle_window.end();
    std::array<u16, sched::max_processes> due{};
    f.scheduler.expire_deadlines(20'000'000, due);
    CHECK(f.scheduler.wait_pending(ticket) && f.process().leader().probe);
    CHECK(f.service.endpoints().tick(20));
    CHECK(f.waits.poll());
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::timeout);
    CHECK(f.scheduler.open_description(id)->references == 1);
    CHECK(f.waits.finish(ticket));
    ticket = f.wait(fd, tcp::Readiness::read_interest, 21);
    CHECK(f.scheduler.earliest_deadline() == 21'000'000);
    CHECK(f.scheduler.complete_wait(ticket, sched::WaitCompletion::ready));
    CHECK(f.scheduler.earliest_deadline() == ~u64{0});
    CHECK(f.waits.cancel(ticket, sched::WaitCompletion::interrupted));
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(f.waits.observe(ticket).value().owns_description);
    CHECK(f.waits.finish(ticket));
    ticket = f.wait(fd);
    CHECK(f.waits.cancel(ticket, sched::WaitCompletion::interrupted));
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::interrupted);
    CHECK(f.scheduler.open_description(id)->references == 1);
    CHECK(f.waits.finish(ticket));
    ticket = f.wait(fd);
    CHECK(f.scheduler.complete_wait(ticket, sched::WaitCompletion::interrupted));
    CHECK(f.waits.poll());
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::interrupted);
    CHECK(f.waits.finish(ticket));
    ticket = f.wait(fd);
    f.scheduler.open_description(id)->flags |= TcpStreamOperations::nonblock;
    CHECK(f.waits.poll());
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(f.waits.finish(ticket));
    CHECK(f.scheduler.activate(f.pid));
    CHECK(!f.waits.arm(f.pid, fd, tcp::Readiness::read_interest));
    f.scheduler.open_description(id)->flags &= ~TcpStreamOperations::nonblock;
    ticket = f.wait(fd);
    CHECK(f.scheduler.replace_image(f.pid, f.context, {}));
    CHECK(!f.waits.observe(ticket) && f.waits.records() == 0 && f.scheduler.open_description(id)->references == 1);
    ticket = f.wait(fd);
    CHECK(f.scheduler.exit_process(f.pid, 0));
    CHECK(!f.waits.observe(ticket) && f.service.active_streams() == 0 && f.waits.records() == 0);
    CHECK(!f.operations.open(f.pid));
}

void listener_retirement_and_callback_close()
{
    auto owner = fixture();
    auto& f = *owner;
    auto opened = f.operations.open(f.pid);
    CHECK(opened);
    CHECK(f.operations.bind(f.pid, opened.value(), local));
    CHECK(f.operations.listen(f.pid, opened.value(), 2));
    const auto old = f.stream(opened.value());

    struct ClosingIss
    {
        Fixture& fixture;
        i32 fd;

        Result<u32> operator()(tcp::Endpoint, tcp::Endpoint)
        {
            CHECK(fixture.scheduler.close_descriptor(fixture.process().resources(), fd));
            CHECK(fixture.service.pending_closes() == 1);
            return u32{400};
        }
    } closing{f, opened.value()};

    auto syn = packet(peer, local, 300, 0, tcp_syn);
    CHECK(f.service.endpoints().ingest(syn.view(), 1, closing));
    CHECK(!f.service.valid(old) && f.service.active_streams() == 1);
    NativeTcpStreamService replacement{tcp::TableIdentity{next_identity++}};
    CHECK(!f.scheduler.set_native_tcp_service(replacement));
    CHECK(f.service.drain_closes());
    CHECK(f.service.active_streams() == 0);
    CHECK(f.service.endpoints().pools().unaccepted == 0 && f.service.endpoints().pools().listeners == 0);
    opened = f.operations.open(f.pid);
    CHECK(opened);
    CHECK(f.operations.bind(f.pid, opened.value(), local));
    CHECK(f.operations.listen(f.pid, opened.value(), 1));
    auto ticket = f.wait(opened.value(), tcp::Readiness::accept_interest);
    CHECK(f.service.endpoints().retire());
    CHECK(f.waits.poll());
    CHECK(f.waits.observe(ticket));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), opened.value()));
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::cancelled);
    CHECK(f.waits.finish(ticket));
    CHECK(f.service.active_streams() == 0);
}

void service_replacement_preserves_protocol()
{
    NativeTcpStreamService replacement{tcp::TableIdentity{next_identity++}};
    auto owner = fixture();
    auto& f = *owner;
    const auto fd = f.connected();
    const auto handle = f.stream(fd);
    const auto endpoint = *f.service.snapshot(handle).value().endpoint;
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd));
    CHECK(f.service.active_streams() == 0 && f.service.endpoints().pools().retiring == 1);
    CHECK(!f.scheduler.set_native_tcp_service(replacement));
    CHECK(f.service.endpoints().pools().retiring == 1 && !f.service.endpoints().state(endpoint));
    CHECK(f.service.endpoints().retire());
    CHECK(f.scheduler.set_native_tcp_service(replacement));
    CHECK(!replacement.valid(handle));
}

template <abi::linux_user::Profile Profile>
void linux_profile()
{
    using Constants = abi::linux_user::UdpConstants<Profile>;
    auto owner = fixture();
    auto& f = *owner;
    LinuxTcpStreamAdapter<Profile> adapter{f.operations};
    Copy copy;
    auto opened =
        adapter.socket(f.pid, 2, Constants::sock_stream | Constants::sock_nonblock | Constants::sock_cloexec, 6);
    CHECK(opened);
    const auto fd = opened.value();
    auto handle = f.stream(fd);
    CHECK((f.scheduler.open_description(f.description(fd))->flags & TcpStreamOperations::nonblock) != 0);
    CHECK(f.process().fd_table().entry(fd)->close_on_exec);
    CHECK(!adapter.socket(f.pid, 2, Constants::sock_dgram, 6));
    CHECK(!adapter.socket(f.pid, 2, Constants::sock_stream, 17));
    copy.bytes[0] = abi::linux_user::Codec<Profile>::profile.big_endian ? std::byte{0} : std::byte{2};
    copy.bytes[1] = abi::linux_user::Codec<Profile>::profile.big_endian ? std::byte{2} : std::byte{0};
    copy.bytes[2] = std::byte{0x7d};
    copy.bytes[3] = std::byte{0x01};
    for (usize i = 0; i < 4; ++i)
    {
        copy.bytes[4 + i] = std::byte{local.address[i]};
    }
    copy.read_fail = true;
    CHECK(!adapter.bind(f.pid, fd, 4096, 16, copy));
    CHECK(f.service.snapshot(handle).value().local.port == 0);
    copy.read_fail = false;
    CHECK(!adapter.bind(f.pid, fd, 4096, 15, copy));
    CHECK(adapter.bind(f.pid, fd, 4096, 16, copy));
    CHECK(f.service.snapshot(handle).value().local == local);
    CHECK(!adapter.bind(f.pid, fd, abi::linux_user::Codec<Profile>::word_mask - 7, 16, copy));
    CHECK(!adapter.read(f.pid, fd, 4096, abi::linux_user::Codec<Profile>::word_mask, copy));
    CHECK(
        adapter.error_number(StatusCode::unsupported) == Constants::errno_number(abi::linux_user::UdpErrno::e_opnotsupp)
    );
    CHECK(adapter.error_number(StatusCode::would_block) == 11);
    CHECK(adapter.error_number(StatusCode::bad_descriptor) == 9);
    CHECK(adapter.error_number(StatusCode::system_file_limit) == 23);
    CHECK(adapter.error_number(StatusCode::interrupted) == 4);
    // Every status has a number: one without would stop the kernel.
    for (u32 code = 1; code <= static_cast<u32>(StatusCode::connection_refused); ++code)
    {
        CHECK(adapter.error_number(static_cast<StatusCode>(code)) != 0);
    }
    CHECK(
        adapter.error_number(StatusCode::connection_refused)
        == abi::linux_user::tcp_errno_econnrefused[static_cast<usize>(Profile)]
    );
    const std::array<std::pair<StatusCode, abi::linux_user::UdpErrno>, 17> errors{
        {{StatusCode::invalid_argument, abi::linux_user::UdpErrno::e_inval},
         {StatusCode::no_memory, abi::linux_user::UdpErrno::e_nomem},
         {StatusCode::already_exists, abi::linux_user::UdpErrno::e_addrinuse},
         {StatusCode::denied, abi::linux_user::UdpErrno::e_acces},
         {StatusCode::permission, abi::linux_user::UdpErrno::e_acces},
         {StatusCode::unsupported, abi::linux_user::UdpErrno::e_opnotsupp},
         {StatusCode::overflow, abi::linux_user::UdpErrno::e_overflow},
         {StatusCode::would_block, abi::linux_user::UdpErrno::e_again},
         {StatusCode::fault, abi::linux_user::UdpErrno::e_fault},
         {StatusCode::bad_descriptor, abi::linux_user::UdpErrno::e_badf},
         {StatusCode::io_error, abi::linux_user::UdpErrno::e_io},
         {StatusCode::process_file_limit, abi::linux_user::UdpErrno::e_mfile},
         {StatusCode::system_file_limit, abi::linux_user::UdpErrno::e_nfile},
         {StatusCode::not_found, abi::linux_user::UdpErrno::e_netunreach},
         {StatusCode::no_device, abi::linux_user::UdpErrno::e_netdown},
         {StatusCode::not_initialized, abi::linux_user::UdpErrno::e_netdown},
         {StatusCode::busy, abi::linux_user::UdpErrno::e_io}}
    };
    for (const auto& error : errors)
    {
        CHECK(adapter.error_number(error.first) == Constants::errno_number(error.second));
    }
    abi::linux_user::RegisterFile frame{};
    CHECK(adapter.encode_result(frame, Status::unsupported()));
    CHECK(
        abi::linux_user::Codec<Profile>::decode_return(frame).value().error
        == *Constants::errno_number(abi::linux_user::UdpErrno::e_opnotsupp)
    );
    const auto& profile = abi::linux_user::Codec<Profile>::profile;
    const auto error = *Constants::errno_number(abi::linux_user::UdpErrno::e_opnotsupp);
    if (profile.error_convention == abi::linux_user::ErrorConvention::negative)
    {
        CHECK(
            frame.integer[profile.return_register]
            == ((~u64{0} - error + 1) & abi::linux_user::Codec<Profile>::word_mask)
        );
    }
    else
    {
        CHECK(frame.integer[profile.return_register] == error);
    }
    CHECK(adapter.encode_result(frame, Status::not_found()));
    CHECK(
        abi::linux_user::Codec<Profile>::decode_return(frame).value().error
        == *Constants::errno_number(abi::linux_user::UdpErrno::e_netunreach)
    );
}

// AF_INET6 streams keep their socket() family from open, before any bind.
template <abi::linux_user::Profile Profile>
void linux_ipv6_profile()
{
    using Constants = abi::linux_user::UdpConstants<Profile>;
    namespace lu = abi::linux_user;
    constexpr wire::Ipv6 self{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
    constexpr wire::Ipv6 remote{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    constexpr wire::Ipv6 mapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 192, 0, 2, 2};
    constexpr tcp::Endpoint local6{self, 32001}, peer6{remote, 8080};
    auto owner = fixture();
    auto& f = *owner;
    LinuxTcpStreamAdapter<Profile> adapter{f.operations};
    Copy copy;
    auto opened = adapter.socket(f.pid, 10, Constants::sock_stream | Constants::sock_nonblock, 0);
    CHECK(opened);
    const auto fd = opened.value();
    auto handle = f.stream(fd);
    auto state = f.service.snapshot(handle);
    CHECK(
        state && state.value().family == Family::ipv6 && state.value().local.address.v6()
        && state.value().local.address.unspecified()
    );
    CHECK(!adapter.socket(f.pid, 3, Constants::sock_stream, 0));
    const auto record = [&](u16 family, const wire::Ipv6& address, u16 port)
    {
        std::array<u8, 28> bytes{};
        CHECK(lu::Ipv6SocketAddressCodec<Profile>::encode(bytes, {family, port, 0, address, 0}));
        for (usize i = 0; i < bytes.size(); ++i)
        {
            copy.bytes[i] = std::byte{bytes[i]};
        }
    };
    // Short, foreign-family and mapped records leave the stream unbound.
    record(10, self, 32001);
    CHECK(adapter.bind(f.pid, fd, 4096, 16, copy).code() == StatusCode::invalid_argument);
    CHECK(adapter.bind(f.pid, fd, 4096, 23, copy).code() == StatusCode::invalid_argument);
    record(2, self, 32001);
    CHECK(adapter.bind(f.pid, fd, 4096, 28, copy).code() == StatusCode::unsupported);
    record(10, mapped, 32001);
    CHECK(adapter.bind(f.pid, fd, 4096, 28, copy).code() == StatusCode::unsupported);
    CHECK(f.operations.bind(f.pid, fd, local).code() == StatusCode::invalid_argument);
    CHECK(f.service.snapshot(handle).value().local.port == 0);
    record(10, self, 32001);
    CHECK(adapter.bind(f.pid, fd, 4096, 24, copy));
    CHECK(f.service.snapshot(handle).value().local == local6);
    CHECK(f.operations.connect(f.pid, fd, peer, 100, 0).code() == StatusCode::invalid_argument);
    record(2, remote, 8080);
    CHECK(adapter.connect(f.pid, fd, 4096, 28, copy, 100, 0).code() == StatusCode::unsupported);
    record(10, remote, 8080);
    CHECK(adapter.connect(f.pid, fd, 4096, 28, copy, 100, 0));
    auto syn = f.take(0);
    auto ip = wire::ipv6(syn.view());
    CHECK(ip && ip.value().source == self && ip.value().destination == remote);
    auto segment = wire::tcp<wire::Ipv6Family>(ip.value());
    CHECK(segment && segment.value().fields.flags == tcp_syn);
    CHECK(segment.value().fields.destination_port == 8080 && segment.value().fields.sequence == 100);
    Packet ack;
    auto built = wire::build_tcp<wire::Ipv6Family>(
        ack.bytes,
        remote,
        self,
        23,
        64,
        {8080, 32001, 200, 101, static_cast<u8>(tcp_syn | tcp_ack), 4096},
        {},
        {}
    );
    CHECK(built);
    ack.length = built.value();
    f.ingress(ack, 1);
    f.take(1);
    CHECK(f.service.readiness(handle).value().connect_complete);
    CHECK(f.service.endpoints().state(*f.service.snapshot(handle).value().endpoint).value().peer == peer6);
    // An IPv4 stream keeps its IPv4-only record rule for AF_INET6 input.
    auto v4 = adapter.socket(f.pid, 2, Constants::sock_stream, 0);
    CHECK(v4);
    CHECK(f.service.snapshot(f.stream(v4.value())).value().family == Family::ipv4);
    record(10, self, 32002);
    CHECK(adapter.bind(f.pid, v4.value(), 4096, 28, copy).code() == StatusCode::unsupported);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), v4.value()));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd));
}

// An accepted child inherits the listener family.
void ipv6_accept()
{
    constexpr wire::Ipv6 self{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
    constexpr wire::Ipv6 remote{0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    constexpr tcp::Endpoint server{self, 8080}, client{remote, 40000};
    auto owner = fixture();
    auto& f = *owner;
    auto listener = f.operations.open(f.pid, true, false, Family::ipv6);
    CHECK(listener);
    CHECK(f.operations.bind(f.pid, listener.value(), server));
    CHECK(f.operations.listen(f.pid, listener.value(), 2));
    Packet syn;
    auto built =
        wire::build_tcp<wire::Ipv6Family>(syn.bytes, remote, self, 1, 64, {40000, 8080, 10, 0, tcp_syn, 4096}, {}, {});
    CHECK(built);
    syn.length = built.value();
    f.ingress(syn, 0);
    auto reply = f.take(0);
    auto ip = wire::ipv6(reply.view());
    CHECK(ip);
    auto segment = wire::tcp<wire::Ipv6Family>(ip.value());
    CHECK(segment && segment.value().fields.flags == (tcp_syn | tcp_ack));
    Packet ack;
    built = wire::build_tcp<wire::Ipv6Family>(
        ack.bytes,
        remote,
        self,
        2,
        64,
        {40000, 8080, 11, segment.value().fields.sequence + 1, tcp_ack, 4096},
        {},
        {}
    );
    CHECK(built);
    ack.length = built.value();
    f.ingress(ack, 1);
    auto accepted = f.operations.accept(f.pid, listener.value());
    CHECK(accepted);
    auto child = f.service.snapshot(f.stream(accepted.value()));
    CHECK(child && child.value().family == Family::ipv6 && child.value().local == server);
    CHECK(f.service.endpoints().state(*child.value().endpoint).value().peer == client);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), accepted.value()));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), listener.value()));
}

// The socket layer's connect state (__inet_stream_connect) and stored options.
void socket_state_and_options()
{
    auto owner = fixture();
    auto& f = *owner;
    u64 base = f.service.now();
    // A refused attempt is dropped by disconnect: an explicit binding stays,
    // a local endpoint connect chose (inet_autobind) is released, and the
    // stream connects again.
    for (bool automatic : {false, true})
    {
        const tcp::Endpoint mine{local.address, static_cast<u16>(33001 + automatic)};
        auto opened = f.operations.open(f.pid);
        CHECK(opened);
        const auto handle = f.stream(opened.value());
        auto fresh = f.service.snapshot(handle);
        CHECK(fresh);
        CHECK(
            fresh.value().state == TcpSocketState::unconnected && !fresh.value().automatic
            && fresh.value().options == TcpSocketOptions{}
        );
        CHECK(!f.service.mark_connected(handle));
        CHECK(!f.service.disconnect(handle));
        CHECK(f.service.bind(handle, mine, automatic));
        CHECK(f.service.connect(handle, peer, 100, base));
        f.take(base);
        auto started = f.service.snapshot(handle).value();
        CHECK(started.state == TcpSocketState::connecting && started.automatic == automatic && started.endpoint);
        CHECK(!f.service.connect(handle, peer, 100, base));
        f.ingress(packet(peer, mine, 0, 101, wire::tcp_rst | tcp_ack), base + 1);
        CHECK(f.service.endpoints().state(*started.endpoint).value().transport.state == tcp::State::closed);
        CHECK(f.service.disconnect(handle));
        auto dropped = f.service.snapshot(handle).value();
        CHECK(dropped.state == TcpSocketState::unconnected && !dropped.endpoint && !dropped.automatic);
        CHECK(dropped.local == (automatic ? tcp::Endpoint{IpAddress{}, 0} : mine));
        CHECK(!f.service.endpoints().local_reserved(mine).value());
        CHECK(!f.service.endpoints().state(*started.endpoint));
        CHECK(!f.service.disconnect(handle));
        if (automatic)
        {
            CHECK(f.service.bind(handle, mine, true));
        }
        CHECK(f.service.connect(handle, peer, 300, base + 2));
        f.take(base + 2);
        f.ingress(packet(peer, mine, 500, 301, tcp_syn | tcp_ack), base + 3);
        f.take(base + 3);
        CHECK(f.service.mark_connected(handle));
        CHECK(!f.service.mark_connected(handle));
        CHECK(f.service.snapshot(handle).value().state == TcpSocketState::connected);
        CHECK(f.scheduler.close_descriptor(f.process().resources(), opened.value()));
        base = f.service.now();
    }
    // Options are stored per stream; an accepted stream inherits its
    // listener's (sk_clone) and starts connected with an explicit name.
    const tcp::Endpoint server{local.address, 9000}, client{peer.address, 41000};
    auto listener = f.operations.open(f.pid, true);
    CHECK(listener);
    const auto listening = f.stream(listener.value());
    CHECK(f.operations.bind(f.pid, listener.value(), server));
    CHECK(f.operations.listen(f.pid, listener.value(), 2));
    const TcpSocketOptions chosen{true, true, false};
    CHECK(f.service.set_options(listening, chosen) && f.service.snapshot(listening).value().options == chosen);
    CHECK(!f.service.disconnect(listening));
    f.ingress(packet(client, server, 10, 0, tcp_syn), base + 4);
    auto reply = f.take(base + 4);
    auto ip = wire::ipv4(reply.view());
    CHECK(ip);
    auto segment = wire::tcp(ip.value());
    CHECK(segment && segment.value().fields.flags == (tcp_syn | tcp_ack));
    f.ingress(packet(client, server, 11, segment.value().fields.sequence + 1, tcp_ack), base + 5);
    auto accepted = f.operations.accept(f.pid, listener.value());
    CHECK(accepted);
    auto child = f.service.snapshot(f.stream(accepted.value()));
    CHECK(child);
    CHECK(
        child.value().state == TcpSocketState::connected && !child.value().automatic && child.value().options == chosen
    );
    CHECK(
        f.service.set_options(f.stream(accepted.value()), {}) && f.service.snapshot(listening).value().options == chosen
    );
    CHECK(f.scheduler.close_descriptor(f.process().resources(), accepted.value()));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), listener.value()));
    CHECK(!f.service.set_options(listening, chosen));
}

struct Device
{
    std::array<Packet, 8> incoming{}, outgoing{};
    usize first{}, count{}, sent{}, reaps{}, receives{};
    usize credit{8}, completed{};
    bool block_tx{}, fail_tx{}, fail_rx{}, fail_reap{};

    void push(Packet packet)
    {
        CHECK(count < incoming.size());
        incoming[(first + count++) % incoming.size()] = packet;
    }

    Result<NativeUdpTransmitState> reap(usize)
    {
        ++reaps;
        return fail_reap ? Result<NativeUdpTransmitState>{Status::io_error()}
                         : Result<NativeUdpTransmitState>{NativeUdpTransmitState{completed, credit}};
    }

    Result<usize> receive(std::span<std::byte> output)
    {
        ++receives;
        if (fail_rx)
        {
            return Status::io_error();
        }
        if (!count)
        {
            return Status::would_block();
        }
        const auto& packet = incoming[first];
        CHECK(packet.length <= output.size());
        for (usize i = 0; i < packet.length; ++i)
        {
            output[i] = packet.bytes[i];
        }
        const auto length = packet.length;
        first = (first + 1) % incoming.size();
        --count;
        return length;
    }

    Status try_transmit(wire::Bytes frame)
    {
        if (block_tx)
        {
            return Status::would_block();
        }
        if (fail_tx)
        {
            return Status::io_error();
        }
        CHECK(sent < outgoing.size());
        auto& packet = outgoing[sent++];
        packet.length = frame.size();
        for (usize i = 0; i < frame.size(); ++i)
        {
            packet.bytes[i] = frame[i];
        }
        return {};
    }
};

void ethernet_reply_fairness()
{
    for (usize credit : {1, 2})
    {
        auto owner = fixture();
        auto& f = *owner;
        const auto busy = f.connected();
        // A targeted ACK must not restart every normal turn at this writer.
        const tcp::Endpoint writer{local.address, 32003};
        auto writing = f.operations.open(f.pid);
        CHECK(writing && f.operations.bind(f.pid, writing.value(), writer));
        CHECK(f.operations.connect(f.pid, writing.value(), peer, 500, 1));
        f.take(1);
        f.ingress(packet(peer, writer, 600, 501, tcp_syn | tcp_ack), 1);
        f.take(1);
        const tcp::Endpoint other{local.address, 32002};
        auto fd = f.operations.open(f.pid);
        CHECK(fd && f.operations.bind(f.pid, fd.value(), other));
        CHECK(f.operations.connect(f.pid, fd.value(), peer, 300, 1));
        f.take(1);
        f.ingress(packet(peer, other, 400, 301, tcp_syn | tcp_ack), 2);
        f.take(2);
        std::array<std::byte, 1460> data{};
        f.ingress(packet(peer, other, 401, 301, tcp_ack, data), 3);
        std::array<std::byte, 4096> queued{};
        CHECK(f.service.write(f.stream(writing.value()), queued));
        Device device;
        device.credit = credit;
        bool answered{};
        for (u32 pass = 0; pass < 3; ++pass)
        {
            const auto sequence = 201 + 2920 * pass;
            device.push(ethernet(packet(peer, local, sequence, 101, tcp_ack, data)));
            device.push(ethernet(packet(peer, local, sequence + 1460, 101, tcp_ack, data)));
            device.sent = 0;
            CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 43 + pass));
            CHECK(device.sent <= credit);
            for (usize i = 0; i < device.sent; ++i)
            {
                auto ip = wire::ipv4(device.outgoing[i].view().subspan(14));
                CHECK(ip);
                auto segment = wire::tcp(ip.value());
                CHECK(segment);
                if (segment.value().fields.source_port == other.port)
                {
                    CHECK(segment.value().fields.acknowledgment == 1861);
                    answered = true;
                }
            }
            CHECK(f.service.read(f.stream(busy), data).value() == data.size());
            CHECK(f.service.read(f.stream(busy), data).value() == data.size());
        }
        CHECK(answered);
        device.credit = 1;
        device.sent = 0;
        device.push(arp_request());
        device.push(ethernet(packet(peer, local, 8961, 101, tcp_ack, data)));
        device.push(ethernet(packet(peer, local, 10421, 101, tcp_ack, data)));
        CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 46));
        CHECK(device.sent == 1 && wire::ethernet(device.outgoing[0].view()).value().type == wire::ethertype_arp);
    }
}

void ethernet_missing_route()
{
    auto owner = fixture();
    auto& f = *owner;
    const auto good = f.connected();
    const tcp::Endpoint other{local.address, 32002}, remote{{198, 51, 100, 1}, 8080};
    auto fd = f.operations.open(f.pid);
    CHECK(fd && f.operations.bind(f.pid, fd.value(), other));
    CHECK(f.operations.connect(f.pid, fd.value(), remote, 300, 1));
    f.take(1);
    f.ingress(packet(remote, other, 400, 301, tcp_syn | tcp_ack), 2);
    f.take(2);
    CHECK(f.nic.remove_route4({}, 0, {}, {}));
    std::array<std::byte, 1> byte{};
    Device device;
    device.credit = 2;
    for (u32 pass = 0; pass < 3; ++pass)
    {
        CHECK(f.service.write(f.stream(good), byte));
        device.push(ethernet(packet(remote, other, 401 + pass, 301, tcp_ack, byte)));
        device.push(ethernet(packet(remote, other, 401 + pass, 301, tcp_ack, byte)));
        CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 3 + pass * 2000));
        CHECK(f.nic.stats().no_route == pass + 1);
        CHECK(device.sent == pass + 1);
        auto ip = wire::ipv4(device.outgoing[pass].view().subspan(14));
        CHECK(ip && ip.value().destination == peer.address.ipv4());
        f.ingress(packet(peer, local, 201, 102 + pass, tcp_ack), 3 + pass * 2000);
    }
}

u32 initial_window(u32 mss)
{
    return std::min(4 * mss, std::max(2 * mss, 4380u));
}

// Compare the wire with a byte counter and one FIN in each direction.
void ethernet_small_mtu()
{
    u32 seed = 913;
    const auto draw = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    for (unsigned run = 0; run < 64; ++run)
    {
        const u16 mtu = run == 0 ? 1280 : run == 1 ? 576 : 576 + draw() % 924;
        auto owner = std::make_unique<Fixture>(false, mtu);
        auto& f = *owner;
        Device device;
        const auto poll = [&](u64 now)
        {
            device.sent = 0;
            CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, now));
        };
        const auto segment = [&](usize i)
        {
            CHECK(i < device.sent);
            auto ip = wire::ipv4(device.outgoing[i].view().subspan(14));
            CHECK(ip && device.outgoing[i].length <= mtu + 14u);
            return wire::tcp(ip.value()).value();
        };
        auto fd = f.operations.open(f.pid);
        CHECK(fd && f.operations.bind(f.pid, fd.value(), local));
        CHECK(f.operations.connect(f.pid, fd.value(), peer, 100, 0));
        poll(0);
        CHECK(segment(0).options.size() == 12 && wire::be16(segment(0).options, 2) == mtu - 40u);
        const std::array mss{std::byte{2}, std::byte{4}, std::byte{5}, std::byte{180}};
        device.push(ethernet(packet(peer, local, 200, 101, tcp_syn | tcp_ack, {}, mss)));
        poll(1);
        const auto handle = f.stream(fd.value());
        const auto endpoint = *f.service.snapshot(handle).value().endpoint;
        const u32 size = 1460 + draw() % 1500;
        std::array<std::byte, 3000> data{};
        CHECK(f.service.write(handle, wire::Bytes{data}.first(size)).value() == size);
        device.push(ethernet(packet(peer, local, 201, 101, tcp_ack, wire::Bytes{data}.first(1))));
        poll(2);
        const u32 limit = mtu - 40;
        const u32 flight = std::min({size, 4096u, initial_window(limit)});
        u32 sent{};
        for (usize i = 0; i < device.sent; ++i)
        {
            auto s = segment(i);
            CHECK(s.fields.sequence == 101 + sent && s.fields.acknowledgment == 202);
            CHECK(sent < flight && s.payload.size() == std::min(flight - sent, limit));
            sent += s.payload.size();
        }
        CHECK(sent == flight && device.sent == (flight + limit - 1) / limit);
        poll(3);
        CHECK(!device.sent);
        // Lose the ACK. A retry must fit even after a temporary route loss.
        const bool down = draw() & 1;
        if (down)
        {
            CHECK(f.nic.set_up(false));
            poll(1002);
            CHECK(!device.sent && f.nic.set_up(true));
        }
        poll(1003);
        CHECK(device.sent == 1 && segment(0).fields.sequence == 101 && segment(0).payload.size() == limit);
        poll(1003);
        CHECK(!device.sent);
        const u64 late = 1004 + draw() % 900;
        if (sent < size)
        {
            device.push(ethernet(packet(peer, local, 202, 101 + sent, tcp_ack)));
            poll(late);
            for (usize i = 0; i < device.sent; ++i)
            {
                auto s = segment(i);
                CHECK(s.fields.sequence == 101 + sent && s.payload.size() == std::min(size - sent, limit));
                sent += s.payload.size();
            }
            CHECK(sent == size);
        }
        const bool peer_first = draw() & 1;
        if (!peer_first)
        {
            CHECK(f.service.shutdown_write(handle));
            device.push(ethernet(packet(peer, local, 202, 101 + sent, tcp_ack)));
            poll(late);
            CHECK(segment(0).fields.flags & wire::tcp_fin);
            CHECK(segment(0).fields.sequence == 101 + sent);
        }
        device.push(ethernet(packet(peer, local, 202, 101 + sent, tcp_ack | wire::tcp_fin)));
        poll(late + 1);
        CHECK(segment(0).fields.acknowledgment == 203);
        if (peer_first)
        {
            CHECK(f.service.shutdown_write(handle));
            poll(late + 1);
            CHECK(segment(0).fields.flags & wire::tcp_fin);
            CHECK(segment(0).fields.sequence == 101 + sent);
        }
        device.push(ethernet(packet(peer, local, 203, 102 + sent, tcp_ack)));
        poll(late + 2);
        const auto state = f.service.endpoints().state(endpoint).value().transport;
        CHECK(state.failure == tcp::Failure::none && !state.send_buffered && state.eof);
        CHECK(state.state == (peer_first ? tcp::State::closed : tcp::State::time_wait));
    }
}

Packet router_mtu(u16 mtu)
{
    Packet frame;
    std::array<std::byte, 16> body{};
    body[8] = std::byte{5};
    body[9] = std::byte{1};
    wire::be16(body, 14, mtu);
    auto ip = wire::build_icmp<wire::Ipv6Family>(
        std::span{frame.bytes}.subspan(14),
        wire::link_local_from_mac(link.peer_mac),
        wire::all_nodes,
        255,
        0,
        wire::icmpv6::router_advertisement,
        0,
        0,
        body
    );
    CHECK(ip);
    auto built = wire::build_ethernet(
        frame.bytes,
        wire::multicast_mac(wire::all_nodes),
        link.peer_mac,
        wire::ethertype_ipv6,
        ip.value()
    );
    CHECK(built);
    frame.length = built.value();
    return frame;
}

// Hold device credit at zero and count every packet the table offers before an ACK.
template <wire::AddressFamily IP>
void interface_mss(typename IP::Address self, typename IP::Address remote, u16 mtu, bool passive, u16 peer_limit)
{
    constexpr bool v6 = IP::version == 6;
    const tcp::Endpoint here{self, 32001}, there{remote, 8080};
    const u32 offered = (here.address.loopback() ? 1500 : mtu) - (v6 ? 60 : 40);
    const u32 mss = std::min<u32>(offered, peer_limit);
    auto owner = std::make_unique<Fixture>(v6, mtu);
    auto& f = *owner;
    auto& table = f.service.endpoints();
    Device device;
    device.credit = 0;
    const auto poll = [&](u64 now) { CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, now)); };
    poll(0);
    const auto ingress = [&](u32 seq, u32 ack, u8 flags, u64 now, wire::Bytes data = {})
    {
        Packet p;
        std::array options{std::byte{2}, std::byte{4}, std::byte{}, std::byte{}};
        wire::be16(options, 2, peer_limit);
        auto n = wire::build_tcp<IP>(
            p.bytes,
            remote,
            self,
            1,
            64,
            {there.port, here.port, seq, ack, flags, 8192},
            flags & tcp_syn ? wire::Bytes{options} : wire::Bytes{},
            data
        );
        CHECK(n);
        p.length = n.value();
        f.ingress(p, now);
    };
    const auto parse = [](const Packet& p)
    {
        auto ip = IP::parse(p.view());
        CHECK(ip);
        auto s = wire::tcp<IP>(ip.value());
        CHECK(s);
        return s.value();
    };
    const auto quiet = [&](u64 now)
    {
        Packet p;
        auto plan = table.prepare(p.bytes, now);
        CHECK(plan && !plan.value());
    };
    constexpr u32 capacity = 16384;
    const tcp::BufferSizes fixed{capacity, capacity};
    auto opened = passive ? table.listen(here, 1, 0, false, fixed) : table.connect(here, there, 700, 0, 0, fixed);
    CHECK(opened);
    if (passive)
    {
        ingress(200, 0, tcp_syn, 0);
    }
    auto syn = f.take(0);
    const auto options = parse(syn).options;
    CHECK(options.size() == (passive ? 4 : 12) && wire::be16(options, 2) == offered);
    ingress(passive ? 201 : 200, 701, passive ? tcp_ack : tcp_syn | tcp_ack, 1);
    if (!passive)
    {
        f.take(1);
    }
    auto handle = passive ? table.accept(opened.value()) : opened;
    CHECK(handle);
    const auto state = [&] { return table.state(handle.value()).value().transport; };
    CHECK(state().peer_mss == peer_limit && state().congestion_window == initial_window(mss));
    std::array<std::byte, 8192> data{};
    // Count full segments independently of the peer's send limit.
    u32 received{};
    bool delayed{};
    while (received < capacity)
    {
        const u32 n = std::min(offered, capacity - received);
        ingress(201 + received, 701, tcp_ack, 1, wire::Bytes{data}.first(n));
        received += n;
        delayed = !here.address.loopback() && !delayed && n == offered && capacity - received >= offered;
        if (delayed)
        {
            quiet(1);
        }
        else
        {
            auto reply = f.take(1);
            auto fields = parse(reply).fields;
            CHECK(fields.acknowledgment == 201 + received && fields.window == capacity - received);
        }
    }
    CHECK(!state().receive_window);
    const bool shrink = v6 && mtu == 1500 && passive;
    const u32 threshold = shrink ? 1220 : offered;
    CHECK(table.read(handle.value(), std::span{data}.first(threshold - 1)).value() == threshold - 1);
    quiet(1);
    ingress(201 + received, 701, tcp_ack, 1, wire::Bytes{data}.first(1));
    CHECK(!parse(f.take(1)).fields.window);
    CHECK(table.read(handle.value(), std::span{data}.first(1)).value() == 1);
    if (shrink)
    {
        // The smaller MTU alone makes already freed space useful.
        quiet(1);
        device.push(router_mtu(1280));
        poll(1);
    }
    CHECK(state().receive_window == threshold);
    CHECK(parse(f.take(1)).fields.window == threshold);
    quiet(1);
    if (shrink)
    {
        device.push(router_mtu(1500));
        poll(1);
    }
    CHECK(table.write(handle.value(), data).value() == data.size());
    const auto flight = [&](u64 now, u32 bytes, u32 limit)
    {
        u32 sent{}, packets{};
        while (sent < bytes)
        {
            auto p = f.take(now);
            auto s = parse(p);
            CHECK(s.fields.sequence == 701 + sent && s.payload.size() == std::min(bytes - sent, limit));
            sent += s.payload.size();
            ++packets;
        }
        quiet(now);
        CHECK(packets == (bytes + limit - 1) / limit && state().in_flight == bytes);
    };
    flight(2, initial_window(mss), mss);
    flight(1002, mss, mss);
    CHECK(state().retransmissions == 1 && state().congestion_window == mss);
    if (v6 && mtu == 1500)
    {
        device.push(router_mtu(1280));
        poll(1003);
        const u32 smaller = std::min(mss, 1220u);
        CHECK(f.nic.ipv6_mtu() == 1280 && state().congestion_window == smaller);
        flight(3002, smaller, smaller);
        // Learn a path limit hidden by the link, then raise the link MTU.
        auto learned = table.icmp_error(here, there, {wire::IcmpErrorKind::mtu, false, 1400}, 701, 3003);
        CHECK(learned && learned.value());
        device.push(router_mtu(1500));
        poll(3004);
        CHECK(f.nic.ipv6_mtu() == 1500 && state().peer_mss == peer_limit);
        quiet(3004);
        // Two timeouts without an answer: the third try uses the base size of
        // the family, in case the path drops its size reports.
        const auto raised = std::min(mss, 1220u);
        flight(7002, raised, raised);
        // The path-sized segment is short after the local MTU rises.
        CHECK(table.read(handle.value(), data).value() == data.size());
        CHECK(parse(f.take(7002)).fields.window == threshold + data.size());
        ingress(201 + received, 701, tcp_ack, 7002, wire::Bytes{data}.first(1340));
        received += 1340;
        CHECK(parse(f.take(7002)).fields.acknowledgment == 201 + received);
        ingress(201 + received, 701 + initial_window(mss), tcp_ack, 7003);
        auto p = f.take(7003);
        CHECK(parse(p).payload.size() == raised);
    }
}

void interface_limits()
{
    for (u16 mtu : {576, 1280, 1500})
    {
        for (bool passive : {false, true})
        {
            for (u16 peer_limit : {400, 1460})
            {
                interface_mss<wire::Ipv4Family>(link.local_ip, link.peer_ip, mtu, passive, peer_limit);
                interface_mss<wire::Ipv4Family>({127, 0, 0, 1}, {127, 0, 0, 2}, mtu, passive, peer_limit);
                interface_mss<wire::Ipv6Family>(
                    wire::link_local_from_mac(link.local_mac),
                    wire::link_local_from_mac(link.peer_mac),
                    mtu,
                    passive,
                    peer_limit
                );
            }
        }
    }
}

void ethernet_unsent_ack()
{
    auto owner = fixture();
    auto& f = *owner;
    const auto fd = f.connected();
    Device device;
    std::array<std::byte, 1> data{};
    f.ingress(packet(peer, local, 201, 101, tcp_ack, data), 2);
    CHECK(f.nic.set_up(false));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2));
    CHECK(!device.sent && !f.service.endpoints().prepared());
    CHECK(f.nic.set_up(true));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 3));
    CHECK(device.sent == 1);
    auto ip = wire::ipv4(device.outgoing[0].view().subspan(14));
    CHECK(ip && wire::tcp(ip.value()).value().fields.acknowledgment == 202);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd));
}

void solicitation_under_load()
{
    auto owner = fixture();
    auto& f = *owner;
    Device device;
    const wire::Ipv4 target{192, 0, 2, 8};
    CHECK(f.nic.ping<wire::Ipv4Family>(target, 1, 1, {}));
    for (u32 i = 0; i < 3; ++i)
    {
        device.sent = 0;
        for (usize j = 0; j < f.nic.control_capacity; ++j)
        {
            device.push(arp_request());
        }
        CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, i * 1000));
        CHECK(device.sent == f.nic.control_capacity);
        auto eth = wire::ethernet(device.outgoing[0].view());
        CHECK(eth && eth.value().type == wire::ethertype_arp);
        auto request = wire::arp(eth.value().payload);
        CHECK(request && request.value().operation == 1 && request.value().target_ip == target);
    }
}

void dad_receive_backlog()
{
    auto owner = std::make_unique<Fixture>(true);
    auto& f = *owner;
    Device device;
    const auto address = wire::link_local_from_mac(link.local_mac);
    auto poll = [&](u64 now, bool event = true)
    {
        CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, now, {event}));
        CHECK(!f.nic.local(address));
    };
    poll(0);
    CHECK(device.sent == 1);
    poll(500);
    poll(1000);
    poll(1500, false);
    CHECK(f.executor.state().receive_backlog);
    for (usize i = 0; i < f.executor.budget; ++i)
    {
        device.push(ethernet(packet(peer, local, 0, 0, tcp_ack), true));
    }
    poll(1500);
    CHECK(f.executor.state().receive_backlog);
    Packet conflict;
    auto built = wire::build_neighbor_advertisement(
        std::span{conflict.bytes}.subspan(14),
        address,
        wire::all_nodes,
        address,
        false,
        false,
        true,
        link.peer_mac
    );
    CHECK(built);
    auto size = wire::build_ethernet(
        conflict.bytes,
        wire::multicast_mac(wire::all_nodes),
        link.peer_mac,
        wire::ethertype_ipv6,
        built.value()
    );
    CHECK(size);
    conflict.length = size.value();
    device.push(conflict);
    poll(1501);
    CHECK(f.nic.stats().dad_conflicts == 1 && !f.executor.state().receive_backlog);
}

void ethernet_ack_batch()
{
    auto owner = fixture();
    auto& f = *owner;
    const auto fd = f.connected();
    Device device;
    const std::array<std::byte, 1460> data{};
    const auto push = [&](u32 seq) { device.push(ethernet(packet(peer, local, seq, 101, tcp_ack, data))); };
    const auto poll = [&]
    {
        CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2));
        CHECK(!f.service.endpoints().prepared());
    };
    const auto ack = [&](usize index)
    {
        auto ip = wire::ipv4(device.outgoing[index].view().subspan(14));
        CHECK(ip);
        auto segment = wire::tcp(ip.value());
        CHECK(segment && segment.value().payload.empty());
        return segment.value().fields.acknowledgment;
    };
    for (u32 i = 0; i < 4; ++i)
    {
        push(201 + i * data.size());
    }
    poll();
    CHECK(device.sent == 2 && ack(0) == 3121 && ack(1) == 6041);
    // One hole, then a partial and a complete fill in the same device pass.
    push(8961);
    push(6041);
    push(7501);
    poll();
    CHECK(device.sent == 5 && ack(2) == 6041 && ack(3) == 7501 && ack(4) == 10421);
    device.block_tx = true;
    push(10421);
    push(11881);
    poll();
    CHECK(device.sent == 5);
    device.block_tx = false;
    poll();
    CHECK(device.sent == 6 && ack(5) == 13341);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd));
}

void ethernet_integration()
{
    auto owner = fixture();
    auto& f = *owner;
    Device device;
    auto fd = f.operations.open(f.pid);
    CHECK(fd);
    CHECK(f.operations.bind(f.pid, fd.value(), local));
    CHECK(f.operations.connect(f.pid, fd.value(), peer, 100, 0));
    auto ticket = f.wait(fd.value(), tcp::Readiness::connect_interest);
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 0));
    CHECK(device.sent == 1);
    auto eth = wire::ethernet(device.outgoing[0].view());
    CHECK(eth && eth.value().source == link.local_mac);
    auto ip = wire::ipv4(eth.value().payload);
    CHECK(ip && wire::tcp(ip.value()).value().fields.flags == tcp_syn);
    device.push(ethernet(packet(peer, local, 200, 101, tcp_syn | tcp_ack), true));
    device.push(ethernet(packet(peer, local, 200, 101, tcp_syn | tcp_ack)));
    auto udp_socket = f.udp.open();
    CHECK(udp_socket);
    CHECK(f.udp.bind(udp_socket.value(), local.address, 42000));
    NativeUdpService peer_udp;
    CHECK(peer_udp.configure({link.peer_mac, link.local_mac, link.peer_ip, link.local_ip}));
    auto peer_socket = peer_udp.open();
    CHECK(peer_socket);
    CHECK(peer_udp.bind(peer_socket.value(), peer.address, 43000));
    const std::array payload{std::byte{'x'}, std::byte{'y'}};
    Packet udp;
    auto datagram = peer_udp.build_datagram(peer_socket.value(), local.address, 42000, payload, udp.bytes);
    CHECK(datagram);
    udp.length = datagram.value();
    device.push(udp);
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 1));
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(f.waits.finish(ticket));
    CHECK(
        f.executor.state().tcp_received == 1 && f.executor.state().udp_received == 1 && f.executor.state().dropped == 1
    );
    CHECK(f.udp.peek(udp_socket.value()).value().payload.size() == 2);
    CHECK(f.udp.consume(udp_socket.value()));
    ticket = f.wait(fd.value());
    device.push(ethernet(packet(peer, local, 201, 101, tcp_ack, payload)));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2));
    CHECK(f.waits.observe(ticket));
    Copy copy;
    auto read = f.operations.read(f.pid, fd.value(), 4096, 2, copy);
    CHECK(read && read.value() == 2);
    CHECK(f.waits.finish(ticket));
    ticket = f.wait(fd.value());
    copy.bytes[0] = std::byte{'z'};
    CHECK(f.operations.write(f.pid, fd.value(), 4096, 1, copy));
    device.fail_tx = true;
    CHECK(!f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 3));
    CHECK(f.executor.state().retired && !f.service.endpoints().pools().prepared);
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(f.waits.finish(ticket));
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd.value()));
    CHECK(f.udp.close(udp_socket.value()));
}

// A quiet pass leaves the TX ledger and RX queue alone; a
// device pass credits the waiters its frames made ready with its source and
// reports a backlog when it stopped at the receive budget.
void ethernet_link_passes()
{
    auto owner = fixture();
    auto& f = *owner;
    Device device;
    const LinkPass idle{false, sched::WakeSource::interrupt}, irq{true, sched::WakeSource::interrupt};
    auto fd = f.operations.open(f.pid);
    CHECK(fd);
    CHECK(f.operations.bind(f.pid, fd.value(), local));
    CHECK(f.operations.connect(f.pid, fd.value(), peer, 100, 0));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 0, irq));
    CHECK(device.sent == 1);
    CHECK(device.reaps == 1 && device.receives == 1);
    auto ticket = f.wait(fd.value(), tcp::Readiness::connect_interest);
    device.push(ethernet(packet(peer, local, 200, 101, tcp_syn | tcp_ack)));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 1, idle));
    CHECK(device.reaps == 1 && device.receives == 1 && device.count == 1);
    CHECK(f.waits.observe(ticket).status().code() == StatusCode::would_block);
    const auto interrupt_wakes = f.scheduler.wakes(sched::WakeSource::interrupt);
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2, irq));
    CHECK(device.count == 0);
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(
        f.scheduler.find_thread(ticket.owner, ticket.thread)->wait_registration.source() == sched::WakeSource::interrupt
    );
    CHECK(f.scheduler.wakes(sched::WakeSource::interrupt) == interrupt_wakes + 1);
    CHECK(f.waits.finish(ticket));
    CHECK(!f.executor.state().receive_backlog);

    // A TX-only pass services a pending edge without reading the RX queue.
    ticket = f.wait(fd.value());
    const auto receives = device.receives;
    const auto reaps = device.reaps;
    f.ingress(packet(peer, local, 201, 101, tcp_ack, std::array{std::byte{'x'}}), 2);
    const LinkPass recovery{false, sched::WakeSource::interrupt, true};
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2, recovery));
    CHECK(device.reaps == reaps + 1 && device.receives == receives);
    CHECK(f.scheduler.find_thread(ticket.owner, ticket.thread)->wait_registration.source() == sched::WakeSource::poll);
    CHECK(f.waits.finish(ticket));
    for (usize i = 0; i < NativeTcpEthernetExecutor::budget; ++i)
    {
        device.push(arp_request());
    }
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 3, irq));
    CHECK(device.count == 0 && f.executor.state().receive_backlog);
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 4, idle));
    CHECK(!f.executor.state().receive_backlog);
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 5, irq));
    CHECK(!f.executor.state().receive_backlog);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd.value()));
}

void ethernet_failure_controls()
{
    for (usize control = 0; control < 4; ++control)
    {
        auto owner = fixture();
        auto& f = *owner;
        Device device;
        if (control == 0)
        {
            device.completed = 9;
        }
        if (control == 1)
        {
            device.credit = 9;
        }
        if (control == 2)
        {
            device.fail_rx = true;
        }
        if (control == 3)
        {
            device.fail_reap = true;
        }
        CHECK(!f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 0));
        CHECK(f.executor.state().retired);
    }
    auto owner = fixture();
    auto& f = *owner;
    Device device;
    device.credit = 0;
    for (usize i = 0; i < NativeTcpEthernetExecutor::control_capacity + 1; ++i)
    {
        device.push(arp_request());
    }
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 10));
    CHECK(
        f.executor.state().controls == 4 && f.executor.state().dropped_control == 1 && f.executor.state().dropped == 0
    );
    const auto calls = device.reaps;
    CHECK(!f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 9));
    CHECK(device.reaps == calls && !f.executor.state().retired);
    device.credit = 8;
    device.block_tx = true;
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 10));
    CHECK(f.executor.state().controls == 4 && device.sent == 0);
    device.block_tx = false;
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 11));
    CHECK(device.sent == 4 && f.executor.state().controls == 0);
    for (usize i = 0; i < 4; ++i)
    {
        auto eth = wire::ethernet(device.outgoing[i].view());
        CHECK(eth && wire::arp(eth.value().payload).value().operation == 2);
    }
}

// The gateway reports a frame we sent as unreachable; the error quotes its IP packet.
Packet icmp_unreachable(const Packet& sent, u8 code)
{
    Packet ip;
    auto built = wire::build_icmp_error<wire::Ipv4Family>(
        ip.bytes,
        peer.address.ipv4(),
        local.address.ipv4(),
        9,
        wire::icmpv4::unreachable,
        code,
        0,
        sent.view().subspan(14)
    );
    CHECK(built);
    ip.length = built.value();
    return ethernet(ip);
}

// ICMP errors reach the TCP connection or UDP socket their quote names and
// wake its waiters; a quote of a segment never sent is dropped.
void ethernet_icmp_errors()
{
    auto owner = fixture();
    auto& f = *owner;
    Device device;
    auto fd = f.operations.open(f.pid);
    CHECK(fd);
    CHECK(f.operations.bind(f.pid, fd.value(), local));
    CHECK(f.operations.connect(f.pid, fd.value(), peer, 100, 0));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 0));
    CHECK(device.sent == 1);
    auto ticket = f.wait(fd.value(), tcp::Readiness::connect_interest);
    device.push(icmp_unreachable(ethernet(packet(local, peer, 5000, 0, tcp_syn)), wire::icmpv4::port_unreachable));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 1));
    CHECK(f.executor.state().icmp_errors == 0 && f.executor.state().dropped == 1);
    CHECK(f.waits.observe(ticket).status().code() == StatusCode::would_block);
    // Sent to the subnet broadcast address, the same error is ignored (Linux icmp_rcv).
    {
        Packet ip;
        auto built = wire::build_icmp_error<wire::Ipv4Family>(
            ip.bytes,
            peer.address.ipv4(),
            wire::Ipv4{192, 0, 2, 255},
            9,
            wire::icmpv4::unreachable,
            wire::icmpv4::port_unreachable,
            0,
            device.outgoing[0].view().subspan(14)
        );
        CHECK(built);
        ip.length = built.value();
        device.push(ethernet(ip));
    }
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2));
    CHECK(f.executor.state().icmp_errors == 0 && f.executor.state().dropped == 2);
    CHECK(f.waits.observe(ticket).status().code() == StatusCode::would_block);
    device.push(icmp_unreachable(device.outgoing[0], wire::icmpv4::port_unreachable));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 2));
    CHECK(f.executor.state().icmp_errors == 1 && f.executor.state().dropped == 2);
    CHECK(f.waits.observe(ticket).value().completion == sched::WaitCompletion::ready);
    CHECK(f.waits.finish(ticket));
    auto ready = f.service.readiness(f.stream(fd.value()));
    CHECK(ready && ready.value().error);
    auto state = f.service.endpoints().state(ready.value().handle);
    CHECK(state && state.value().transport.failure == tcp::Failure::refused);
    CHECK(f.scheduler.close_descriptor(f.process().resources(), fd.value()));
    // A connected UDP socket learns that its peer refused a datagram.
    auto socket = f.udp.open();
    CHECK(socket);
    CHECK(f.udp.connect(socket.value(), peer.address, 43000));
    const std::array payload{std::byte{'q'}};
    Packet sent;
    auto built = f.udp.build_datagram(socket.value(), peer.address, 43000, payload, sent.bytes);
    CHECK(built && built.value());
    sent.length = built.value();
    device.push(icmp_unreachable(sent, wire::icmpv4::port_unreachable));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 3));
    CHECK(f.executor.state().icmp_errors == 2 && f.udp.readiness(socket.value()).value().error);
    // Host unreachable is soft for UDP: nothing is kept.
    CHECK(f.udp.take_error(socket.value()).code() == StatusCode::connection_refused);
    device.push(icmp_unreachable(sent, wire::icmpv4::host_unreachable));
    CHECK(f.executor.poll(f.service, f.udp, f.waits, device, f.iss, 4));
    CHECK(f.executor.state().icmp_errors == 2 && !f.udp.readiness(socket.value()).value().error);
    CHECK(f.udp.close(socket.value()));
}
} // namespace

int main()
{
    descriptor_lifecycle();
    capacity_and_publication();
    waiter_copy_and_close();
    waiter_completion_controls();
    listener_retirement_and_callback_close();
    service_replacement_preserves_protocol();
    linux_profile<abi::linux_user::Profile::i386>();
    linux_profile<abi::linux_user::Profile::x86_64>();
    linux_profile<abi::linux_user::Profile::aarch64>();
    linux_profile<abi::linux_user::Profile::arm32>();
    linux_profile<abi::linux_user::Profile::rv64>();
    linux_profile<abi::linux_user::Profile::rv32>();
    linux_profile<abi::linux_user::Profile::loongarch64>();
    linux_profile<abi::linux_user::Profile::mips>();
    linux_profile<abi::linux_user::Profile::mips64>();
    linux_profile<abi::linux_user::Profile::ppc>();
    linux_ipv6_profile<abi::linux_user::Profile::i386>();
    linux_ipv6_profile<abi::linux_user::Profile::x86_64>();
    linux_ipv6_profile<abi::linux_user::Profile::aarch64>();
    linux_ipv6_profile<abi::linux_user::Profile::arm32>();
    linux_ipv6_profile<abi::linux_user::Profile::rv64>();
    linux_ipv6_profile<abi::linux_user::Profile::rv32>();
    linux_ipv6_profile<abi::linux_user::Profile::loongarch64>();
    linux_ipv6_profile<abi::linux_user::Profile::mips>();
    linux_ipv6_profile<abi::linux_user::Profile::mips64>();
    linux_ipv6_profile<abi::linux_user::Profile::ppc>();
    ipv6_accept();
    socket_state_and_options();
    ethernet_reply_fairness();
    ethernet_missing_route();
    ethernet_small_mtu();
    interface_limits();
    ethernet_unsent_ack();
    solicitation_under_load();
    dad_receive_backlog();
    ethernet_ack_batch();
    ethernet_integration();
    ethernet_link_passes();
    ethernet_failure_controls();
    ethernet_icmp_errors();
    std::printf(
        "TCP_STREAMS_HOSTED_PASS checks=%zu real_scheduler=1 guest_execution=0 socket_execution=0 nic_execution=0\n",
        checks
    );
}
