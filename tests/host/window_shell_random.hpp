// Mixed shell, output and engine lifetimes alongside the ordinary client model.
#pragma once

#include "window_shell_tests.hpp"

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
    CHECK(!shell(OK_WINDOW_IOC_CONNECT, join));
    join.role = OK_WINDOW_ROLE_INPUT_METHOD;
    auto grant = sized<ok_window_input_method>();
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
    auto buffer = picture(root.window);
    CHECK(!program(OK_WINDOW_IOC_CREATE_BUFFER, buffer));
    auto present = show(root.window, buffer.buffer);
    CHECK(!program(OK_WINDOW_IOC_PRESENT, present) && shell.poll() && manager.poll());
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
    auto menu = popup(root.window);
    menu.flags = OK_WINDOW_CREATE_GRABBED;
    menu.serial = key.serial;
    CHECK(!program(OK_WINDOW_IOC_CREATE_WINDOW, menu));
    auto move = sized<ok_window_reposition>();
    move.window = menu.window;
    move.width = move.height = 30;
    CHECK(!program(OK_WINDOW_IOC_REPOSITION, move));
    CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, info) && (info.entries[0].flags & OK_WINDOW_DESKTOP_READY));
    CHECK(info.entries[0].activity_ns == 120'000'000'000ULL);
    const auto before = wakes.load();
    retire_process(grant.pid);
    CHECK(wakes.load() > before && method.poll() == module_poll_hup);
    Program replacement(machine, 1000, grant.pid);
    join.role = OK_WINDOW_ROLE_INPUT_METHOD;
    CHECK(replacement(OK_WINDOW_IOC_CONNECT, join) == -OK_EPERM);
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    CHECK(!replacement(OK_WINDOW_IOC_CONNECT, join));
    grant.pid = 0;
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_INPUT_METHOD, grant));
    CHECK(replacement.poll() == module_poll_hup);
    replacement.close();
    CHECK(!manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop));
    CHECK(shell(OK_WINDOW_IOC_GET_TOPLEVEL, task) == -OK_ENXIO && method(OK_WINDOW_IOC_RETURN_KEY, key) == -OK_ENXIO);
    CHECK(seat.release(7));
    for (auto* file : {&shell, &program, &method, &compositor, &manager})
    {
        file->close();
    }
}
