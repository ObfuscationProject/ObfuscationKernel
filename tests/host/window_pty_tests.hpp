// The window node and the scheduler share the real PTY and descriptor locks.
#pragma once

struct PtyDesk
{
    using Op = sched::ConsoleControlOperation;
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
        ok_window_input_method grant{sizeof(grant), desktop.desktop, engine.call.pid, 0};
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
        field.version = OK_WINDOW_PTY_FIELD_VERSION;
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

    void echo(bool on, Op op = Op::set_now)
    {
        auto attributes = tty::raw_pair_termios();
        if (on)
        {
            attributes.lflag |= tty::lflag::echo;
        }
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

    static std::vector<ok_window_event_v2> drain(Program& file)
    {
        std::vector<ok_window_event_v2> events;
        ok_window_event_v2 event{};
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
    CHECK(d.begin() == -OK_ENXIO);
    d.echo(true);
    auto bad = d.field;
    bad.version++;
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
        d.echo(false);
        d.echo(true);
    };
    CHECK(d.begin() == -OK_ENXIO && !d.valid() && !d.engine.poll());
    CHECK(!d.begin() && d.valid());
    const auto offer = d.drain(d.engine);
    CHECK(offer.size() == 1 && offer[0].field == d.field.field && offer[0].values[0] == 12);
    d.type(30);
    d.type(31);
    const auto before = wakes.load();
    d.echo(false);
    CHECK(wakes.load() > before && !d.valid());
    d.type(32);
    d.echo(true);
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
    d.echo(true);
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
            d.echo(true);
            const auto cut = random() % 10;
            const auto change = random() % 6;
            const bool consume = random() & 1;
            const auto transition = [&](unsigned step)
            {
                if (step != cut)
                {
                    return;
                }
                switch (change)
                {
                    case 0:
                    case 1:
                        d.echo(false, change ? Op::set_flush : Op::set_drain);
                        if (change)
                        {
                            d.echo(true);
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
                        d.echo(true);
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
                d.echo(false);
                sync.arrive_and_wait();
            }
        }
    );
    for (unsigned i = 0; i < rounds; ++i)
    {
        d.echo(true);
        CHECK(!d.begin());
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
    CHECK(!test::lock_violations());
}
#endif
