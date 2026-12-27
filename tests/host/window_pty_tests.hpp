// The window node and the scheduler share the real PTY and descriptor locks.
#pragma once

struct PtyDesk
{
    using Op = sched::ConsoleControlOperation;
    // How a program reads: a line, a hidden password, or drawing its own input.
    static constexpr u32 echoed = tty::lflag::echo, hidden = tty::lflag::icanon, line = hidden | echoed, drawn = 0;
    static constexpr std::array open_modes{line, drawn, echoed};
    std::unique_ptr<sched::Scheduler> scheduler{std::make_unique<sched::Scheduler>()};
    sched::Scheduler& s{*scheduler};
    u32 pid{static_cast<u32>(s.create_user_process("terminal", {}).value())};
    sched::ProcessResources& files{s.find(pid)->resources()};
    u32 child{};
    Program manager, compositor, program, engine;
    ok_window_desktop desktop{sized<ok_window_desktop>()};
    ok_window_pty_field field{sized<ok_window_pty_field>()};
    sched::TerminalSubject slave{};
    i32 slave_fd{-1};
    u16 master{};
    u64 clock{121'000'000'000ULL};

    explicit PtyDesk(Machine& machine)
        : manager(machine, 0)
        , compositor(machine, 71, 7)
        , program(machine, 1000, pid)
        , engine(machine, 1000, 16)
    {
        CHECK(!module_file_binding.scheduler && s.set_runnable(pid) && s.activate(pid));
        module_file_binding.scheduler = &s;
        s.find(pid)->leader().native_active = true;
        child = s.fork_process(pid).value();
        CHECK(s.set_process_group(pid, child, child));
        CHECK(display::seat().acquire(7, [](display::SeatPid) { return true; }));
        auto join = role(OK_WINDOW_ROLE_MANAGER);
        desktop.uid = 1000;
        CHECK(!manager(OK_WINDOW_IOC_CONNECT, join) && !manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop));
        CHECK(!manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop));
        join = role(OK_WINDOW_ROLE_COMPOSITOR);
        auto screen = Desk::screen(640, 480);
        CHECK(!compositor(OK_WINDOW_IOC_CONNECT, join) && !compositor(OK_WINDOW_IOC_SET_SCREEN, screen));
        ok_window_designate grant{sizeof(grant), desktop.desktop, engine.call.pid, 0};
        CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
        join = role(OK_WINDOW_ROLE_INPUT_METHOD, desktop.desktop);
        CHECK(!engine(OK_WINDOW_IOC_CONNECT, join));
        join.role = OK_WINDOW_ROLE_PROGRAM;
        CHECK(!program(OK_WINDOW_IOC_CONNECT, join));
        auto root = toplevel();
        CHECK(!program(OK_WINDOW_IOC_CREATE_WINDOW, root));
        auto buffer = picture(root.window);
        CHECK(!program(OK_WINDOW_IOC_CREATE_BUFFER, buffer));
        auto show_root = show(root.window, buffer.buffer);
        CHECK(!program(OK_WINDOW_IOC_PRESENT, show_root));
        field.window = root.window;
        field.caret = {12, 10, 1, 16};
        drain(program);
        pair();
    }

    ~PtyDesk()
    {
        CHECK(!manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop));
        CHECK(display::seat().release(7));
        for (auto* file : {&engine, &program, &compositor, &manager})
        {
            file->close();
        }
        CHECK(s.drain_all_resources() && !s.pty_audit().live_pairs);
        module_file_binding.scheduler = nullptr;
    }

    void pair()
    {
        auto made = s.prepare_pty_pair(pid, 0);
        CHECK(made && made.value().validate());
        const auto fds = made.value().descriptors();
        made.value().publish_checked();
        field.master_fd = fds[0];
        slave_fd = fds[1];
        master = files.files.entry(field.master_fd)->description;
        slave = s.terminal_subject(files.files.entry(slave_fd)->description).value();
        CHECK(s.terminal_control(slave, {.operation = Op::acquire}));
    }

    void mode(u32 flags, Op op = Op::set_now)
    {
        auto attributes = tty::raw_pair_termios();
        attributes.lflag |= flags;
        CHECK(s.terminal_control(slave, {.operation = op, .termios = attributes}));
    }

    void foreground(u32 group)
    {
        CHECK(s.terminal_control(slave, {.operation = Op::set_foreground, .scalar = static_cast<i32>(group)}));
    }

    i64 begin()
    {
        field.field = 0;
        return program(OK_WINDOW_IOC_BEGIN_PTY_FIELD, field);
    }

    bool valid()
    {
        ok_window_text_field
            check{sizeof(check), field.window, field.field, OK_WINDOW_FIELD_CHECK, engine.call.pid, {}};
        return !program(OK_WINDOW_IOC_SET_TEXT_FIELD, check);
    }

    void key(u16 code, bool pressed)
    {
        keyboard.type(code, pressed);
        CHECK(!display::seat().service(clock += 1'000'000));
    }

    void type(u16 code)
    {
        keyboard.type(code, 1);
        keyboard.type(code, 0);
        CHECK(!display::seat().service(clock += 1'000'000));
    }

    // Another terminal of the same program, not in a session: nobody reads there.
    std::array<i32, 2> second()
    {
        auto made = s.prepare_pty_pair(pid, 0);
        CHECK(made && made.value().validate());
        const auto fds = made.value().descriptors();
        made.value().publish_checked();
        return fds;
    }

    static std::vector<ok_window_event> drain(Program& file)
    {
        std::vector<ok_window_event> events;
        ok_window_event event{};
        for (;;)
        {
            const auto got = file.read(&event, sizeof(event));
            if (got == -OK_EAGAIN)
            {
                return events;
            }
            CHECK(got == sizeof(event));
            events.push_back(event);
        }
    }
};

void pty_fields(Machine& machine)
{
    PtyDesk d(machine);
    d.mode(d.hidden);
    CHECK(d.begin() == -OK_ENXIO);
#if defined(OK_LOCK_DEBUG)
    const auto tty_holds = [] { return smp::lock_stat_total(smp::LockStat::tty, false); };
    const auto idle = tty_holds();
    CHECK(d.s.set_process_group(d.pid, d.child, d.pid));
    CHECK(d.s.set_process_group(d.pid, d.child, d.child));
    d.type(42);
    CHECK(d.drain(d.program).size() == 2 && tty_holds() == idle);
#endif
    // Every step to another way of reading ends the field, also between two
    // that both allow one. Setting the same again does not.
    for (const auto from : d.open_modes)
    {
        for (const auto to : {d.line, d.drawn, d.echoed, d.hidden})
        {
            d.mode(from);
            CHECK(!d.begin() && d.valid());
            d.mode(to);
            CHECK(d.valid() == (from == to));
            CHECK(d.begin() == (to == d.hidden ? -OK_ENXIO : 0));
        }
    }
    CHECK(!d.valid());
    d.drain(d.engine);
    d.drain(d.program);
    d.mode(d.line);
    auto bad = d.field;
    bad.reserved++;
    CHECK(d.program(OK_WINDOW_IOC_BEGIN_PTY_FIELD, bad) == -OK_EINVAL);
    bad = d.field;
    bad.master_fd = d.slave_fd;
    CHECK(d.program(OK_WINDOW_IOC_BEGIN_PTY_FIELD, bad) == -OK_ENOTTY);
    bad.master_fd = -1;
    CHECK(d.program(OK_WINDOW_IOC_BEGIN_PTY_FIELD, bad) == -OK_EBADF);
    d.program.call.pid++;
    CHECK(d.begin() == -OK_EPERM);
    d.program.call.pid--;
    stores_until_fault = 0;
    CHECK(d.begin() == -OK_EFAULT && !d.engine.poll());
    during_copy = [&]
    {
        d.mode(d.hidden);
        d.mode(d.line);
    };
    CHECK(d.begin() == -OK_ENXIO && !d.valid() && !d.engine.poll());
    CHECK(!d.begin() && d.valid());
    // The program went to another terminal: a refusal leaves no field behind.
    d.drain(d.engine);
    const auto first = std::exchange(d.field.master_fd, d.second()[0]);
    CHECK(d.begin() == -OK_ENXIO);
    d.type(16);
    const auto none = d.drain(d.engine);
    CHECK(none.size() == 1 && none[0].type == OK_WINDOW_EVENT_TEXT_FIELD && !none[0].field);
    const auto typed = d.drain(d.program);
    CHECK(typed.size() == 3 && typed[0].type == OK_WINDOW_EVENT_TEXT_FIELD && !typed[1].field);
    d.field.master_fd = first;
#if defined(OK_LOCK_DEBUG)
    const auto looks = [] { return smp::lock_stat_total(smp::LockStat::task_table, false); };
    const auto looked = looks();
#endif
    CHECK(!d.begin() && d.valid());
#if defined(OK_LOCK_DEBUG)
    CHECK(looks() == looked + 1);
#endif
    const auto offer = d.drain(d.engine);
    CHECK(offer.size() == 1 && offer[0].field == d.field.field && offer[0].values[0] == 12);
#if defined(OK_LOCK_DEBUG)
    const auto armed = tty_holds();
    CHECK(d.s.set_process_group(d.pid, d.child, d.pid));
#endif
    d.type(30);
    d.type(31);
#if defined(OK_LOCK_DEBUG)
    CHECK(tty_holds() == armed);
    CHECK(d.s.set_process_group(d.pid, d.child, d.child) && d.valid());
#endif
    const auto before = wakes.load();
    d.mode(d.hidden);
    CHECK(wakes.load() > before && !d.valid());
    d.type(32);
    d.mode(d.line);
    const auto reset = d.drain(d.engine);
    CHECK(reset.size() == 1 && reset[0].type == OK_WINDOW_EVENT_TEXT_FIELD && !reset[0].field);
    const auto direct = d.drain(d.program);
    CHECK(direct.size() == 7 && direct[0].field == d.field.field && !direct[0].values[2]);
    CHECK(!direct[2].field && direct[2].values[0] == 31);
    CHECK(direct[4].type == OK_WINDOW_EVENT_TEXT_FIELD && !direct[5].field && direct[5].values[0] == 32);
    CHECK(!d.begin());
    d.foreground(d.child);
    d.foreground(d.pid);
    CHECK(!d.valid());
    CHECK(!d.begin());
    CHECK(d.s.close_descriptor(d.files, d.field.master_fd) && !d.valid());
    CHECK(d.s.close_descriptor(d.files, d.slave_fd));
    const auto old = d.slave.terminal;
    d.pair();
    CHECK(old.index == d.slave.terminal.index && old.generation != d.slave.terminal.generation && !d.valid());
    CHECK(!d.begin());
    CHECK(d.s.close_descriptor(d.files, d.slave_fd) && !d.valid());
}

// Cut the exchange at any boundary, including the reply copy and dispatch.
void random_pty_fields(Machine& machine)
{
    PtyDesk d(machine);
    using Op = PtyDesk::Op;
    for (u32 seed = 1; seed <= 20; ++seed)
    {
        std::mt19937 random(seed);
        for (unsigned round = 0; round < 128; ++round)
        {
            const auto before = d.open_modes[random() % d.open_modes.size()];
            const auto after = std::array{d.line, d.drawn, d.echoed, d.hidden}[random() % 4];
            d.mode(before);
            const auto cut = random() % 10;
            auto change = random() % 6;
            change += change == 0 && before == after;
            const bool consume = random() & 1;
            const auto transition = [&](unsigned step)
            {
                if (step != cut)
                {
                    d.mode(before); // No change.
                    return;
                }
                switch (change)
                {
                    case 0:
                    case 1:
                        d.mode(change ? before ^ d.hidden : after, change ? Op::set_flush : Op::set_drain);
                        if (change)
                        {
                            d.mode(before);
                        }
                        break;
                    case 2:
                        d.foreground(d.child);
                        d.foreground(d.pid);
                        break;
                    case 3:
                        CHECK(d.s.terminal_control(d.slave, {.operation = Op::detach}));
                        CHECK(d.s.terminal_control(d.slave, {.operation = Op::acquire}));
                        break;
                    default:
                        CHECK(d.s.close_descriptor(d.files, change == 4 ? d.slave_fd : d.field.master_fd));
                        CHECK(d.s.close_descriptor(d.files, change == 4 ? d.field.master_fd : d.slave_fd));
                        d.pair();
                        break;
                }
            };
            during_copy = [&] { transition(0); };
            CHECK(d.begin() == (cut ? 0 : -OK_ENXIO));
            transition(1);
            d.key(30, true);
            transition(2);
            d.key(31, true);
            transition(3);
            auto offers = d.drain(d.engine);
            CHECK(offers.size() == (!cut ? 0U : cut <= 3 ? 1U : 2U));
            ok_window_return_key
                reply{sizeof(reply), 1, d.field.field, consume ? OK_WINDOW_KEY_CONSUME : OK_WINDOW_KEY_FORWARD, 0};
            if (cut > 3)
            {
                CHECK(offers[1].field == d.field.field && offers[1].values[0] == 30);
                reply.serial = offers[1].serial;
            }
            transition(4);
            d.key(30, false);
            transition(5);
            const bool answered = cut > 5;
            CHECK(d.engine(OK_WINDOW_IOC_RETURN_KEY, reply) == (answered ? 0 : -OK_ENXIO));
            transition(6);
            auto events = d.drain(d.program);
            transition(7);
            reply.action = OK_WINDOW_KEY_DISPATCHED;
            CHECK(d.program(OK_WINDOW_IOC_RETURN_KEY, reply) == (cut > 7 ? 0 : -OK_ENXIO));
            transition(8);
            d.key(31, false);
            transition(9);
            CHECK(!d.valid());
            ok_window_pty_text stale{sizeof(stale), 0, d.field.master_fd, 1, d.field.field, {'x'}};
            CHECK(d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, stale) == -OK_ENXIO);
            CHECK(!d.s.terminal(d.slave.terminal)->ldisc.buffered());
            d.type(32);
            for (const auto& event : d.drain(d.engine))
            {
                CHECK(event.type == OK_WINDOW_EVENT_TEXT_FIELD && !event.field);
            }
            const auto tail = d.drain(d.program);
            events.insert(events.end(), tail.begin(), tail.end());
            unsigned downs = 0, ups = 0, resets = 0;
            for (const auto& event : events)
            {
                if (event.type == OK_WINDOW_EVENT_TEXT_FIELD)
                {
                    ++resets;
                    CHECK(!event.field);
                }
                else if (event.type == OK_WINDOW_EVENT_KEY_CONSUMED)
                {
                    CHECK(!downs && answered && consume && event.field == reply.field);
                    ++downs;
                }
                else if (event.type == OK_WINDOW_EVENT_KEY && event.values[1])
                {
                    CHECK(event.values[0] == static_cast<i32>(30 + downs));
                    CHECK(event.values[2] == (!downs && answered ? static_cast<i32>(OK_WINDOW_KEY_FORWARD) : 0));
                    if (downs == 2)
                    {
                        CHECK(!event.field && resets == !!cut);
                    }
                    ++downs;
                }
                else if (event.type == OK_WINDOW_EVENT_KEY)
                {
                    CHECK(!event.field);
                    ++ups;
                }
            }
            CHECK(downs == 3 && ups == 3U - (answered && consume) && resets == !!cut);
        }
    }
}

#if defined(OK_HOSTED_LOCK_MODEL)
void race_pty_fields(Machine& machine)
{
    PtyDesk d(machine);
    constexpr unsigned rounds = 1500;
    std::barrier sync(2);
    std::thread change(
        [&]
        {
            const smp::ScopedHostedCpu cpu(1);
            for (unsigned i = 0; i < rounds; ++i)
            {
                sync.arrive_and_wait();
                d.mode(d.hidden);
                sync.arrive_and_wait();
            }
        }
    );
    for (unsigned i = 0; i < rounds; ++i)
    {
        d.mode(i % 2 ? d.echoed : d.drawn);
        CHECK(!d.begin());
        if (i % 3 == 2)
        {
            ok_window_pty_text text{sizeof(text), 0, d.field.master_fd, 3, d.field.field, {0xe4, 0xb8, 0xad}};
            sync.arrive_and_wait();
            const auto result = d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, text);
            sync.arrive_and_wait();
            CHECK(!result || result == -OK_ENXIO);
            CHECK(d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, text) == -OK_ENXIO);
            CHECK(d.s.terminal(d.slave.terminal)->ldisc.buffered() == (result ? 0U : 3U));
            if (!result)
            {
                std::array<std::byte, 3> word{};
                CHECK(d.s.read_pty_description(d.slave.description, word).value() == 3);
                CHECK(!std::memcmp(word.data(), text.text, 3));
            }
            CHECK(d.drain(d.engine).size() == 1 && d.drain(d.program).size() == 1);
            continue;
        }
        const bool delayed = i & 1;
        ok_window_return_key reply{sizeof(reply), 0, d.field.field, OK_WINDOW_KEY_CONSUME, 0};
        if (delayed)
        {
            d.type(30);
            const auto offered = d.drain(d.engine);
            CHECK(offered.size() == 3 && offered[1].field == reply.field);
            reply.serial = offered[1].serial;
            CHECK(!d.engine(OK_WINDOW_IOC_RETURN_KEY, reply));
            CHECK(d.drain(d.program).size() == 1);
            reply.action = OK_WINDOW_KEY_DISPATCHED;
            d.type(31);
        }
        sync.arrive_and_wait();
        if (delayed)
        {
            const auto result = d.program(OK_WINDOW_IOC_RETURN_KEY, reply);
            CHECK(!result || result == -OK_ENXIO);
        }
        else
        {
            d.type(31);
        }
        sync.arrive_and_wait();
        d.type(32);
        const auto reset = d.drain(d.engine);
        CHECK(reset.size() == 1 && reset.front().type == OK_WINDOW_EVENT_TEXT_FIELD && !reset.front().field);
        const auto events = d.drain(d.program);
        CHECK(events.size() == 5);
        CHECK(events[3].values[0] == 32 && events[3].values[1] && !events[3].field);
        CHECK(!d.valid());
    }
    change.join();

    // Race admission with the only member leaving, then reuse its group.
    d.mode(d.line);
    d.foreground(d.child);
    std::thread leave(
        [&]
        {
            const smp::ScopedHostedCpu cpu(1);
            for (unsigned i = 0; i < rounds; ++i)
            {
                sync.arrive_and_wait();
                CHECK(d.s.set_process_group(d.pid, d.child, d.pid));
                sync.arrive_and_wait();
            }
        }
    );
    for (unsigned i = 0; i < rounds; ++i)
    {
        sync.arrive_and_wait();
        const auto result = d.begin();
        sync.arrive_and_wait();
        CHECK(!result || result == -OK_ENXIO);
        CHECK(d.s.set_process_group(d.pid, d.child, d.child) && !d.valid());
        d.type(30);
        for (const auto& event : d.drain(d.engine))
        {
            CHECK(event.type == OK_WINDOW_EVENT_TEXT_FIELD && !event.field);
        }
        const auto direct = d.drain(d.program);
        CHECK(
            direct.size() >= 2 && direct[direct.size() - 2].type == OK_WINDOW_EVENT_KEY
            && !direct[direct.size() - 2].field
        );
    }
    leave.join();
    CHECK(!test::lock_violations());
}
#endif

void pty_conversions(Machine& machine)
{
    PtyDesk d(machine);
    d.mode(d.echoed);
    CHECK(!d.begin());
    auto text = sized<ok_window_pty_text>();
    text.master_fd = d.field.master_fd;
    text.length = 3;
    text.field = d.field.field;
    std::memcpy(text.text, "\xe4\xb8\xad", 3);
    const auto commit = [&] { return d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, text); };
    const auto buffered = [&] { return d.s.terminal(d.slave.terminal)->ldisc.buffered(); };
    const auto read = [&](u16 id)
    {
        std::array<std::byte, 3> word{};
        CHECK(d.s.read_pty_description(id, word).value() == 3 && !std::memcmp(word.data(), text.text, 3));
    };
    d.program.call.euid++;
    CHECK(commit() == -OK_EPERM);
    d.program.call.euid--;
    text.length = 0;
    CHECK(commit() == -OK_EINVAL);
    text.length = sizeof(text.text) + 1;
    CHECK(commit() == -OK_EINVAL);
    text.length = 3;
    ++text.reserved;
    CHECK(commit() == -OK_EINVAL);
    --text.reserved;
    CHECK(!buffered());
#if defined(OK_LOCK_DEBUG)
    const auto looks = [] { return smp::lock_stat_total(smp::LockStat::task_table, false); };
    const auto looked = looks();
#endif
    CHECK(!commit());
#if defined(OK_LOCK_DEBUG)
    CHECK(looks() == looked); // The field alone says that the recipient is there.
#endif
    read(d.slave.description);
    read(d.master);

    // A retry sees the same bytes or an obsolete field, never a prefix.
    std::array<std::byte, 4094> fill{};
    fill.fill(std::byte{'b'});
    CHECK(d.s.write_pty_description(d.master, fill).value() == fill.size());
    CHECK(commit() == -OK_EAGAIN && buffered() == fill.size());
    CHECK(d.s.read_pty_description(d.slave.description, fill).value() == fill.size());
    CHECK(d.s.read_pty_description(d.master, fill).value() == sched::TerminalLdisc::echo_capacity);
    CHECK(!commit() && !d.s.owed_wakes().outstanding());
    read(d.slave.description);
    read(d.master);
    CHECK(d.s.write_pty_description(d.master, fill).value() == fill.size());
    CHECK(commit() == -OK_EAGAIN);
    d.foreground(d.child);
    d.foreground(d.pid);
    CHECK(d.s.read_pty_description(d.slave.description, fill).value() == fill.size());
    CHECK(commit() == -OK_ENXIO && !buffered());
    CHECK(!d.begin() && commit() == -OK_ENXIO);
    text.field = d.field.field;
    d.mode(d.hidden);
    d.mode(d.echoed);
    CHECK(commit() == -OK_ENXIO && !buffered());
    ++text.field;
    during_copy = [&] { CHECK(commit() == -OK_ENXIO); };
    CHECK(!d.begin() && text.field == d.field.field);
    text.master_fd = d.second()[0];
    CHECK(commit() == -OK_ENXIO && !buffered());
    text.master_fd = d.field.master_fd;
    CHECK(!commit());
    read(d.slave.description);
    CHECK(d.s.close_descriptor(d.files, d.field.master_fd));
    CHECK(commit() == -OK_EBADF && d.s.close_descriptor(d.files, d.slave_fd));
    d.pair();
    CHECK(d.field.master_fd == text.master_fd && !d.begin() && commit() == -OK_ENXIO && !buffered());
    auto ordinary = sized<ok_window_text_field>();
    ordinary.window = d.field.window;
    ordinary.action = OK_WINDOW_FIELD_BEGIN;
    CHECK(!d.program(OK_WINDOW_IOC_SET_TEXT_FIELD, ordinary));
    text.field = ordinary.field;
    CHECK(commit() == -OK_ENXIO && !buffered());
}

void ptmx_conversions(Machine& machine)
{
    PtyDesk d(machine);
    CHECK(d.s.close_descriptor(d.files, d.slave_fd));
    CHECK(d.s.close_descriptor(d.files, d.field.master_fd));
    const auto open = [&](i32 fd, auto attach)
    {
        auto id = d.s.allocate_description({.readable = true, .writable = true, .flags = 2u}).value();
        CHECK(d.s.retain_description(id));
        attach(id);
        CHECK(d.s.install_descriptor(d.files, fd, id) && d.s.release_description(id));
        return id;
    };
    sched::private_pty::Handle endpoint{};
    d.master = open(d.field.master_fd, [&](u16 id) { endpoint = d.s.bind_pty_multiplexer(id).value(); });
    CHECK(d.s.set_pty_lock(d.master, false));
    endpoint.side = sched::private_pty::Side::slave;
    const auto attach = [&](u16 id) { CHECK(d.s.bind_pty_slave(id, endpoint)); };
    d.slave = d.s.terminal_subject(open(d.slave_fd, attach)).value();
    CHECK(d.s.terminal_control(d.slave, {.operation = PtyDesk::Op::acquire}));
    CHECK(!d.begin());
    constexpr i32 alias = 20, second = 21;
    CHECK(d.s.install_descriptor(d.files, alias, d.master));
    CHECK(d.s.close_descriptor(d.files, d.field.master_fd) && d.valid());
    d.field.master_fd = alias;
    open(second, attach);
    CHECK(d.s.close_descriptor(d.files, second) && d.valid());
    ok_window_pty_text text{sizeof(text), 0, alias, 1, d.field.field, {'x'}};
    const auto commit = [&] { return d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, text); };
    CHECK(!commit());
    // A dormant ptmx slave keeps the input and session, but loses its field.
    CHECK(d.s.close_descriptor(d.files, d.slave_fd) && !d.valid());
    CHECK(commit() == -OK_ENXIO && d.begin() == -OK_ENXIO);
    d.slave = d.s.terminal_subject(open(d.slave_fd, attach)).value();
    CHECK(!d.begin() && commit() == -OK_ENXIO);
    CHECK(d.s.terminal(d.slave.terminal)->ldisc.buffered() == 1);
    text.field = d.field.field;
    const auto master = d.s.terminal_subject(d.master).value();
    CHECK(d.s.terminal_control(master, {.operation = PtyDesk::Op::set_now, .termios = tty::raw_pair_termios()}));
    CHECK(!d.valid() && commit() == -OK_ENXIO);
}

// Another process holds the same master: a copy of the descriptor gives it
// neither the field nor the right to end it.
void shared_master(Machine& machine)
{
    PtyDesk d(machine);
    d.mode(d.line);
    const auto pid = static_cast<u32>(d.s.fork_process(d.pid).value());
    auto& copies = d.s.find(pid)->resources();
    CHECK(d.s.set_runnable(pid));
    Program other(machine, 1000, pid);
    auto join = role(OK_WINDOW_ROLE_PROGRAM, d.desktop.desktop);
    CHECK(!other(OK_WINDOW_IOC_CONNECT, join) && !d.begin());
    ok_window_pty_text text{sizeof(text), 0, d.field.master_fd, 1, d.field.field, {'x'}};
    const auto as = [&](u32 caller, Program& program, u32 command, auto record)
    {
        CHECK(d.s.activate(caller));
        const auto result = program(command, record);
        CHECK(d.s.activate(d.pid));
        return result;
    };
    auto taken = d.field;
    taken.field = 0;
    CHECK(as(pid, other, OK_WINDOW_IOC_BEGIN_PTY_FIELD, taken) == -OK_EPERM);
    CHECK(as(pid, other, OK_WINDOW_IOC_WRITE_PTY_TEXT, text) == -OK_ENXIO);
    CHECK(d.valid() && !d.s.terminal(d.slave.terminal)->ldisc.buffered());
    // Its last close of the master, not the program's, hangs the terminal up.
    CHECK(d.s.close_descriptor(d.files, d.field.master_fd) && d.valid());
    CHECK(d.program(OK_WINDOW_IOC_WRITE_PTY_TEXT, text) == -OK_EBADF);
    CHECK(d.s.close_descriptor(copies, d.field.master_fd) && !d.valid());
    CHECK(d.s.close_descriptor(d.files, d.slave_fd) && d.s.close_descriptor(copies, d.slave_fd));
    other.close();
}
