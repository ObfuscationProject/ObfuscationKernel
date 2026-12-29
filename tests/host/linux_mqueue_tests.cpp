// Actual runtime with synthetic x86_64 traps, copies and clock.
#define OK_PRIVATE_SIGNAL_DELIVERY_FIXTURE 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_PIPE_WRITE_SIGNAL_MODEL 1
#define OK_ROUTE_WAIT_MODEL 1
#define OK_NATIVE_MODEL_MEMORY_BYTES 32768
#include "native_clock_model.hpp"

namespace
{
using O = lu::Operation;
namespace mq = sched::mqueue;
constexpr uptr base = hw::user_begin, name = base + 128, attr = base + 512, old = base + 640, site = base + 1024,
               data = base + 4096, output = base + 16384, priority = base + 800, until = base + 864, event = base + 912;
constexpr u32 create = 0100, exclusive = 0200, nonblock = 04000;
Kernel kernel;
auto& scheduler = kernel.scheduler();
sched::ProcessControlBlock* process;
u64 pid;

void put(uptr at, u64 value, usize length = 8)
{
    std::memcpy(mock::memory.data() + at - base, &value, length);
}

u64 get(uptr at, usize length = 8)
{
    u64 value{};
    std::memcpy(&value, mock::memory.data() + at - base, length);
    return value;
}

void activate(u64 tid)
{
    auto status = scheduler.activate_thread(pid, tid);
    CHECK(status);
}

void setup()
{
    const auto context = kernel.arch().make_user_context({site, base + 8192});
    auto made = scheduler.create_user_process("queues", context);
    CHECK(made);
    pid = made.value();
    process = scheduler.find(pid);
    process->resources().personality = sched::UserPersonality::linux;
    process->resources().native_space = {0x100000 + pid * 4096, static_cast<u32>(pid % 16), 1};
    CHECK(native::allocate(process->resources().native_pages, base, hw::page_read | hw::page_execute));
    CHECK(scheduler.set_credentials(pid, user::default_user_credentials()));
    CHECK(native::prepare_native_thread(process->leader()));
    CHECK(scheduler.set_runnable(pid));
    activate(pid);
    native::runtime_kernel = &kernel;
    native::started = true;
    mock::realtime_fail = false;
    mock::epoch = {100, 0};
    put(name, 'q');
}

u64 peer()
{
    auto tid = scheduler.create_thread(pid, process->leader().context);
    CHECK(tid);
    auto* thread = scheduler.find_thread(pid, tid.value());
    CHECK(native::prepare_native_thread(*thread));
    thread->native_active = true;
    return tid.value();
}

void cleanup()
{
    native::release_process(kernel, pid);
    CHECK(scheduler.exit_process(pid, 0));
    CHECK(scheduler.reap_orphans());
    CHECK(!mq::pages);
    CHECK(native::runtime_status());
}

void frame(hw::UserFrame& f, O op, std::array<u64, 6> a)
{
    f.registers[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(op);
    f.registers[9] = a[0];
    f.registers[10] = a[1];
    f.registers[11] = a[2];
    f.registers[5] = a[3];
    f.registers[7] = a[4];
}

i64 call(O op, std::array<u64, 6> a = {}, bool park = false)
{
    auto& t = *scheduler.current_thread();
    frame(t.native_frame, op, a);
    bool complete = true;
    auto result = native::queue_call(kernel, *process, t, op, complete);
    CHECK(complete != park);
    return result;
}

u64 open_queue(u64 count = 1, u64 size = 3, u32 flags = 2)
{
    put(attr + 8, count);
    put(attr + 16, size);
    auto fd = call(O::mq_open, {name, create | exclusive | flags, 0600, attr});
    CHECK(fd >= 0);
    return fd;
}

void close_queue(u64 fd)
{
    CHECK(!call(O::mq_unlink, {name}));
    CHECK(kernel.posix().close(fd));
}

i64 linux_fd(u64 number, std::array<u64, 6> args)
{
    hw::UserFrame f{};
    frame(f, O::read, args);
    f.registers[14] = number;
    bool done = true;
    auto result = user::linux_bootstrap::dispatch<lu::Profile::x86_64>(
        kernel,
        pid,
        f,
        done,
        [](hw::Syscall request, bool& complete) { return native::dispatch(kernel, pid, request, complete); }
    );
    CHECK(done);
    return result;
}

void descriptors()
{
    setup();
    auto fd = open_queue();
    auto& service = kernel.posix();
    CHECK(service.fcntl(fd, posix::f_GETFD, 0).value() == 1);
    const auto other = static_cast<u64>(service.duplicate(fd).value());
    CHECK(!service.fcntl(other, posix::f_GETFD, 0).value());
    put(attr, nonblock);
    CHECK(!call(O::mq_getsetattr, {other, attr}));
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == -11);
    CHECK(service.fcntl(fd, posix::f_SETFL, 0));
    CHECK(!call(O::mq_getsetattr, {other, 0, old}) && !get(old));
    auto status = service.fstat(fd);
    CHECK(status && status.value().uid == 1000 && status.value().mode == 0100600 && status.value().link_count == 1);
    using Codec = lu::Codec<lu::Profile::x86_64>;
    using D = lu::DesktopCodec<lu::Profile::x86_64>;
    auto syscall = [](O op, std::array<u64, 6> args) { return linux_fd(*Codec::syscall_number(op), args); };
    CHECK(!syscall(O::fstat, {fd, output}) && get(output + 48) == 80);
    auto ep = linux_fd(D::epoll_create1, {});
    CHECK(ep >= 0);
    auto set = static_cast<u64>(ep);
    put(old, D::epollin | 0x80000000, 4);
    put(old + 4, 123);
    CHECK(!linux_fd(D::epoll_ctl, {set, 1, fd, old}));
    CHECK(linux_fd(D::epoll_ctl, {set, 1, fd, old}) == -17);
    CHECK(!linux_fd(D::epoll_wait, {set, output, 1, 0}));
    auto ready = [&](u64 events)
    {
        put(old, fd | (u64{5} << 32));
        CHECK(syscall(O::poll, {old, 1, 0}) == 1 && get(old + 6, 2) == events);
        put(old, u64{1} << fd);
        put(old + 8, u64{1} << fd);
        put(old + 16, 0);
        put(old + 24, 0);
        CHECK(syscall(O::select, {fd + 1, old, old + 8, 0, old + 16}) == 1);
        CHECK(get(old) == (events == 1 ? u64{1} << fd : 0));
        CHECK(get(old + 8) == (events == 4 ? u64{1} << fd : 0));
    };
    ready(4);
    CHECK(!call(O::mq_timedsend, {fd, data, 3}));
    ready(1);
    CHECK(linux_fd(D::epoll_wait, {set, output, 1, 0}) == 1 && get(output + 4) == 123);
    CHECK(!linux_fd(D::epoll_wait, {set, output, 1, 0}));
    CHECK(syscall(O::read, {fd, 1, 4}) == -14);
    CHECK(syscall(O::read, {fd, output, 4}) == 4);
    constexpr std::string_view line = "QSIZE:3          NOTIFY:0     SIGNO:0     NOTIFY_PID:0     \n";
    CHECK(syscall(O::read, {other, output + 4, 80}) == static_cast<i64>(line.size() - 4));
    CHECK(!std::memcmp(mock::memory.data() + output - base, line.data(), line.size()));
    CHECK(!syscall(O::read, {fd, output, 80}));
    CHECK(syscall(O::write, {fd, data, 1}) == -22);
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 3);
    auto sender = call(O::mq_open, {name, 1});
    CHECK(sender >= 0 && syscall(O::read, {static_cast<u64>(sender), output, 80}) == -9);
    CHECK(!call(O::mq_timedsend, {static_cast<u64>(sender), data, 1}));
    CHECK(linux_fd(D::epoll_wait, {set, output, 1, 0}) == 1);
    CHECK(service.close(sender));
    CHECK(service.close(set));
    CHECK(!call(O::mq_unlink, {name}) && !service.fstat(fd).value().link_count);
    const auto child = service.fork();
    CHECK(child);
    auto& inherited = scheduler.find(child.value())->resources();
    CHECK(inherited.files.entry(fd)->open == process->resources().files.entry(fd)->open);
    CHECK(scheduler.close_on_exec_descriptors(inherited));
    CHECK(!inherited.files.contains(fd) && inherited.files.contains(other));
    CHECK(scheduler.exit_process(child.value(), 0));
    CHECK(scheduler.reap_process(child.value()));
    auto pair = service.unix_socketpair(posix::o_NONBLOCK);
    CHECK(pair);
    std::array<std::byte, 1> byte{};
    std::array<i32, 1> rights{static_cast<i32>(fd)};
    CHECK(service.send_unix_rights(pair.value()[0], byte, rights));
    CHECK(service.close(fd) && service.close(other));
    CHECK(mq::pages);
    auto received = service.prepare_unix_receive(pair.value()[1], byte, 1, false, true);
    CHECK(received);
    auto passed = static_cast<u64>(received.value().descriptors()[0]);
    CHECK(received.value().commit());
    CHECK(call(O::mq_timedreceive, {passed, output, 3}) == 1);
    CHECK(service.close(passed));
    cleanup();
}

void notifications()
{
    setup();
    process->leader().native_active = true;
    process->leader().native_signal_mask.set(10);
    auto fd = open_queue(2);
    auto* pending = native::private_signal_shared(kernel, pid);
    CHECK(pending);
    CHECK(call(O::mq_notify, {fd, 1}) == -14);
    CHECK(call(O::mq_notify, {999, event}) == -9);
    put(event, 0x1122334455667788);
    put(event + 8, 65, 4);
    put(event + 12, 0, 4);
    CHECK(call(O::mq_notify, {fd, event}) == -22);
    put(event + 8, 10, 4);
    put(event + 12, 4, 4);
    CHECK(call(O::mq_notify, {fd, event}) == -22);
    put(event + 12, 2, 4);
    CHECK(call(O::mq_notify, {fd, event}) == -14);
    put(event + 12, 1, 4);
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(!pending->pending_mask().contains(10));
    put(event + 12, 0, 4);
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(!pending->pending_mask().contains(10));
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 1);
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 1);
    CHECK(call(O::mq_timedsend, {fd, 1, 1}) == -14);
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    const auto tid = peer();
    activate(tid);
    CHECK(call(O::mq_timedreceive, {fd, output, 3}, true) == -11);
    scheduler.put_prev(0);
    activate(pid);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(!pending->pending_mask().contains(10));
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    activate(tid);
    CHECK(call(O::mq_timedreceive) == 1);
    activate(pid);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    native::PrivateProcessQueue::Delivery delivery;
    CHECK(pending->peek({}, delivery));
    CHECK(
        delivery.info.code == -3 && delivery.info.signal == 10 && delivery.info.sender_pid == pid
        && delivery.info.sender_uid == 1000 && delivery.info.value == 0x1122334455667788
    );
    CHECK(pending->consume(delivery));
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(!call(O::mq_notify, {fd}));
    CHECK(!call(O::mq_notify, {fd, event}));
    auto alias = kernel.posix().duplicate(fd);
    CHECK(alias && kernel.posix().close(alias.value()));
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(!call(O::mq_notify, {fd}));
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 1);
    put(event + 8, 42, 4);
    for (usize i = 0; i < 32; ++i)
    {
        CHECK(pending->enqueue_value({42, -1, 1, 1}) == native::PrivateProcessQueue::Queue::Enqueue::queued);
    }
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(call(O::mq_timedsend, {fd, data, 1}) == -11);
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    CHECK(!call(O::mq_getsetattr, {fd, 0, old}) && !get(old + 24));
    CHECK(pending->peek({}, delivery) && pending->consume(delivery));
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(!call(O::mq_notify, {fd, event}));
    close_queue(fd);
    cleanup();
}

void thread_notifications()
{
    const auto violations = smp::lock_violation_count(0);
    setup();
    const auto fd = open_queue();
    const auto create_socket = []()
    {
        const auto socket = linux_fd(41, {16, 3 | 02000000, 0});
        CHECK(socket >= 0 && kernel.posix().fcntl(socket, posix::f_GETFD, 0).value() == 1);
        return static_cast<u64>(socket);
    };
    const auto socket = create_socket();
    put(event, data);
    put(event + 8, fd, 4);
    put(event + 12, 2, 4);
    CHECK(call(O::mq_notify, {fd, event}) == -9);
    put(event + 8, socket, 4);
    put(data, 0x1234567887654321);
    put(data + 24, ~u64{});
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    put(data, 0);
    const auto tid = peer();
    activate(tid);
    auto& thread = *scheduler.current_thread();
    auto& f = thread.native_frame;
    frame(f, O::read, {socket, output, 32, 0x4100});
    f.registers[14] = 45; // recvfrom(MSG_NOSIGNAL | MSG_WAITALL)
    bool complete = true;
    CHECK(native::dispatch_batch(kernel, *process, thread, complete) == -11 && !complete);
    scheduler.put_prev(0);
    activate(pid);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    activate(tid);
    complete = true;
    CHECK(native::dispatch_batch(kernel, *process, thread, complete) == 32 && complete);
    CHECK(get(output) == 0x1234567887654321 && get(output + 24) == 0x01ffffffffffffff);
    activate(pid);
    CHECK(linux_fd(45, {socket, output, 32, 0x4140}) == -11);
    CHECK(!call(O::mq_notify, {fd, event}));
    CHECK(!call(O::mq_notify, {fd}));
    CHECK(linux_fd(45, {socket, output, 32, 0x4100}) == 32 && get(output + 31, 1) == 2);
    const auto duplicate = kernel.posix().duplicate(socket);
    CHECK(duplicate && !call(O::mq_notify, {fd, event}));
    CHECK(kernel.posix().close(socket));
    CHECK(create_socket() == socket);
    close_queue(fd);
    CHECK(linux_fd(45, {static_cast<u64>(duplicate.value()), output, 32, 0x4100}) == 32);
    CHECK(get(output + 31, 1) == 2 && linux_fd(45, {socket, output, 32, 0x4140}) == -11);
    CHECK(kernel.posix().close(duplicate.value()) && kernel.posix().close(socket));
    cleanup();
    CHECK(smp::lock_violation_count(0) == violations);
}

// A resumed route call can enter the batch adapter without an outer
// network hold. Let the link poller run as soon as its gate is free.
bool link_posted;

void try_link_change()
{
    const smp::ScopedHostedCpu poller(1);
    if (net::service_gate.try_enter())
    {
        auto& nic = kernel.network_interface();
        nic.set_carrier(!nic.carrier(), nic.now());
        user::linux_bootstrap::RouteNotifications<lu::Profile::x86_64>::publish(kernel);
        net::service_gate.leave();
        link_posted = true;
    }
}

void route_rearm(bool linked)
{
    setup();
    auto& nic = kernel.network_interface();
    if (!nic.configured())
    {
        CHECK(nic.configure({{2, 1, 2, 3, 4, 5}}));
    }
    CHECK(nic.up());
    const auto fd = linux_fd(41, {16, 3, 0});
    CHECK(fd >= 0);
    put(data, 16);
    put(data + 8, 1, 4);
    CHECK(!linux_fd(49, {static_cast<u64>(fd), data, 12}));
    auto& thread = process->leader();
    frame(thread.native_frame, O::read, {static_cast<u64>(fd), output, 128});
    bool complete = true;
    CHECK(native::dispatch_batch(kernel, *process, thread, complete) == -11 && !complete);
    scheduler.put_prev(0);
    mock::now += 1000000;
    scheduler.expire_wait_deadlines(mock::now);
    activate(pid);

    link_posted = false;
    // The clock sample follows EAGAIN. A busy mm delays origin binding
    // after the channel link but before the retry deadline is armed.
    const auto previous = smp::spin_service;
    if (linked)
    {
        mock::clock_hook = []
        {
            const smp::ScopedHostedCpu writer(2);
            CHECK(process->resources().mm.enter());
            smp::spin_service = []
            {
                smp::spin_service = nullptr;
                CHECK(process->leader().wait_registration.active());
                try_link_change();
                const smp::ScopedHostedCpu writer(2);
                process->resources().mm.leave();
            };
        };
    }
    else
    {
        mock::clock_hook = try_link_change;
    }
    complete = true;
    const auto result = native::dispatch_batch(kernel, *process, thread, complete);
    CHECK(!mock::clock_hook && !process->resources().mm.held());
    smp::spin_service = previous;
    CHECK(result == -11 && !complete);
    if (!link_posted)
    {
        try_link_change();
    }
    CHECK(link_posted && thread.wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(!thread.deadline_armed);
    scheduler.put_prev(0);
    activate(pid);
    complete = true;
    CHECK(native::dispatch_batch(kernel, *process, thread, complete) > 0 && complete);
    CHECK(get(output + 4, 2) == 16);
    CHECK(kernel.posix().close(fd));
    CHECK(!scheduler.route_monitor().listeners.load());
    cleanup();
}

void pressure()
{
    setup();
    auto& resources = process->resources();
    const auto baseline = resources.files.open_count();
    // Slot, queue metadata, every payload page, description and publication.
    for (i32 step = 0; step < 24; ++step)
    {
        mq::fail_after = step;
        CHECK(call(O::mq_open, {name, create | 2, 0600}) == -12);
        mq::fail_after = -1;
        CHECK(!mq::pages && resources.files.open_count() == baseline);
        CHECK(call(O::mq_open, {name}) == -2);
    }
    auto fd = open_queue(1, 8192);
    put(event + 12, 1, 4);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    CHECK(!call(O::mq_notify, {fd, event}));
    for (i32 step = 0; step < 3; ++step)
    {
        mq::fail_after = step;
        CHECK(call(O::mq_open, {name, 2}) == -12);
        mq::fail_after = -1;
        CHECK(resources.files.open_count() == baseline + 1);
        CHECK(call(O::mq_notify, {fd, event}) == -16);
    }
    for (i32 step = 0; step < 3; ++step)
    {
        mq::fail_after = step;
        CHECK(call(O::mq_timedsend, {fd, data, 8192}) == -12);
        mq::fail_after = -1;
        CHECK(mq::pages == 3 && !scheduler.current_thread()->wait_registration.active());
        CHECK(call(O::mq_notify, {fd, event}) == -16);
    }
    mock::forbidden = data + 5000;
    CHECK(call(O::mq_timedsend, {fd, data, 8192}) == -14 && mq::pages == 3);
    mock::forbidden = 0;
    CHECK(call(O::mq_timedreceive, {fd, output, 8192}) == 1);
    mq::fail_after = 0;
    CHECK(call(O::mq_timedreceive, {fd, output, 8192}) == -12);
    mq::fail_after = -1;
    CHECK(!call(O::mq_timedsend, {fd, data, 8192}));
    mock::write_forbidden = output + 5100;
    CHECK(call(O::mq_timedreceive, {fd, output, 8192}) == -14);
    mock::write_forbidden = 0;
    CHECK(call(O::mq_timedreceive, {fd, output, 8192}) == 8192);
    close_queue(fd);
    auto& limit = resources.limits.linux_limit(12);
    CHECK(limit.current == 819200 && limit.maximum == 819200);
    put(attr, 8192);
    put(attr + 8, 819200);
    const auto prlimit = *lu::Codec<lu::Profile::x86_64>::syscall_number(O::prlimit64);
    CHECK(!linux_fd(prlimit, {0, 12, attr, old}));
    CHECK(get(old) == 819200 && get(old + 8) == 819200 && limit.current == 8192);
    fd = open_queue();
    CHECK(!call(O::mq_unlink, {name}));
    CHECK(call(O::mq_open, {name, create | 2, 0600, attr}) == -24);
    auto cred = user::default_user_credentials();
    ++cred.uid;
    CHECK(scheduler.set_credentials(pid, cred));
    auto independent = open_queue();
    close_queue(independent);
    CHECK(scheduler.set_credentials(pid, user::default_user_credentials()));
    CHECK(kernel.posix().close(fd));
    close_queue(open_queue());
    limit.current = limit.maximum = ~u64{0};
    for (bool large : {false, true})
    {
        const usize count = large ? mq::total_bytes / sizeof(mq::Page) / 21 : mq::queues_max;
        auto select_name = [](usize index) { put(name, 'a' + (index % 26) + (('a' + index / 26) << 8)); };
        for (usize i = 0; i < count; ++i)
        {
            select_name(i);
            CHECK(kernel.posix().close(open_queue(large ? 10 : 1, large ? 8192 : 1)));
        }
        select_name(count);
        const auto before = mq::pages;
        CHECK(call(O::mq_open, {name, create | 2, 0600, attr}) == (large ? -12 : -28));
        CHECK(before == mq::pages);
        for (usize i = 0; i < count; ++i)
        {
            select_name(i);
            CHECK(!call(O::mq_unlink, {name}));
        }
        CHECK(!mq::pages);
    }
    cleanup();
}

void cancelled()
{
    setup();
    auto fd = open_queue();
    const auto tid = peer();
    activate(tid);
    CHECK(call(O::mq_timedreceive, {fd, output, 3}, true) == -11);
    scheduler.put_prev(0);
    activate(pid);
    CHECK(!call(O::mq_unlink, {name}));
    CHECK(kernel.posix().close(fd));
    auto replacement = open_queue();
    CHECK(fd == replacement && mq::pages == 4);
    native::cancel_queue_waits(kernel, pid, tid);
    CHECK(mq::pages == 2);
    close_queue(replacement);
    cleanup();
}

void notify_exit()
{
    setup();
    auto fd = open_queue();
    put(event + 12, 1, 4);
    auto child = kernel.posix().fork();
    CHECK(child);
    const auto parent = pid;
    pid = child.value();
    process = scheduler.find(pid);
    activate(pid);
    CHECK(!call(O::mq_notify, {fd, event}));
    pid = parent;
    process = scheduler.find(pid);
    activate(pid);
    CHECK(!call(O::mq_notify, {fd}));
    CHECK(call(O::mq_notify, {fd, event}) == -16);
    CHECK(scheduler.exit_process(child.value(), 0));
    CHECK(scheduler.reap_process(child.value()));
    CHECK(!call(O::mq_notify, {fd, event}));
    close_queue(fd);
    cleanup();
}

void permissions()
{
    setup();
    std::memset(mock::memory.data() + name - base, 'n', 255);
    put(name + 255, 0, 1);
    process->resources().file_mode_mask = 0027;
    auto fd = call(O::mq_open, {name, create | 2, 0666});
    CHECK(fd >= 0 && kernel.posix().fstat(fd).value().mode == 0100640);
    auto caller = user::default_user_credentials();
    const auto group = caller.egid;
    ++caller.euid;
    ++caller.egid;
    CHECK(scheduler.set_credentials(pid, caller));
    CHECK(call(O::mq_open, {name}) == -13);
    process->set_groups({{group}, 1});
    auto reader = call(O::mq_open, {name});
    CHECK(reader >= 0 && kernel.posix().close(reader));
    CHECK(call(O::mq_open, {name, 1}) == -13);
    CHECK(call(O::mq_unlink, {name}) == -1);
    CHECK(scheduler.set_credentials(pid, user::root_credentials()));
    auto writer = call(O::mq_open, {name, 1});
    CHECK(writer >= 0 && kernel.posix().close(writer));
    close_queue(fd);
    cleanup();
}

void basic()
{
    setup();
    CHECK(call(O::mq_open, {0}) == -14);
    CHECK(call(O::mq_open, {name}) == -2);
    CHECK(call(O::mq_unlink, {name}) == -2);
    put(name, 0);
    CHECK(call(O::mq_open, {name}) == -2);
    put(name, 0x712f);
    CHECK(call(O::mq_open, {name}) == -13);
    std::memset(mock::memory.data() + name - base, 'x', 256);
    CHECK(call(O::mq_open, {name}) == -36);
    put(name, 'q');
    CHECK(call(O::mq_open, {name, 3}) == -22);
    CHECK(call(O::mq_open, {name, create, 0600, 1}) == -14);
    for (auto count : {0, 11, -1})
    {
        put(attr + 8, count);
        put(attr + 16, 1);
        CHECK(call(O::mq_open, {name, create, 0600, attr}) == -22);
    }
    for (auto size : {0, 8193, -1})
    {
        put(attr + 8, 1);
        put(attr + 16, size);
        CHECK(call(O::mq_open, {name, create, 0600, attr}) == -22);
    }
    put(attr, nonblock);
    auto fd = open_queue(3, 3);
    CHECK(call(O::mq_open, {name, create | exclusive}) == -17);
    CHECK(!call(O::mq_getsetattr, {fd, 0, old}));
    CHECK(!get(old) && get(old + 8) == 3 && get(old + 16) == 3 && get(old + 24) == 0);
    put(attr, 1);
    CHECK(call(O::mq_getsetattr, {fd, attr}) == -22);
    put(attr, nonblock);
    CHECK(call(O::mq_getsetattr, {fd, attr, 1}) == -14);
    CHECK(!call(O::mq_getsetattr, {fd, attr, old}) && !get(old));
    CHECK(call(O::mq_getsetattr, {999, attr, old}) == -9);
    const auto other = call(O::mq_open, {name, 1});
    CHECK(other >= 0);
    CHECK(!call(O::mq_getsetattr, {static_cast<u64>(other), 0, old}) && !get(old));
    CHECK(call(O::mq_timedreceive, {static_cast<u64>(other), output, 3}) == -9);
    CHECK(kernel.posix().close(other));
    auto cred = user::default_user_credentials();
    cred.euid = 1001;
    CHECK(scheduler.set_credentials(pid, cred));
    CHECK(call(O::mq_open, {name}) == -13);
    CHECK(call(O::mq_unlink, {name}) == -1);
    CHECK(scheduler.set_credentials(pid, user::default_user_credentials()));
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == -11);
    CHECK(call(O::mq_timedsend, {fd, data, 4}) == -90);
    CHECK(call(O::mq_timedsend, {fd, data, 3, 32768}) == -22);
    CHECK(call(O::mq_timedsend, {fd, 1, 3}) == -14);
    put(data, 0x616263);
    CHECK(!call(O::mq_timedsend, {fd, data, 3, 1}));
    CHECK(!call(O::mq_timedsend, {fd, data, 2, 32767}));
    CHECK(!call(O::mq_timedsend, {fd, 0, 0, 32767}));
    CHECK(call(O::mq_timedsend, {fd, data, 1}) == -11);
    CHECK(!call(O::mq_getsetattr, {fd, 0, old}) && get(old + 24) == 3 && get(old) == nonblock);
    CHECK(call(O::mq_timedreceive, {fd, output, 2}) == -90);
    CHECK(call(O::mq_timedreceive, {fd, output, 3, 1}) == -14);
    CHECK(call(O::mq_timedreceive, {fd, 1, 3, priority}) == -14);
    CHECK(!call(O::mq_unlink, {name}));
    CHECK(call(O::mq_open, {name}) == -2);
    auto fresh = open_queue(1, 3, 0);
    CHECK(call(O::mq_timedsend, {fresh, data, 1}) == -9);
    CHECK(
        call(O::mq_timedreceive, {fd, output, 3, priority}) == 2 && get(priority, 4) == 32767
        && get(output, 2) == 0x6263
    );
    CHECK(call(O::mq_timedreceive, {fd, output, 3, priority}) == 0 && get(priority, 4) == 32767);
    CHECK(
        call(O::mq_timedreceive, {fd, output, 3, priority}) == 3 && get(priority, 4) == 1 && get(output, 3) == 0x616263
    );
    CHECK(kernel.posix().close(fd));
    close_queue(fresh);
    cleanup();
}

void timers()
{
    setup();
    auto fd = open_queue();
    put(until, 100);
    put(until + 8, 0);
    CHECK(!call(O::mq_timedsend, {fd, data, 3, 0, until}));
    CHECK(call(O::mq_timedsend, {fd, data, 3, 0, until}) == -110);
    CHECK(call(O::mq_timedreceive, {fd, output, 3, 0, until}) == 3);
    CHECK(call(O::mq_timedreceive, {fd, output, 3, 0, until}) == -110);
    for (auto op : {O::mq_timedsend, O::mq_timedreceive})
    {
        for (auto bad : {-1, 1000000000})
        {
            put(until + 8, bad);
            CHECK(call(op, {fd, data, 3, 0, until}) == -22);
        }
        CHECK(call(op, {fd, data, 3, 0, 1}) == -14);
    }
    put(until + 8, 0);
    put(until, 101);
    CHECK(call(O::mq_timedreceive, {fd, output, 3, 0, until}, true) == -11);
    scheduler.put_prev(0);
    mock::epoch.seconds = 101;
    std::array<u16, sched::max_processes> expired{};
    static_cast<void>(scheduler.expire_deadlines(mock::now + 1000000000, expired));
    activate(pid);
    CHECK(call(O::mq_timedreceive) == -110);
    CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    put(until, 104);
    CHECK(call(O::mq_timedsend, {fd, data, 1, 0, until}, true) == -11);
    scheduler.put_prev(0);
    mock::epoch.seconds = 105;
    scheduler.timerfd_clock_changed();
    activate(pid);
    CHECK(call(O::mq_timedsend) == -110);
    CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 1);
    close_queue(fd);
    cleanup();
}

void fair(bool sending)
{
    setup();
    auto fd = open_queue();
    const auto a = peer(), b = peer();
    if (sending)
    {
        CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    }
    auto op = sending ? O::mq_timedsend : O::mq_timedreceive;
    for (auto tid : {a, b})
    {
        activate(tid);
        put(data, tid);
        CHECK(call(op, {fd, sending ? data : output, 3}, true) == -11);
        scheduler.put_prev(0);
    }
    activate(pid);
    mq::fail_after = sending ? 1 : 0;
    CHECK(call(op, {fd, sending ? data : output, 3}) == -12);
    mq::fail_after = -1;
    CHECK(scheduler.find_thread(pid, a)->wait_registration.active());
    CHECK(scheduler.find_thread(pid, b)->wait_registration.active());
    for (auto tid : {a, b})
    {
        put(data, tid);
        if (sending)
        {
            CHECK(call(O::mq_timedreceive, {fd, output, 3}) > 0);
        }
        else
        {
            CHECK(!call(O::mq_timedsend, {fd, data, 3}));
        }
        if (tid == a)
        {
            CHECK(scheduler.find_thread(pid, b)->wait_registration.active());
        }
        activate(tid);
        CHECK(call(op) == (sending ? 0 : 3));
        if (!sending)
        {
            CHECK(get(output, 3) == tid);
        }
        activate(pid);
        if (sending && tid == a)
        {
            put(data, 0);
        }
        if (sending && tid == b)
        {
            CHECK(get(output, 3) == a);
        }
    }
    if (sending)
    {
        CHECK(call(O::mq_timedreceive, {fd, output, 3}) == 3 && get(output, 3) == b);
    }
    close_queue(fd);
    cleanup();
}

void interruption(bool timed, bool restart, bool sending = false)
{
    setup();
    const auto fd = open_queue();
    if (sending)
    {
        CHECK(!call(O::mq_timedsend, {fd, data, 1}));
    }
    const auto tid = peer();
    auto& t = *scheduler.find_thread(pid, tid);
    auto& f = t.native_frame;
    f = {};
    f.flags = 0x202;
    f.pc = site + 2;
    f.sp = base + 8192;
    const auto fp = native::X86SignalFrame::reset_fp();
    for (usize i = 0; i < fp.size(); ++i)
    {
        f.fp_state[i] = static_cast<u8>(fp[i]);
    }
    put(site, 0x050f, 2);
    put(until, 110);
    frame(f, sending ? O::mq_timedsend : O::mq_timedreceive, {fd, output, 3, 0, timed ? until : 0});
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    CHECK(native::step(kernel));
    CHECK(t.syscall_pending && native::private_signal_admit_blocked(kernel, *process, t));
    auto& action = *native::private_signal_table(kernel, pid)->find(10);
    action.handler = site + 128;
    action.restorer = site + 256;
    action.flags = 0x04000004 | (restart ? 0x10000000 : 0);
    CHECK(
        native::private_signal_queue(t)->enqueue({10, -6, static_cast<u32>(pid), 0})
        == native::PrivateSignalQueue::Enqueue::queued
    );
    CHECK(native::private_terminal_signal_complete(kernel, *process, t));
    CHECK(!t.syscall_pending);
    if (restart && !timed)
    {
        CHECK(f.pc == site);
    }
    else
    {
        CHECK(f.pc == site + 2 && f.registers[14] == static_cast<u64>(-4));
    }
    activate(pid);
    close_queue(fd);
    cleanup();
}
} // namespace

int main()
{
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    basic();
    permissions();
    descriptors();
    notifications();
    thread_notifications();
    route_rearm(false);
    route_rearm(true);
    pressure();
    cancelled();
    notify_exit();
    timers();
    fair(true);
    fair(false);
    interruption(true, true);
    interruption(true, true, true);
    interruption(false, false);
    interruption(false, true);
}
