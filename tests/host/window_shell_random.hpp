// Mixed shell, output and engine lifetimes alongside the ordinary client model.
#pragma once

#include "window_shell_tests.hpp"

// A and B share one toplevel. The event stream alone chooses the recipient.
void random_field_orders(u32 seed)
{
    std::mt19937 random(seed);
    const auto coin = [&] { return random() & 1U; };
    for (u32 round = 0; round < 96; ++round)
    {
        Typing desk;
        auto& s = desk.service;
        auto& p = desk.program;
        auto& e = desk.engine;
        auto& f = desk.field;
        const auto order = round % 16;
        Retired retired{};
        const auto valid = [&]
        {
            const bool client = desk.operation(p, OK_WINDOW_FIELD_CHECK, 19).ok();
            CHECK(client == desk.operation(e, OK_WINDOW_FIELD_CHECK, 17).ok());
            CHECK(!desk.operation(p, OK_WINDOW_FIELD_CHECK, 20));
            CHECK(!desk.operation(e, OK_WINDOW_FIELD_CHECK, 18));
            return client;
        };
        if (order < 3)
        {
            CHECK(s.set_text_field(p, f, true) && !valid());
            const auto pending = f;
            f.field = 0;
            if (!order)
            {
                desk.enable();
            }
            else if (order == 1)
            {
                s.retire_process(19, retired);
                CHECK(e.ended);
            }
            else
            {
                desk.press(15);
            }
            CHECK(!s.finish_field(p, pending, coin()) && valid() == !order);
            desk.finish_typing();
            continue;
        }
        desk.enable();
        CHECK(valid());
        if (order == 3)
        {
            const auto menu_size = 1 + random() % 256;
            auto menu = toplevel(menu_size, menu_size);
            menu.kind = OK_WINDOW_KIND_CANDIDATE;
            menu.field = f.field;
            const auto id = desk.window(e, menu).value();
            const u32 width = 60 + random() % 180, height = 60 + random() % 180;
            CHECK(s.set_screen(desk.compositor, Desk::screen(width, height)));
            f.action = OK_WINDOW_FIELD_UPDATE;
            f.caret = {static_cast<u32>(random() % 200), static_cast<u32>(random() % 100), 1, 16};
            CHECK(s.set_text_field(p, f));
            const auto config = desk.only(e, OK_WINDOW_EVENT_CONFIGURE).front();
            const auto* v = config.values;
            CHECK(config.window == id && v[2] >= 0 && v[3] >= 0);
            CHECK(v[0] + v[2] <= static_cast<i32>(width) && v[1] + v[3] <= static_cast<i32>(height));
            auto buf = desk.buffer(e, picture(id, v[0], v[1])).value();
            CHECK(s.present(e, show(id, buf.buffer)));
            CHECK(desk.look().back().window == id);
            CHECK(s.lock_desktop(desk.manager, desk.desktop_number, 1) && !valid() && desk.look().empty());
            CHECK(desk.only(e, OK_WINDOW_EVENT_DISMISSED).size() == 1);
            desk.finish_typing();
            continue;
        }

        if (order == 12)
        {
            const auto choice = coin();
            auto menu = toplevel(80, 40);
            menu.kind = OK_WINDOW_KIND_CANDIDATE;
            menu.field = f.field;
            desk.paint(e, desk.window(e, menu).value());
            desk.press(31);
            if (choice)
            {
                desk.release(31);
            }
            for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
            {
                desk.click(63 + random() % 30, 93 + random() % 20);
            }
            CHECK(e.queue_lost && desk.only(e, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
            CHECK(!valid() && !e.queue_lost);
            desk.release(31);
            CHECK(desk.only(p, OK_WINDOW_EVENT_KEY).size() == 2);
            desk.finish_typing();
            continue;
        }
        if (order == 13)
        {
            desk.press(32);
            const auto offered = desk.only(e, OK_WINDOW_EVENT_KEY).front();
            desk.press(33);
            if (coin())
            {
                desk.release(33);
            }
            const bool forward = coin();
            CHECK(desk.answer(offered.serial, forward ? OK_WINDOW_KEY_FORWARD : OK_WINDOW_KEY_CONSUME));
            CHECK(desk.only(e, OK_WINDOW_EVENT_KEY).empty());
            s.tick(method_patience_milliseconds * 1'000'000ULL + random() % 1000);
            CHECK(!valid() && !desk.dispatched(offered.serial));
            desk.release(32);
            desk.release(33);
            CHECK(desk.only(p, OK_WINDOW_EVENT_KEY).size() == (forward ? 4 : 2));
            desk.finish_typing();
            continue;
        }
        if (order >= 14)
        {
            desk.press(30);
            auto old = f;
            if (coin())
            {
                desk.release(30);
            }
            if (order == 14)
            {
                s.retire_process(19, retired);
                CHECK(e.ended);
            }
            else
            {
                CHECK(desk.designate(0));
            }
            CHECK(!valid());
            desk.close(e);
            desk.connect_engine();
            desk.release(30);
            const auto direct = desk.only(p, OK_WINDOW_EVENT_KEY);
            CHECK(direct.size() == 2 && direct[0].field == old.field);
            desk.enable();
            CHECK(f.field != old.field && valid());
            old.action = OK_WINDOW_FIELD_CHECK;
            old.peer_pid = 17;
            old.caret = {};
            CHECK(!s.set_text_field(e, old));
            desk.finish_typing();
            continue;
        }

        const u32 code = 30 + random() % 6;
        desk.press(code);
        const auto serial = p.desktop->input_serial;
        const bool early = coin();
        if (early)
        {
            desk.release(code);
        }
        const bool answer = order >= 8;
        const bool consume = answer && coin();
        if (answer || coin())
        {
            const auto keys = desk.only(e, OK_WINDOW_EVENT_KEY);
            CHECK(keys.size() == 1 + static_cast<usize>(early) && keys[0].field == f.field && keys[0].serial == serial);
        }
        if (answer)
        {
            CHECK(desk.answer(serial, consume ? OK_WINDOW_KEY_CONSUME : OK_WINDOW_KEY_FORWARD));
            CHECK(!desk.dispatched(serial));
        }
        if (order == 4)
        {
            const auto old = f;
            desk.enable();
            auto stale = old;
            stale.action = OK_WINDOW_FIELD_END;
            stale.caret = {};
            CHECK(!s.set_text_field(p, stale) && valid() && f.field != old.field);
            desk.release(code);
            CHECK(desk.only(p, OK_WINDOW_EVENT_KEY).empty());
            desk.finish_typing();
            continue;
        }
        const bool tab = order % 2;
        if (order == 5)
        {
            s.tick(method_patience_milliseconds * 1'000'000ULL);
        }
        if (!tab)
        {
            desk.go(65 + random() % 80, 65 + random() % 30);
        }
        const auto change = tab ? 15U : left_button;
        desk.press(change);
        CHECK(!valid() && !desk.answer(serial));
        if (order == 6 || order == 9)
        {
            s.retire_process(19, retired);
            CHECK(e.ended);
        }
        else if (order == 7 || order == 10)
        {
            CHECK(desk.designate(0) && e.ended);
        }
        desk.press(40);
        desk.release(40);
        desk.release(change);
        if (!early)
        {
            desk.release(code);
        }
        if (!e.ended)
        {
            CHECK(desk.only(e, OK_WINDOW_EVENT_KEY).empty());
        }
        bool secret = false;
        u32 original = 0, local = 0, releases = 0;
        for (const auto& event : desk.events(p))
        {
            if (event.serial == serial
                && (event.type == OK_WINDOW_EVENT_KEY_CONSUMED || event.type == OK_WINDOW_EVENT_KEY))
            {
                if (event.type == OK_WINDOW_EVENT_KEY && !event.values[1])
                {
                    ++releases;
                    continue;
                }
                CHECK(!secret && event.field == f.field && (event.type == OK_WINDOW_EVENT_KEY_CONSUMED) == consume);
                ++original;
            }
            else if ((event.type == OK_WINDOW_EVENT_BUTTON || event.type == OK_WINDOW_EVENT_KEY) && event.values[1])
            {
                CHECK(!event.field);
                if (event.values[0] == static_cast<i32>(change))
                {
                    secret = true;
                }
                else
                {
                    CHECK(secret && event.values[0] == 40);
                    ++local;
                }
            }
        }
        CHECK(original == 1 && local == 1 && releases == !consume);
        desk.finish_typing();
    }
}

void random_shell_requests(u32 seed)
{
    Typing desk;
    auto& s = desk.service;
    auto& engine = desk.engine;
    std::mt19937 random(seed);
    const auto below = [&](u32 maximum) { return static_cast<u32>(random() % maximum); };
    auto panel = desk.layer(OK_WINDOW_LAYER_PANEL);
    panel.anchors = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    panel.height = panel.exclusive = 20;
    CHECK(s.set_layer(desk.shell, panel));
    desk.paint(desk.shell, panel.window);
    const auto root = desk.field.window;
    auto move = sized<ok_window_reposition>();
    move.window = desk.window(desk.program, popup(root)).value();
    desk.paint(desk.program, move.window);
    auto task = sized<ok_window_task>();
    task.window = root;
    std::set<u32> down;
    u32 candidate{};
    for (u32 step = 0; step < 600; ++step)
    {
        s.tick(50'000'000ULL * step);
        switch (below(15))
        {
            case 0:
                panel.exclusive = below(80);
                CHECK(s.set_layer(desk.shell, panel));
                break;
            case 1:
                CHECK(s.set_screen(desk.compositor, Desk::screen(300 + below(500), 200 + below(400))));
                break;
            case 2:
                task.action = 1 + below(3);
                CHECK(s.task(desk.shell, task));
                break;
            case 3:
            {
                auto state = sized<ok_window_set>();
                state.fields = OK_WINDOW_SET_STATE;
                state.window = root;
                state.state = below(4);
                CHECK(s.set_window(desk.program, state));
                break;
            }
            case 4:
                CHECK(s.show_desktop(desk.manager, below(3) ? desk.desktop_number : desk.greeter));
                break;
            case 5:
                if (below(2))
                {
                    desk.field.field = 0;
                    desk.field.caret.x = below(200);
                    CHECK(s.set_text_field(desk.program, desk.field).ok() == (s.focused() != nullptr));
                }
                else if (desk.operation(desk.program, OK_WINDOW_FIELD_END))
                {
                    desk.field.field = 0;
                }
                break;
            case 6:
                desk.close(engine);
                desk.connect_engine();
                candidate = 0;
                break;
            case 7:
            {
                if (candidate)
                {
                    CHECK(desk.destroy_window(engine, candidate));
                    candidate = 0;
                }
                auto menu = toplevel(80, 40);
                menu.kind = OK_WINDOW_KIND_CANDIDATE;
                menu.field = desk.field.field;
                if (auto result = desk.window(engine, menu))
                {
                    candidate = result.value();
                    desk.paint(engine, candidate);
                }
                break;
            }
            case 8:
                move.token = step + 1;
                move.x = static_cast<i32>(below(16385)) - 8192;
                move.y = static_cast<i32>(below(16385)) - 8192;
                move.width = 1 + below(1000);
                move.height = 1 + below(800);
                static_cast<void>(s.reposition(desk.program, move));
                break;
            case 9:
                for (const auto& key : desk.only(engine, OK_WINDOW_EVENT_KEY))
                {
                    if (key.values[1])
                    {
                        CHECK(desk.field.field && desk.field.field == key.field && key.window == root);
                        auto answer = sized<ok_window_return_key>();
                        answer.field = key.field;
                        answer.serial = key.serial;
                        answer.action = 1 + below(2);
                        CHECK(s.return_key(engine, answer));
                        CHECK(!s.return_key(engine, answer));
                    }
                }
                break;
            default:
                s.key(30 + below(5), below(2), step * 50);
                break;
        }
        for (const auto& key : desk.events(desk.program))
        {
            if (key.type == OK_WINDOW_EVENT_KEY)
            {
                CHECK(key.window == root);
                CHECK(key.values[1] ? down.insert(key.serial).second : down.erase(key.serial) == 1);
            }
            if (key.type == OK_WINDOW_EVENT_KEY_CONSUMED || (key.type == OK_WINDOW_EVENT_KEY && key.values[2]))
            {
                CHECK(key.field == desk.field.field && desk.dispatched(key.serial));
            }
        }
        const auto output = desk.output();
        const auto& work = output.work;
        CHECK(
            work.y == panel.exclusive && work.height == output.height - panel.exclusive && work.width == output.width
        );
        auto entry = sized<ok_window_toplevel>();
        CHECK(s.get_toplevel(desk.shell, entry) && entry.window == root && entry.state == desk.at(root).state);
        CHECK(s.get_toplevel(desk.shell, entry) && !entry.window);
        for (auto* w = desk.program.desktop->bottom; w; w = w->above)
        {
            CHECK(desk.program.desktop->index->slots[w->number % 256] == w);
            if (w->state & OK_WINDOW_STATE_MAXIMIZED)
            {
                CHECK(
                    w->height == work.height - 2 * Desk::border - Desk::title
                    && w->width == work.width - 2 * Desk::border
                );
            }
            if (w->parent && !w->dismissed)
            {
                const auto x = w->x + w->parent->x;
                const auto y = w->y + w->parent->y;
                CHECK(
                    x >= 0 && y >= static_cast<i32>(work.y) && x + w->width <= work.width
                    && y + w->height <= output.height
                );
            }
        }
        desk.events(desk.shell);
    }
    desk.close(engine);
    for (u32 key = 30; key < 35; ++key)
    {
        desk.release(key);
    }
    for (const auto& key : desk.only(desk.program, OK_WINDOW_EVENT_KEY))
    {
        CHECK(key.values[1] ? down.insert(key.serial).second : down.erase(key.serial) == 1);
    }
    CHECK(down.empty());
    desk.close(desk.shell);
    desk.finish();
}

void shell_node(Machine& machine)
{
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    Program manager(machine, 0), compositor(machine, 71, 7), shell(machine, 1000, 4), program(machine, 1000, 5),
        original(machine, 1000, 6);
    auto join = role(OK_WINDOW_ROLE_MANAGER);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    CHECK(!manager(OK_WINDOW_IOC_CONNECT, join) && !manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop));
    CHECK(!manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop));
    join = role(OK_WINDOW_ROLE_COMPOSITOR);
    CHECK(!compositor(OK_WINDOW_IOC_CONNECT, join));
    auto screen = Desk::screen(640, 480);
    CHECK(!compositor(OK_WINDOW_IOC_SET_SCREEN, screen));
    join = role(OK_WINDOW_ROLE_SHELL, desktop.desktop);
    ok_window_designate shell_grant{sizeof(shell_grant), desktop.desktop, 4, 0};
    CHECK(shell(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_SHELL, shell_grant));
    CHECK(!shell(OK_WINDOW_IOC_CONNECT, join));
    CHECK(manager(OK_WINDOW_IOC_DESIGNATE_SHELL, shell_grant) == -OK_EBUSY);
    join.role = OK_WINDOW_ROLE_INPUT_METHOD;
    auto grant = sized<ok_window_designate>();
    grant.desktop = desktop.desktop;
    grant.pid = 6;
    CHECK(original(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    CHECK(program(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant) == -OK_EPERM);
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    original.call.pid = 8;
    CHECK(original(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    original.call.pid = grant.pid;
    CHECK(!original(OK_WINDOW_IOC_CONNECT, join));
    join.role = OK_WINDOW_ROLE_PROGRAM;
    CHECK(!program(OK_WINDOW_IOC_CONNECT, join));
    auto output = sized<ok_window_output>();
    CHECK(!program(OK_WINDOW_IOC_GET_OUTPUT, output) && output.width == 640);
    auto info = sized<ok_window_desktops>();
    CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, info) && info.count == 1);
    CHECK(program(OK_WINDOW_IOC_GET_DESKTOPS, info) == -OK_EPERM);
    auto root = toplevel();
    CHECK(!program(OK_WINDOW_IOC_CREATE_WINDOW, root));
    auto budget = sized<ok_window_budget>();
    CHECK(!program(OK_WINDOW_IOC_GET_BUDGET, budget) && budget.max_pixels == 1022U * 1024);
    CHECK(budget.pair_pixels == budget.max_pixels);
    auto large = picture(root.window, 1280, 1024);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, large) == -OK_EOVERFLOW);
    auto buffer = picture(root.window);
    CHECK(!program(OK_WINDOW_IOC_CREATE_BUFFER, buffer));
    auto present = show(root.window, buffer.buffer);
    CHECK(!program(OK_WINDOW_IOC_PRESENT, present) && shell.poll() && manager.poll());
    for (auto* file : {&manager, &compositor, &shell, &original})
    {
        const auto pid = file->call.pid;
        const auto ready = file->poll();
        ok_window_event event{};
        file->call.pid = pid + 100;
        CHECK(file->poll() == module_poll_err && file->read(&event, sizeof(event)) == -OK_EPERM);
        CHECK(file->number(OK_WINDOW_IOC_GET_DESKTOPS, 0) == -OK_EPERM);
        CHECK(file->number(OK_WINDOW_IOC_SET_LAYER, 0) == -OK_EPERM);
        CHECK(file->number(OK_WINDOW_IOC_SET_SCREEN, 0) == -OK_EPERM);
        ModuleMapping denied{};
        CHECK(file->file->operations->mmap(*file->file, file->call, {}, denied) == -OK_EPERM);
        file->call.pid = pid;
        CHECK(file->poll() == ready);
    }
    program.call.pid = 98;
    CHECK(program.poll() && !program(OK_WINDOW_IOC_GET_OUTPUT, output));
    program.call.pid = 5;
    auto task = sized<ok_window_toplevel>();
    CHECK(!shell(OK_WINDOW_IOC_GET_TOPLEVEL, task) && task.window == root.window && task.pid == 5);
    auto close = sized<ok_window_task>();
    close.window = root.window;
    close.action = OK_WINDOW_TASK_CLOSE;
    CHECK(!shell(OK_WINDOW_IOC_TASK, close));
    auto panel = ShellDesk::surface();
    CHECK(!shell(OK_WINDOW_IOC_CREATE_WINDOW, panel));
    auto options = sized<ok_window_layer>();
    options.window = panel.window;
    options.layer = OK_WINDOW_LAYER_PANEL;
    options.anchors = 15;
    CHECK(!shell(OK_WINDOW_IOC_SET_LAYER, options));
    auto field = sized<ok_window_text_field>();
    field.window = root.window;
    field.action = OK_WINDOW_FIELD_BEGIN;
    program.call.pid = 9;
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_EPERM);
    program.call.pid = 5;
    read_only_record = reinterpret_cast<uptr>(&field);
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_EFAULT && !original.poll());
    read_only_record = 0;
    stores_until_fault = 0;
    during_copy = [&] { CHECK(!original.poll()); };
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_EFAULT && !original.poll());
    // Revocation during the store must also cancel an unpublished generation.
    Program successor(machine, 1000, 16);
    during_copy = [&]
    {
        grant.pid = 16;
        CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
        CHECK(original.poll() == module_poll_hup);
    };
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_ENXIO && field.field);
    field.field = 0;
    original.close();
    Program method(machine, 1000, 6);
    grant.pid = 6;
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    successor.close();
    join.role = OK_WINDOW_ROLE_INPUT_METHOD;
    CHECK(!method(OK_WINDOW_IOC_CONNECT, join) && !method.poll());
    auto newer = field;
    during_copy = [&]
    {
        CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, newer));
        stores_until_fault = 0;
    };
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_EFAULT && newer.field);
    auto live = newer;
    live.action = OK_WINDOW_FIELD_CHECK;
    live.peer_pid = grant.pid;
    CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, live));
    live.action = OK_WINDOW_FIELD_END;
    live.peer_pid = 0;
    CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, live));
    ok_window_event reset{};
    CHECK(
        method.read(&reset, sizeof(reset)) == sizeof(reset) && reset.type == OK_WINDOW_EVENT_TEXT_FIELD && !reset.field
    );
    auto next = field;
    during_copy = [&]
    {
        CHECK(!method.poll());
        CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, next) && next.field);
    };
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, field) == -OK_ENXIO && field.field != next.field);
    field = next;
    auto check = field;
    check.action = OK_WINDOW_FIELD_CHECK;
    check.peer_pid = grant.pid;
    CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, check));
    program.call.pid = 9;
    CHECK(program(OK_WINDOW_IOC_SET_TEXT_FIELD, check) == -OK_EPERM);
    program.call.pid = 5;
    check.peer_pid = 5;
    CHECK(!method(OK_WINDOW_IOC_SET_TEXT_FIELD, check));
    method.call.pid = 9;
    CHECK(method(OK_WINDOW_IOC_SET_TEXT_FIELD, check) == -OK_EPERM);
    method.call.pid = grant.pid;
    keyboard.type(30, 1);
    keyboard.type(30, 0);
    CHECK(!seat.service(120'000'000'000ULL));
    ok_window_event events[8]{};
    method.call.pid = 8;
    CHECK(method.read(events, sizeof(events)) == -OK_EPERM);
    method.call.pid = grant.pid;
    CHECK(method.read(events, sizeof(events)) == 3 * sizeof(events[0]));
    CHECK(events[0].type == OK_WINDOW_EVENT_TEXT_FIELD && events[1].type == OK_WINDOW_EVENT_KEY);
    auto key = sized<ok_window_return_key>();
    key.field = field.field;
    key.serial = events[1].serial;
    key.action = OK_WINDOW_KEY_FORWARD;
    CHECK(!method(OK_WINDOW_IOC_RETURN_KEY, key));
    program.call.pid = 9;
    CHECK(program.read(events, sizeof(events)) == -OK_EPERM);
    program.call.pid = 5;
    auto menu = popup(root.window);
    menu.flags = OK_WINDOW_CREATE_GRABBED;
    menu.serial = key.serial;
    CHECK(!program(OK_WINDOW_IOC_CREATE_WINDOW, menu));
    auto move = sized<ok_window_reposition>();
    move.window = menu.window;
    move.width = move.height = 30;
    move.token = 42;
    CHECK(!program(OK_WINDOW_IOC_REPOSITION, move));
    CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, info) && (info.entries[0].flags & OK_WINDOW_DESKTOP_READY));
    CHECK(info.entries[0].activity_ns == 120'000'000'000ULL);
    const auto before = wakes.load();
    retire_process(grant.pid);
    CHECK(wakes.load() > before && method.poll() == module_poll_hup);
    program.call.pid = 9;
    CHECK(program.read(events, sizeof(events)) == -OK_EPERM);
    program.call.pid = 5;
    bool delivered = false;
    do
    {
        CHECK(program.read(events, sizeof(events[0])) == sizeof(events[0]));
        if (events[0].type == OK_WINDOW_EVENT_KEY && events[0].values[1])
        {
            CHECK(!delivered && events[0].serial == key.serial && events[0].field == field.field);
            delivered = true;
        }
    } while (events[0].type != OK_WINDOW_EVENT_TEXT_FIELD);
    CHECK(delivered && !events[0].field);
    Program replacement(machine, 1000, grant.pid);
    join.role = OK_WINDOW_ROLE_INPUT_METHOD;
    CHECK(replacement(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    CHECK(!replacement(OK_WINDOW_IOC_CONNECT, join));
    field.field = 0;
    CHECK(!program(OK_WINDOW_IOC_SET_TEXT_FIELD, field));
    retire_process(program.call.pid);
    program.call.pid = 9;
    CHECK(program.poll() == module_poll_hup && program.read(events, sizeof(events)) == -OK_ENXIO);
    grant.pid = 0;
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    CHECK(replacement.poll() == module_poll_hup);
    replacement.close();
    CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, info));
    CHECK(info.entries[0].shell_pid == 4 && info.entries[0].shell);
    ok_window_retire_shell retire{sizeof(retire), desktop.desktop, info.entries[0].shell};
    manager.call.pid = 11;
    CHECK(manager(OK_WINDOW_IOC_RETIRE_SHELL, retire) == -OK_EPERM);
    manager.call.pid = 1;
    CHECK(!manager(OK_WINDOW_IOC_RETIRE_SHELL, retire) && shell.poll() == module_poll_hup);
    shell_grant.flags = OK_WINDOW_DESIGNATE_NEXT_OPEN;
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_SHELL, shell_grant));
    retire_process(4);
    Program stale(machine, 1000, 4);
    CHECK(stale(OK_WINDOW_IOC_CONNECT, join = role(OK_WINDOW_ROLE_SHELL, desktop.desktop)) == -OK_EPERM);
    stale.close();
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_SHELL, shell_grant));
    Program rival(machine, 1000, 25), fresh(machine, 1000, 4);
    CHECK(rival(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    rival.close();
    join = role(OK_WINDOW_ROLE_SHELL, desktop.desktop);
    CHECK(!fresh(OK_WINDOW_IOC_CONNECT, join));
    CHECK(manager(OK_WINDOW_IOC_RETIRE_SHELL, retire) == -OK_ENXIO && !fresh.poll());
    fresh.close();
    CHECK(!manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop));
    CHECK(shell(OK_WINDOW_IOC_GET_TOPLEVEL, task) == -OK_ENXIO && method(OK_WINDOW_IOC_RETURN_KEY, key) == -OK_ENXIO);
    CHECK(seat.release(7));
    for (auto* file : {&shell, &program, &method, &compositor, &manager})
    {
        file->close();
    }
}

// Old files stay open until the end. Old mappings hold back only the share they use.
void random_recovery(Machine& machine, u32 seed)
{
    std::mt19937 random(seed);
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    std::vector<std::unique_ptr<Program>> files;
    auto open = [&](u32 uid, u32 pid, u32 kind = 0, u32 number = 0) -> Program&
    {
        auto& file = *files.emplace_back(std::make_unique<Program>(machine, uid, pid));
        auto join = role(kind, number);
        CHECK(!kind || !file(OK_WINDOW_IOC_CONNECT, join));
        return file;
    };
    auto inherited = [&](Program& file)
    {
        const auto opener = file.call.pid, ready = file.poll();
        file.call.pid = 500 + random() % 100;
        ok_window_event event{};
        CHECK(file.poll() == module_poll_err && file.read(&event, sizeof(event)) == -OK_EPERM);
        CHECK(file.number(OK_WINDOW_IOC_GET_OUTPUT, 0) == -OK_EPERM);
        file.call.pid = opener;
        CHECK(file.poll() == ready);
    };
    auto* manager = &open(0, 2, OK_WINDOW_ROLE_MANAGER);
    auto& compositor = open(71, 7, OK_WINDOW_ROLE_COMPOSITOR);
    auto screen = Desk::screen(1024, 510);
    CHECK(!compositor(OK_WINDOW_IOC_SET_SCREEN, screen));
    auto desk = sized<ok_window_desktop>(), lock = desk;
    desk.uid = 1000;
    lock.uid = 1200;
    lock.flags = OK_WINDOW_DESKTOP_GREETER;
    CHECK(!(*manager)(OK_WINDOW_IOC_CREATE_DESKTOP, desk) && !(*manager)(OK_WINDOW_IOC_CREATE_DESKTOP, lock));
    CHECK(!manager->number(OK_WINDOW_IOC_SHOW_DESKTOP, desk.desktop));
    auto beside = sized<ok_window_desktop>();
    beside.uid = 1300;
    CHECK(!(*manager)(OK_WINDOW_IOC_CREATE_DESKTOP, beside));
    auto& neighbour = open(beside.uid, 202, OK_WINDOW_ROLE_PROGRAM, beside.desktop);

    std::vector<Program*> clients;
    for (u32 i = 0; i < OK_WINDOW_MAX_CONNECTIONS; ++i)
    {
        clients.push_back(&open(desk.uid, 100 + i / 64, OK_WINDOW_ROLE_PROGRAM, desk.desktop));
    }
    auto& greeter = open(lock.uid, 200, OK_WINDOW_ROLE_PROGRAM, lock.desktop);
    while (files.size() < ordinary_connections)
    {
        open(1500, 201);
    }
    CHECK(code(machine.table.open_node(machine.node, 2, greeter.call).status()) == StatusCode::no_space);
    std::vector<u32> ids;
    for (u32 i = 0; i < OK_WINDOW_MAX_PROGRAM_WINDOWS; ++i)
    {
        auto window = toplevel();
        CHECK(!(*clients[(i < 128 ? 0 : 64) + i % 2])(OK_WINDOW_IOC_CREATE_WINDOW, window));
        ids.push_back(window.window);
    }
    auto window = toplevel();
    CHECK((*clients.back())(OK_WINDOW_IOC_CREATE_WINDOW, window) == -OK_ENOSPC);
    CHECK(!greeter(OK_WINDOW_IOC_CREATE_WINDOW, window));
    const auto budget = [](Program& client)
    {
        auto record = sized<ok_window_budget>();
        CHECK(!client(OK_WINDOW_IOC_GET_BUDGET, record));
        return record;
    };
    // Two programs reach the desktop's limit, a neighbour takes what is left for
    // ordinary desktops and the greeter the rest.
    auto& owner = *clients.front();
    const auto fill = [&](Program& client, u32 first, u32 step)
    {
        for (u32 count = 0; const auto pixels = budget(client).available_pixels; ++count)
        {
            auto request = picture(first + count / OK_WINDOW_MAX_BUFFERS * step, 1024, pixels / 1024);
            CHECK(!client(OK_WINDOW_IOC_CREATE_BUFFER, request));
            if (!count)
            {
                auto present = show(first, request.buffer);
                CHECK(!client(OK_WINDOW_IOC_PRESENT, present));
            }
        }
        auto extra = picture(first, 1, 1);
        CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, extra) == -OK_ENOSPC);
    };
    std::array<unsigned, 3> filling{0, 1, 2};
    std::shuffle(filling.begin(), filling.end(), random);
    for (const auto who : filling)
    {
        if (who == 0)
        {
            fill(*clients[64], ids[128], 2);
            fill(owner, ids[0], 2);
        }
        else
        {
            auto& client = who == 1 ? neighbour : greeter;
            auto own = toplevel();
            for (u32 i = 0; i < 3; ++i)
            {
                CHECK(!client(OK_WINDOW_IOC_CREATE_WINDOW, own));
            }
            fill(client, own.window - 2, 1);
        }
    }
    for (auto* client : {clients[1], &neighbour, &greeter})
    {
        CHECK(!budget(*client).available_pixels);
    }
    auto next = sized<ok_window_desktop>();
    next.uid = 1500;
    CHECK((*manager)(OK_WINDOW_IOC_CREATE_DESKTOP, next) == -OK_ENOSPC);
    // The screen changes all the same, and changes back.
    auto larger = Desk::screen(1024, 600);
    CHECK(!compositor(OK_WINDOW_IOC_SET_SCREEN, larger) && !compositor(OK_WINDOW_IOC_SET_SCREEN, screen));
    std::vector<u32> tickets;
    for (u32 i = 0; i < user::module_mapping_capacity; ++i)
    {
        auto slot = areas.reserve(clients[i % 4], 4096, 8192, desk.uid + i / 2048);
        CHECK(slot);
        tickets.push_back(slot.value());
    }
    CHECK(!areas.reserve(&greeter, 4096, 8192, lock.uid));
    std::array<std::vector<std::pair<Program*, void*>>, 3> mappings;
    const auto unmap = [](std::pair<Program*, void*> mapped)
    { mapped.first->file->operations->map_close(*mapped.first->file, mapped.second); };
    Program* previous[3]{};
    std::array<u32, 3> shares{};
    for (u32 generation = 0; generation < 2; ++generation)
    {
        if (generation)
        {
            retire_process(manager->call.pid);
            CHECK(manager->poll() == module_poll_hup);
            manager = &open(0, 3, OK_WINDOW_ROLE_MANAGER);
        }
        inherited(*manager);
        inherited(compositor);
        std::array<unsigned, 3> order{0, 1, 2};
        std::shuffle(order.begin(), order.end(), random);
        for (auto index : order)
        {
            const bool engine = index == 2;
            auto& target = index == 1 ? lock : desk;
            if (generation && !engine)
            {
                auto list = sized<ok_window_desktops>();
                CHECK(!(*manager)(OK_WINDOW_IOC_GET_DESKTOPS, list) && list.count == 3);
                const auto* const entry = std::find_if(
                    list.entries,
                    list.entries + 3,
                    [&](const auto& item) { return item.desktop == target.desktop; }
                );
                ok_window_retire_shell retire{sizeof(retire), target.desktop, entry->shell};
                CHECK(!(*manager)(OK_WINDOW_IOC_RETIRE_SHELL, retire));
            }
            const u32 pid = generation ? 300 + index : (index == 1 ? 200 : engine ? 101 : 100);
            ok_window_designate grant{sizeof(grant), target.desktop, pid, OK_WINDOW_DESIGNATE_NEXT_OPEN};
            CHECK(!(*manager)(engine ? OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD : OK_WINDOW_IOC_DESIGNATE_SHELL, grant));
            if (generation)
            {
                CHECK(previous[index]->poll() == module_poll_hup);
            }
            auto& service =
                open(target.uid, pid, engine ? OK_WINDOW_ROLE_INPUT_METHOD : OK_WINDOW_ROLE_SHELL, target.desktop);
            previous[index] = &service;
            auto surface = ShellDesk::surface();
            if (engine)
            {
                auto field = sized<ok_window_text_field>();
                field.action = OK_WINDOW_FIELD_BEGIN;
                field.window = ids[0];
                CHECK(!owner(OK_WINDOW_IOC_SET_TEXT_FIELD, field));
                surface = toplevel(screen.width, screen.height);
                surface.kind = OK_WINDOW_KIND_CANDIDATE;
                surface.field = field.field;
            }
            CHECK(!service(OK_WINDOW_IOC_CREATE_WINDOW, surface));
            if (!engine)
            {
                auto layer = sized<ok_window_layer>();
                layer.window = surface.window;
                layer.layer = index ? OK_WINDOW_LAYER_LOCK : OK_WINDOW_LAYER_PANEL;
                layer.anchors = 15;
                CHECK(!service(OK_WINDOW_IOC_SET_LAYER, layer));
            }
            inherited(service);
            auto& passed = *clients[1 + random() % (clients.size() - 1)];
            const auto pid_before = passed.call.pid;
            passed.call.pid = pid;
            auto output = sized<ok_window_output>();
            CHECK(!passed(OK_WINDOW_IOC_GET_OUTPUT, output) && output.height == screen.height);
            passed.call.pid = pid_before;
            CHECK(!budget(service).available_pixels);
            auto ordinary = picture(surface.window, 1, 1);
            CHECK(service(OK_WINDOW_IOC_CREATE_BUFFER, ordinary) == -OK_ENOSPC);
            while (!mappings[index].empty())
            {
                CHECK(budget(service).service_pixels < shares[index]);
                unmap(mappings[index].back());
                mappings[index].pop_back();
            }
            auto& share = shares[index];
            CHECK(!generation || budget(service).service_pixels == share);
            share = budget(service).service_pixels;
            CHECK(engine ? share == 126 * 1024 : share == screen.width * screen.height);
            const u32 count = 1 + random() % 2;
            for (u32 i = 0; i < count; ++i)
            {
                auto pixels = picture(surface.window, 1024, count == 1 ? share / 1024 : share / 2048 - 1);
                pixels.flags = OK_WINDOW_BUFFER_SERVICE;
                if (random() & 1U)
                {
                    stores_until_fault = 0;
                    CHECK(service(OK_WINDOW_IOC_CREATE_BUFFER, pixels) == -OK_EFAULT);
                }
                CHECK(!service(OK_WINDOW_IOC_CREATE_BUFFER, pixels));
                ModuleMapping mapping{};
                CHECK(!service.file->operations
                           ->mmap(*service.file, service.call, {pixels.offset, pixels.length, 3, 1}, mapping));
                const auto begin = 4096 + i * (1U << 24);
                auto slot =
                    areas.reserve(&service, begin, begin + pixels.length, target.uid, false, mapping.service_picture);
                CHECK(slot && mapping.service_picture);
                tickets.push_back(slot.value());
                mappings[index].emplace_back(&service, mapping.object);
                auto present = show(surface.window, pixels.buffer);
                CHECK(!service(OK_WINDOW_IOC_PRESENT, present));
            }
            auto more = picture(surface.window, 1024, 2);
            more.flags = OK_WINDOW_BUFFER_SERVICE;
            CHECK(service(OK_WINDOW_IOC_CREATE_BUFFER, more) == -OK_ENOSPC);
        }
    }
    CHECK(!manager->number(OK_WINDOW_IOC_END_DESKTOP, desk.desktop));
    CHECK(!manager->number(OK_WINDOW_IOC_END_DESKTOP, lock.desktop));
    CHECK(!manager->number(OK_WINDOW_IOC_END_DESKTOP, beside.desktop));
    std::shuffle(tickets.begin(), tickets.end(), random);
    for (auto slot : tickets)
    {
        areas.cancel(slot);
    }
    for (auto& last : mappings)
    {
        std::for_each(last.begin(), last.end(), unmap);
    }
    CHECK(seat.release(7));
    std::shuffle(files.begin(), files.end(), random);
    for (auto& file : files)
    {
        file->close();
    }
}
