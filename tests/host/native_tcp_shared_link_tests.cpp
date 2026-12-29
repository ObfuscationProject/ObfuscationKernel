// Actual Kernel poll, scheduler waits and captured native UDP continuation.
// The trap, user mappings, clock and NIC are explicit hosted models.
#define OK_SYSCALL_ORIGIN_MODEL 1
#include "hosted_extension.hpp"
#include "native_udp_receive_model.hpp"
#include "tcp_test_storage.hpp"

#include <memory>
#include <source_location>

namespace
{
usize checks{};

void expect(bool value, std::source_location where = std::source_location::current())
{
    ++checks;
    if (!value)
    {
        std::fprintf(stderr, "NATIVE_TCP_SHARED_LINK_FAIL line=%u checks=%zu\n", where.line(), checks);
        std::abort();
    }
}

constexpr net::NativeUdpLink
    link{{2, 0x11, 0x22, 0x33, 0x44, 0x55}, {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}, {192, 0, 2, 2}, {192, 0, 2, 1}};

class Link final : public HostedExtension
{
public:
    Result<net::InterfaceConfig> network_interface(Kernel&) override
    {
        return net::InterfaceConfig{
            link.local_mac,
            1500,
            net::Ipv4Configuration{link.local_ip, 24, link.peer_ip, link.peer_mac},
            false
        };
    }

    Result<net::NativeUdpTransmitState> network_poll_transmit(Kernel&, usize budget) override
    {
        ++reaps;
        if (limited && returned)
        {
            credit = returned;
            returned = 0;
        }
        expect(budget == net::NativeTcpEthernetExecutor::budget);
        return failure == StatusCode::ok
                   ? Result<net::NativeUdpTransmitState>{net::NativeUdpTransmitState{0, credit, plugged}}
                   : Result<net::NativeUdpTransmitState>{Status{failure, "hosted original NIC failure"}};
    }

    Result<usize> network_receive(Kernel&, std::span<std::byte>) override
    {
        ++receives;
        return Status::would_block();
    }

    Status network_try_transmit(Kernel&, std::span<const std::byte> frame) override
    {
        if (!credit)
        {
            return Status::would_block();
        }
        if (limited)
        {
            --credit;
        }
        auto eth = net::wire::ethernet(frame);
        CHECK(eth);
        if (eth.value().type == net::wire::ethertype_arp)
        {
            ++arp;
        }
        ++submissions;
        return {};
    }

    [[nodiscard]] usize calls() const
    {
        return reaps + receives + submissions;
    }

    bool limited{}, plugged{true};
    usize returned{};
    usize arp{}, credit{8}, reaps{}, receives{}, submissions{};
    StatusCode failure{StatusCode::ok};
};

struct Group
{
    sched::ProcessId pid{};
};

Group create(Kernel& kernel)
{
    auto made = kernel.scheduler().create_user_process(
        "shared-link-host",
        kernel.arch().make_user_context({hw::user_begin, hw::user_begin + 4096})
    );
    CHECK(made);
    auto* process = kernel.scheduler().find(made.value());
    CHECK(process);
    process->resources().personality = sched::UserPersonality::native;
    process->resources().native_space = {0x100000 + made.value() * 4096, static_cast<u32>(made.value() % 16), 1};
    auto& thread = process->leader();
    CHECK(native::prepare_native_thread(thread));
    thread.native_active = true;
    CHECK(kernel.scheduler().set_runnable(made.value()));
    CHECK(kernel.scheduler().activate_thread(made.value(), made.value()));
    CHECK(kernel.posix().activate(made.value()));
    native::runtime_kernel = &kernel;
    native::started = true;
    return {made.value()};
}

void select(Kernel& kernel, Group group)
{
    CHECK(kernel.scheduler().activate_thread(group.pid, group.pid));
    CHECK(kernel.posix().activate(group.pid));
}

void retire(Kernel& kernel, Group group)
{
    native::release_process(kernel, group.pid);
    CHECK(kernel.scheduler().exit_process(group.pid, 0));
    CHECK(kernel.scheduler().reap_orphans());
    expect(native::runtime_status().ok());
}

void terminal(Kernel& kernel, StatusCode cause)
{
    const auto common = kernel.native_ethernet_executor().state();
    const auto observer = kernel.native_udp_executor().state();
    expect(common.retired && common.credit == 0 && common.controls == 0 && common.cause == cause);
    expect(observer.failed && !observer.active && observer.transmit_credit == 0 && observer.failure_cause == cause);
    expect(kernel.native_tcp().endpoints().pools().retired);
}

void repeat_failure(Kernel& kernel, Link& extension, StatusCode cause)
{
    const auto calls = extension.calls();
    const auto clocks = mock::clock_reads;
    mock::clock_fail = true;
    mock::clock_failure = StatusCode::io_error;
    for (unsigned repeat = 0; repeat < 3; ++repeat)
    {
        expect(!kernel.poll_network());
        terminal(kernel, cause);
    }
    expect(extension.calls() == calls && mock::clock_reads == clocks);
    // The explicit clock API may sample, but cannot replace an earlier cause.
    expect(!kernel.native_tcp_now());
    terminal(kernel, cause);
    expect(extension.calls() == calls);
    mock::clock_fail = false;
}

void readiness_exhaustion_wakes_both(Kernel& kernel, Link& extension)
{
    // Replace only the zero-born observer before boot, link configuration or
    // any ownership. Its public small capacity exercises actual saturation.
    auto& observer = const_cast<net::NativeUdpExecutor&>(kernel.native_udp_executor());
    std::destroy_at(&observer);
    std::construct_at(&observer, net::NativeUdpReadinessCapacity{1});
    CHECK(observer.use_shared_link());
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    CHECK(kernel.native_udp().configure(link));
    CHECK(kernel.native_tcp_now());
    CHECK(kernel.poll_network());
    expect(observer.state().active && observer.state().readiness_sequence == 1 && !observer.state().failed);

    const auto tcp = create(kernel);
    auto listening = kernel.native_tcp_operations().open(tcp.pid);
    CHECK(listening);
    CHECK(kernel.native_tcp_operations().bind(tcp.pid, listening.value(), {link.local_ip, 55101}));
    CHECK(kernel.native_tcp_operations().listen(tcp.pid, listening.value(), 1));
    // Fill both queue slots before arming an accept, then retry with room.
    std::array<sched::WaitRegistration, 2> watchers{};
    {
        const net::ServiceScope service;
        auto& waits = kernel.native_tcp_waits();
        const auto* slot = kernel.scheduler().find(tcp.pid)->fd_table().entry(listening.value());
        const auto stream = kernel.scheduler().open_description(slot->description)->native_tcp_handle;
        for (usize i = 0; i < watchers.size(); ++i)
        {
            CHECK(watchers[i].arm(tcp.pid, 100 + i) && waits.watch(stream, watchers[i]));
        }
        const auto fallback = waits.arm(tcp.pid, listening.value(), net::tcp::Readiness::accept_interest);
        CHECK(fallback && waits.cancel(fallback.value()) && waits.finish(fallback.value()));
        for (auto& watcher : watchers)
        {
            CHECK(watcher.cancel());
        }
    }
    native::network_kernel = &kernel;
    const auto report = native::network_report();
    expect(report.waits_changed && report.tcp.unqueued == 1);
    select(kernel, tcp);
    const auto tcp_ticket =
        kernel.native_tcp_waits().arm(tcp.pid, listening.value(), net::tcp::Readiness::accept_interest);
    CHECK(tcp_ticket);
    const auto retry = native::network_report();
    expect(!retry.waits_changed && retry.tcp.queued == 1 && !report.tcp.queued);
    auto* tcp_thread = kernel.scheduler().find_thread(tcp.pid, tcp.pid);
    CHECK(tcp_thread);
    tcp_thread->native_active = false; // The TCP side exercises its actual scheduler coordinator only.
    expect(tcp_thread->wait_registration.pending(tcp_ticket.value()));

    const auto udp = create(kernel);
    const auto socket = kernel.native_udp().open();
    CHECK(socket);
    CHECK(kernel.native_udp().bind(socket.value(), {}, 55102));
    const auto descriptor = kernel.posix().install_native_udp(socket.value(), false, false);
    CHECK(descriptor);
    auto* udp_thread = kernel.scheduler().find_thread(udp.pid, udp.pid);
    CHECK(udp_thread);
    hw::UserFrame frame{};
    frame.pc = hw::user_begin + 256;
    frame.sp = hw::user_begin + 4096;
    frame.registers[14] = OK_SYS_RECVFROM;
    frame.registers[9] = descriptor.value();
    frame.registers[10] = hw::user_begin + 128;
    frame.registers[11] = 8;
    udp_thread->native_frame = frame;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    expect(native::step(kernel));
    const auto object = native::native_udp_receive_object(udp.pid, udp.pid);
    const auto saved = native::native_udp_receive_objects.resolve(object);
    CHECK(saved);
    const auto udp_ticket = saved.value()->ticket;
    const auto retained_description = saved.value()->retained_description;
    const auto* description = kernel.scheduler().open_description(retained_description);
    CHECK(description);
    expect(description->references == 2);
    expect(saved.value()->phase == native::NativeUdpOwnerPhase::published && saved.value()->observed_executor == 1);
    expect(udp_thread->syscall_pending && udp_thread->wait_registration.pending(udp_ticket));

    // A full FIFO becoming writable exhausts the observer's last sequence.
    extension.credit = 0;
    std::array<std::byte, 64> datagram{};
    CHECK(net::wire::build_ethernet(datagram, link.peer_mac, link.local_mac, net::wire::ethertype_ipv4, 50));
    for (usize i = 0; i < 4; ++i)
    {
        CHECK(kernel.transmit_datagram(datagram));
    }
    CHECK(kernel.transmit_backlog().pending == 4 && !observer.state().transmit_credit);
    extension.credit = 4;
    expect(!kernel.poll_network());
    terminal(kernel, StatusCode::overflow);
    expect(observer.state().readiness_sequence == 1);
    const auto tcp_completion = kernel.native_tcp_waits().observe(tcp_ticket.value());
    CHECK(tcp_completion);
    expect(tcp_completion.value().completion == sched::WaitCompletion::ready);
    expect(tcp_thread->wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(native::scan_native_udp_receives(kernel));
    expect(udp_thread->wait_registration.ticket() == udp_ticket);
    expect(udp_thread->wait_registration.completion() == sched::WaitCompletion::ready);
    select(kernel, udp);
    const auto entries = mock::entries;
    expect(native::step(kernel));
    expect(mock::entries == entries && !udp_thread->syscall_pending);
    expect(static_cast<i64>(udp_thread->native_frame.registers[14]) == -5);
    expect(!native::native_udp_receive_object(udp.pid, udp.pid).pool);
    description = kernel.scheduler().open_description(retained_description);
    CHECK(description);
    expect(description->references == 1);
    CHECK(kernel.native_tcp_waits().finish(tcp_ticket.value()));
    expect(kernel.native_tcp_waits().records() == 0);
    repeat_failure(kernel, extension, StatusCode::overflow);
    retire(kernel, udp);
    retire(kernel, tcp);
    expect(kernel.native_udp().active_sockets() == 0 && kernel.native_tcp().active_streams() == 0);
    expect(native::entry_stacks.accounting().leased_slots == 0);
    const auto owners = native::native_udp_receive_objects.accounting();
    expect(owners.live_objects == 0 && owners.allocations == owners.destructions);
}

void existing_observer_failure(Kernel& kernel, Link& extension)
{
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    auto& observer = const_cast<net::NativeUdpExecutor&>(kernel.native_udp_executor());
    expect(!observer.observe_shared_link(0, 0, 0, 0, Status::denied("hosted preexisting observer failure")));
    expect(!kernel.native_udp().configured());
    const auto clocks = mock::clock_reads;
    expect(!kernel.poll_network());
    terminal(kernel, StatusCode::denied);
    expect(extension.calls() == 0 && mock::clock_reads == clocks);
    repeat_failure(kernel, extension, StatusCode::denied);
}

void udp_clock(Kernel& kernel, Link& extension)
{
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    mock::now = 0;
    auto& udp = kernel.native_udp();
    CHECK(udp.configure(link));
    auto socket = udp.open();
    CHECK(socket);
    extension.credit = 0;
    CHECK(kernel.poll_network());
    const auto address = net::wire::link_local_from_mac(link.local_mac);
    mock::now = 1000000000;
    CHECK(kernel.poll_network());
    expect(!extension.submissions && !udp.interface()->local(address));
    extension.credit = 8;
    CHECK(kernel.poll_network());
    expect(extension.submissions && !udp.interface()->local(address));
    extension.credit = 0;
    std::array<std::byte, net::NativeUdpService::frame_capacity> frame{};
    auto sent = udp.build_datagram(socket.value(), net::wire::Ipv4{192, 0, 2, 9}, 9000, {}, frame);
    expect(sent && !sent.value());
    for (usize pending = 1; pending <= 3; ++pending)
    {
        CHECK(kernel.poll_network());
        // Completing DAD also queues a router solicitation.
        const auto controls = pending + (pending > 1);
        expect(!extension.arp && kernel.native_udp_executor().state().pending_control == controls);
        mock::now += 1000000000;
    }
    expect(udp.interface()->local(address));
    extension.credit = 8;
    CHECK(kernel.poll_network());
    expect(extension.arp == 3 && !kernel.native_udp_executor().state().pending_control);
    const auto reads = mock::clock_reads;
    std::array<std::byte, net::NativeUdpService::datagram_capacity> payload{};
    for (usize left = 65536; left;)
    {
        const auto size = left < payload.size() ? left : payload.size();
        auto built = udp.build_datagram(socket.value(), link.peer_ip, 9000, std::span{payload}.first(size), frame);
        expect(built && built.value() == size + 42);
        ++mock::now;
        CHECK(kernel.poll_network());
        left -= size;
    }
    expect(mock::clock_reads - reads == 45);
    // The driver's reaper carries the link state to the interface.
    extension.plugged = false;
    CHECK(kernel.poll_network());
    expect(kernel.network_interface().up() && !kernel.network_interface().running());
    extension.plugged = true;
    CHECK(kernel.poll_network());
    expect(kernel.network_interface().running());
    // Direct TX and backlog exhaustion between two positive observations.
    extension.limited = true;
    extension.credit = 1;
    CHECK(kernel.poll_network());
    auto before = kernel.native_udp_executor().state();
    expect(before.transmit_credit == 1);
    const auto stamp = [&]
    { return kernel.scheduler().wake_sequence(sched::ThreadWaitReason::udp_receive, native::udp_credit_channel); };
    CHECK(native::notify_udp_receives(kernel));
    const auto exhausted = stamp();
    for (usize i = 0; i < 5; ++i)
    {
        CHECK(kernel.transmit_datagram(frame));
    }
    expect(kernel.transmit_datagram(frame).code() == StatusCode::no_space);
    CHECK(kernel.poll_network());
    CHECK(native::notify_udp_receives(kernel));
    expect(!kernel.native_udp_executor().state().transmit_credit);
    const auto full = stamp();
    const auto writable_now = [&]
    {
        auto ready = net::native_udp_descriptor_readiness(
            kernel.native_udp_executor().readiness(udp, socket.value()),
            false,
            true,
            posix::ReadyEvents::writable
        );
        CHECK(ready);
        return ready.value().events == posix::ReadyEvents::writable;
    };
    expect(!writable_now());
    extension.returned = 1;
    CHECK(kernel.poll_network());
    expect(!extension.credit && !kernel.native_udp_executor().state().transmit_credit);
    expect(writable_now() && native::udp_executor_wake_owed(kernel, true));
    CHECK(native::notify_udp_receives(kernel));
    expect(stamp() != full);
    const auto reopened = stamp();
    CHECK(kernel.poll_network() && native::notify_udp_receives(kernel));
    expect(writable_now() && stamp() == reopened);
    CHECK(kernel.transmit_datagram(frame));
    expect(kernel.transmit_datagram(frame).code() == StatusCode::no_space);
    extension.returned = 5;
    CHECK(kernel.poll_network());
    auto after = kernel.native_udp_executor().state();
    expect(after.credit_sequence != before.credit_sequence);
    expect(extension.credit == 1 && after.transmit_credit == 1);
    CHECK(native::notify_udp_receives(kernel));
    const auto writable = stamp();
    expect(writable != exhausted && writable != reopened);
    extension.credit = 4;
    CHECK(kernel.poll_network());
    expect(kernel.native_udp_executor().state().credit_sequence == after.credit_sequence);
    CHECK(native::notify_udp_receives(kernel));
    expect(stamp() == writable);
    CHECK(udp.close(socket.value()));
    mock::now = 0;
}

void idle_deadlines(Kernel& kernel, Link& extension)
{
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    mock::now = 100'000'000;
    auto& udp = kernel.native_udp();
    CHECK(udp.configure(
        net::InterfaceConfig{
            link.local_mac,
            1500,
            net::Ipv4Configuration{link.local_ip, 24, link.peer_ip, link.peer_mac},
            false
        }
    ));
    expect(kernel.network_deadline() == 0);
    CHECK(kernel.poll_network());
    expect(kernel.network_deadline() == mock::now + 10'000'000);
    interrupt::drive_events(interrupt::EventSource::network);
    CHECK(kernel.poll_network());
    expect(kernel.network_deadline() == ~u64{0});
    const auto reaps = extension.reaps;
    auto socket = udp.open();
    CHECK(socket);
    std::array<std::byte, net::NativeUdpService::frame_capacity> frame{};
    auto sent = udp.build_datagram(socket.value(), net::wire::Ipv4{192, 0, 2, 9}, 53, {}, frame);
    expect(sent && !sent.value() && kernel.network_deadline() <= mock::now);
    for (usize n = 1; n <= 3; ++n)
    {
        CHECK(kernel.poll_network());
        expect(extension.arp == n && kernel.network_deadline() == mock::now + 1'000'000'000);
        mock::now = kernel.network_deadline();
    }
    CHECK(kernel.poll_network());
    expect(kernel.network_deadline() == ~u64{0});

    HostedTcpStorage storage{kernel.native_tcp()};
    auto& table = kernel.native_tcp().endpoints();
    auto client = table.connect({link.local_ip, 53001}, {link.peer_ip, 53}, 100, mock::now / 1'000'000);
    CHECK(client);
    expect(!kernel.network_deadline());
    CHECK(kernel.poll_network());
    const auto deadline = table.state(client.value()).value().transport.retransmit_deadline;
    expect(extension.submissions == 4 && deadline * 1'000'000 == kernel.network_deadline());
    // A retained turn may start just before an otherwise quiet TCP timeout.
    const auto group = create(kernel);
    auto& owner = *kernel.scheduler().find(group.pid);
    mock::now = kernel.network_deadline() - 1;
    CHECK(udp.close(socket.value()) && udp.changes_pending());
    smp::return_work[0].begin();
    native::ReturnBudget changed{mock::now, ~u64{0}, smp::current_cpu(), 1, mock::now};
    expect(!changed.available(kernel, owner, owner.leader()));
    CHECK(native::notify_udp_receives(kernel));
    smp::return_work[0].begin();
    native::ReturnBudget turn{mock::now, ~u64{0}, smp::current_cpu(), 1, mock::now};
    expect(turn.available(kernel, owner, owner.leader()));
    turn.sample = ++mock::now;
    expect(!turn.available(kernel, owner, owner.leader()));
    retire(kernel, group);
    CHECK(kernel.poll_network());
    expect(extension.submissions == 5 && extension.reaps == reaps && kernel.network_deadline() > mock::now);
    // At zero credit the RTO still runs, then the ring owns the wake.
    extension.credit = 0;
    interrupt::post_event(interrupt::EventSource::network);
    CHECK(kernel.poll_network());
    const auto retry = kernel.network_deadline();
    expect(retry > mock::now && retry != ~u64{0});
    mock::now = retry;
    CHECK(kernel.poll_network());
    expect(extension.submissions == 5 && kernel.network_deadline() == ~u64{0});
    extension.credit = 1;
    interrupt::post_event(interrupt::EventSource::network);
    CHECK(kernel.poll_network());
    expect(extension.submissions == 6 && kernel.network_deadline() > mock::now);
    CHECK(table.release(client.value(), mock::now / 1'000'000));
}

void driven_backlog(Kernel& kernel, Link& extension)
{
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    interrupt::drive_events(interrupt::EventSource::network);
    interrupt::discard_event(interrupt::EventSource::network);
    CHECK(kernel.activate_network());
    expect(kernel.native_udp_executor().state().can_transmit() && !extension.reaps);
    expect(!kernel.network_deadline());
    CHECK(kernel.poll_network());
    expect(extension.reaps == 1 && extension.receives == 1 && kernel.network_deadline() == ~u64{0});

    const auto group = create(kernel);
    auto& owner = *kernel.scheduler().find(group.pid);
    extension.limited = true;
    extension.credit = 0;
    std::array<std::byte, 64> frame{};
    CHECK(net::wire::build_ethernet(frame, link.peer_mac, link.local_mac, net::wire::ethertype_ipv4, 50));
    CHECK(kernel.transmit_datagram(frame));
    CHECK(kernel.poll_network() && native::notify_udp_receives(kernel));
    // Only the queued frame remains after consuming the sender's post.
    CHECK(!interrupt::events_posted() && !native::udp_work_pending(kernel));
    // The full ring is looked at again after 10 ms, not on every pass.
    const auto retry = kernel.network_deadline();
    expect(kernel.transmit_backlog().pending == 1 && retry > mock::now && retry <= mock::now + 10'000'000);
    smp::return_work[0].begin();
    native::ReturnBudget stalled{mock::now, ~u64{0}, smp::current_cpu(), 1, mock::now};
    expect(stalled.available(kernel, owner, owner.leader()));
    expect(stalled.deadline == retry);

    extension.returned = 1;
    CHECK(kernel.poll_network());
    expect(extension.reaps == 3 && extension.receives == 2 && !kernel.transmit_backlog().pending);
    expect(kernel.network_deadline() == ~u64{0});
    smp::return_work[0].begin();
    native::ReturnBudget drained{mock::now, ~u64{0}, smp::current_cpu(), 1, mock::now};
    expect(drained.available(kernel, owner, owner.leader()));
    retire(kernel, group);
}

void driver_failure(Kernel& kernel, Link& extension)
{
    KernelConfig config{};
    config.extension = &extension;
    CHECK(kernel.boot(config));
    CHECK(kernel.native_udp().configure(link));
    CHECK(kernel.native_tcp_now());
    extension.failure = StatusCode::fault;
    expect(!kernel.poll_network());
    terminal(kernel, StatusCode::fault);
    expect(extension.reaps == 1 && extension.receives == 0 && extension.submissions == 0);
    repeat_failure(kernel, extension, StatusCode::fault);
}
} // namespace

int main()
{
    static Kernel datagram;
    Link datagram_link;
    udp_clock(datagram, datagram_link);
    static Kernel exhausted, observed, driver;
    Link exhausted_link, observed_link, driver_link;
    readiness_exhaustion_wakes_both(exhausted, exhausted_link);
    existing_observer_failure(observed, observed_link);
    static Kernel tickless;
    Link driven;
    idle_deadlines(tickless, driven);
    static Kernel stalled;
    Link stalled_link;
    driven_backlog(stalled, stalled_link);
    driver_failure(driver, driver_link);
    std::printf(
        "NATIVE_TCP_SHARED_LINK_HOSTED_PASS checks=%zu real_kernel_poll=1 real_scheduler=1 real_udp_capture=1 "
        "guest_execution=0 nic_execution=0\n",
        checks
    );
}
