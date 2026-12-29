// Uses the hosted window service fixtures in window_service_tests.cpp.
#pragma once

void client_frame()
{
    Desk desk;
    auto request = toplevel(200, 100);
    request.flags = ~0U;
    CHECK(!desk.window(desk.program, request));
    request.flags = OK_WINDOW_CREATE_UNDECORATED;
    const auto id = desk.window(desk.program, request).value();
    auto menu = popup(id);
    menu.flags = request.flags;
    CHECK(!desk.window(desk.program, menu));
    desk.draw(desk.program, id, 200, 100);
    const auto entry = desk.look().front();
    CHECK(entry.flags & OK_WINDOW_SCENE_UNDECORATED);
    desk.click(entry.x + 190, entry.y - 1);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLOSE).empty());
    desk.go(entry.x - 1, entry.y);
    desk.press(left_button);
    desk.go(200, 200);
    desk.release(left_button);
    CHECK(desk.at(id).width == 200 && desk.at(id).x == entry.x);
    auto set = sized<ok_window_set>();
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MAXIMIZED;
    set.window = id;
    CHECK(desk.service.set_window(desk.program, set));
    const auto& w = desk.at(id);
    CHECK(!w.x && !w.y && w.width == 800 && w.height == 600);
    desk.finish();
}

void manager_state()
{
    static_assert(sizeof(ok_window_desktops) == 368 && offsetof(ok_window_desktop_info, activity_ns) == 24);
    Desk desk;
    auto& service = desk.service;
    auto list = sized<ok_window_desktops>();
    CHECK(!service.get_desktops(desk.program, list));
    const auto state = [&]
    {
        CHECK(service.get_desktops(desk.manager, list) && list.count == 2);
        const auto i = list.entries[0].desktop == desk.desktop_number ? 0 : 1;
        CHECK(list.entries[1 - i].flags & OK_WINDOW_DESKTOP_GREETER);
        CHECK(list.entries[i].uid == 1000);
        return list.entries[i];
    };
    CHECK(state().flags == OK_WINDOW_DESKTOP_SHOWN);
    const auto id = desk.shown(desk.program, 50, 50);
    CHECK(state().flags & OK_WINDOW_DESKTOP_READY);
    CHECK(desk.only(desk.manager, OK_WINDOW_EVENT_DESKTOPS_CHANGED).size() == 1);
    InputDecoder decoder;
    ok_input_event key{};
    key.type = OK_INPUT_TYPE_KEY;
    key.timestamp_ns = 1ULL << 54;
    key.code = 30;
    key.value = OK_INPUT_KEY_PRESSED;
    decoder.feed(service, key, {}, 0);
    CHECK(!service.readable(desk.manager) && state().activity_ns == key.timestamp_ns);
    CHECK(service.lock_desktop(desk.manager, desk.desktop_number, 1));
    desk.close(desk.manager);
    desk.manager = {};
    CHECK(service.open(desk.manager, 0, nullptr) && service.connect(desk.manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
    service.activity(key.timestamp_ns + 1);
    CHECK(state().activity_ns == key.timestamp_ns);
    CHECK(state().flags == (OK_WINDOW_DESKTOP_READY | OK_WINDOW_DESKTOP_LOCKED | OK_WINDOW_DESKTOP_LOCK_PENDING));
    CHECK(service.cover(cover_nanoseconds + 1));
    service.confirm_cover(service.cover(cover_nanoseconds + 1), true);
    CHECK(state().flags == (OK_WINDOW_DESKTOP_READY | OK_WINDOW_DESKTOP_LOCKED | OK_WINDOW_DESKTOP_BLANKED));
    CHECK(desk.destroy_window(desk.program, id));
    CHECK(!(state().flags & OK_WINDOW_DESKTOP_READY));
    desk.finish();
}

struct ShellDesk : Desk
{
    Connection shell{};
    Account panel_owner{.pid = 12}, login_owner{.pid = 13};

    bool select_shell(u32 number, u32 pid)
    {
        Retired retired{};
        return service.designate(manager, {sizeof(ok_window_designate), number, pid, 0}, retired, true).ok();
    }

    ShellDesk()
    {
        CHECK(
            service.open(shell, 1000, nullptr, &panel_owner) && select_shell(desktop_number, panel_owner.pid)
            && service.connect(shell, 1000, role(OK_WINDOW_ROLE_SHELL, desktop_number))
        );
    }

    ok_window_output output()
    {
        auto result = sized<ok_window_output>();
        CHECK(service.get_output(program, result));
        return result;
    }

    static ok_window_create surface()
    {
        auto request = toplevel(0, 0);
        request.kind = OK_WINDOW_KIND_LAYER;
        return request;
    }

    ok_window_layer layer(u32 band, u32 keys = 0)
    {
        auto options = sized<ok_window_layer>();
        options.window = window(shell, surface()).value();
        options.layer = band;
        options.anchors = 15;
        options.keyboard = keys;
        return options;
    }

    void paint(Connection& owner, u32 id)
    {
        auto pixels = buffer(owner, picture(id, 40, 30)).value();
        CHECK(service.present(owner, show(id, pixels.buffer)));
    }
};

void layers()
{
    static_assert(sizeof(ok_window_output) == 40 && sizeof(ok_window_layer) == 56);
    static_assert(sizeof(Connection) <= 8192 && sizeof(Window) <= 1024);
    ShellDesk desk;
    auto& s = desk.service;
    auto& shell = desk.shell;
    Connection second{};
    Account other_shell{.pid = 42};
    CHECK(s.open(second, 1000, nullptr, &other_shell));
    auto join = role(OK_WINDOW_ROLE_SHELL, desk.desktop_number);
    CHECK(code(s.connect(second, 11, join)) == StatusCode::permission);
    CHECK(code(s.connect(second, 1000, join)) == StatusCode::busy);
    CHECK(code(desk.window(desk.program, desk.surface()).status()) == StatusCode::permission);
    auto panel = desk.layer(OK_WINDOW_LAYER_LOCK);
    CHECK(!s.set_layer(shell, panel));
    panel.layer = OK_WINDOW_LAYER_PANEL;
    panel.anchors = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    panel.height = panel.exclusive = 40;
    CHECK(!s.set_layer(desk.program, panel));
    CHECK(s.set_layer(shell, panel));
    CHECK(desk.output().work.height == 600);
    auto wall = desk.layer(OK_WINDOW_LAYER_BACKGROUND);
    CHECK(s.set_layer(shell, wall));
    desk.paint(shell, wall.window);
    const auto id = desk.shown(desk.program, 80, 90);
    auto set = sized<ok_window_set>();
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MAXIMIZED;
    set.window = id;
    CHECK(s.set_window(desk.program, set));
    desk.paint(shell, panel.window);
    CHECK(desk.output().work.y == 40 && desk.at(id).y == 74 && desk.at(id).height == 522);
    CHECK(desk.stacking(desk.desktop_number) == std::vector<u32>({wall.window, id, panel.window}));
    desk.click(10, 10);
    CHECK(s.focused() == &desk.at(id));
    auto overlay = desk.layer(OK_WINDOW_LAYER_OVERLAY, OK_WINDOW_KEYBOARD_EXCLUSIVE);
    overlay.top = panel.height;
    CHECK(s.set_layer(shell, overlay));
    desk.paint(shell, overlay.window);
    CHECK(s.focused()->number == overlay.window);
    desk.click(90, 80);
    CHECK(s.focused()->number == overlay.window && desk.only(shell, OK_WINDOW_EVENT_CLOSE).size() == 1);
    desk.click(10, 10);
    desk.click(11, 10);
    const auto outside = desk.events(shell);
    CHECK(outside.size() >= 5 && outside[0].type == OK_WINDOW_EVENT_CLOSE && outside[0].window == overlay.window);
    CHECK(outside[1].type == OK_WINDOW_EVENT_BUTTON && outside[1].window == panel.window);
    CHECK(outside[0].serial && outside[0].serial == outside[1].serial && outside[0].serial != outside[3].serial);
    CHECK(s.ask_close(overlay.window));
    const auto close = desk.only(shell, OK_WINDOW_EVENT_CLOSE);
    CHECK(close.size() == 1 && !close.front().serial);
    overlay.keyboard = OK_WINDOW_KEYBOARD_ON_DEMAND;
    CHECK(s.set_layer(shell, overlay) && s.focused()->number == id);
    desk.click(5, 45);
    CHECK(s.focused()->number == overlay.window);
    CHECK(desk.destroy_window(shell, overlay.window));
    CHECK(s.focused()->number == id);
    CHECK(s.set_screen(desk.compositor, Desk::screen(700, 500)));
    CHECK(desk.output().width == 700 && desk.output().work.height == 460 && desk.at(id).width == 692);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_OUTPUT_CHANGED).size() == 1);
    CHECK(shell.windows->width == 700);
    panel.exclusive = 8192;
    CHECK(s.set_layer(shell, panel) && desk.at(id).height == 1);
    panel.anchors = 15;
    CHECK(!s.set_layer(shell, panel));
    for (u32 i = 2; i < OK_WINDOW_MAX_LAYERS; ++i)
    {
        CHECK(desk.window(shell, desk.surface()));
    }
    CHECK(!desk.window(shell, desk.surface()));
    desk.close(shell);
    CHECK(desk.output().work.height == 500 && desk.at(id).height == 462);
    CHECK(!s.connect(second, 1000, join) && desk.select_shell(desk.desktop_number, 42));
    CHECK(s.connect(second, 1000, join));
    desk.close(second);
    Connection login{};
    CHECK(
        s.open(login, 0, nullptr, &desk.login_owner) && desk.select_shell(desk.greeter, 13)
        && s.connect(login, 0, role(OK_WINDOW_ROLE_SHELL, desk.greeter))
    );
    auto lock = sized<ok_window_layer>();
    lock.window = desk.window(login, desk.surface()).value();
    lock.layer = OK_WINDOW_LAYER_LOCK;
    lock.anchors = 15;
    CHECK(s.set_layer(login, lock));
    desk.close(login);
    desk.finish();
}

void shell_tasks()
{
    static_assert(sizeof(ok_window_toplevel) == 536 && sizeof(ok_window_task) == 16 && sizeof(QueuedEvent) == 28);
    ShellDesk desk;
    auto& s = desk.service;
    auto& shell = desk.shell;
    auto entry = sized<ok_window_toplevel>();
    CHECK(!s.get_toplevel(desk.program, entry));
    auto id = desk.shown(desk.program, 60, 70);
    auto child = desk.window(desk.program, popup(id)).value();
    desk.paint(desk.program, child);
    auto set = sized<ok_window_set>();
    set.fields = OK_WINDOW_SET_TITLE | OK_WINDOW_SET_APPLICATION;
    set.window = id;
    std::strcpy(set.title, "File");
    std::strcpy(set.application, "editor");
    CHECK(s.set_window(desk.program, set));
    CHECK(desk.only(shell, OK_WINDOW_EVENT_LIST_CHANGED).size() == 1);
    CHECK(s.get_toplevel(shell, entry) && entry.window == id && (entry.flags & OK_WINDOW_SCENE_FOCUSED));
    CHECK(std::string_view(entry.title) == "File" && std::string_view(entry.application) == "editor");
    CHECK(s.get_toplevel(shell, entry) && !entry.window);
    entry.cursor = 257;
    CHECK(!s.get_toplevel(shell, entry));
    auto task = sized<ok_window_task>();
    task.window = child;
    task.action = OK_WINDOW_TASK_MINIMIZE;
    CHECK(!s.task(shell, task));
    task.window = id;
    Connection foreign{};
    CHECK(
        s.open(foreign, 0, nullptr, &desk.login_owner) && desk.select_shell(desk.greeter, 13)
        && s.connect(foreign, 0, role(OK_WINDOW_ROLE_SHELL, desk.greeter))
    );
    CHECK(!s.task(foreign, task) && !s.task(desk.program, task));
    desk.close(foreign);
    CHECK(s.task(shell, task) && desk.look().empty());
    entry.cursor = 0;
    CHECK(s.get_toplevel(shell, entry) && entry.window == id && (entry.state & OK_WINDOW_STATE_MINIMIZED));
    task.action = OK_WINDOW_TASK_ACTIVATE;
    CHECK(s.task(shell, task) && s.focused()->number == id);
    task.action = OK_WINDOW_TASK_CLOSE;
    CHECK(s.task(shell, task) && desk.only(desk.program, OK_WINDOW_EVENT_CLOSE).size() == 1);
    desk.events(shell);
    constexpr u64 second = 1'000'000'000;
    s.tick(4'294'966ULL * second);
    desk.press(30);
    s.tick(4'294'970ULL * second);
    desk.release(30);
    CHECK(!s.readable(shell));
    s.tick(4'294'971ULL * second);
    CHECK(desk.only(shell, OK_WINDOW_EVENT_LIST_CHANGED).size() == 1);
    entry.cursor = 0;
    CHECK(s.get_toplevel(shell, entry) && (entry.flags & OK_WINDOW_SCENE_UNRESPONSIVE));
    CHECK(desk.look().front().flags & OK_WINDOW_SCENE_UNRESPONSIVE);
    ok_window_event event{};
    CHECK(s.read(desk.program, {&event, 1}) && event.type == OK_WINDOW_EVENT_KEY);
    CHECK(!desk.program.unresponsive && s.readable(shell));
    set.fields = OK_WINDOW_SET_APPLICATION;
    std::strcpy(set.application, "org.obfuscationos.editor");
    CHECK(s.set_window(desk.program, set));
    entry.cursor = 0;
    CHECK(s.get_toplevel(shell, entry) && std::string_view(entry.application) == set.application);
    CHECK(desk.destroy_window(desk.program, id) && !s.task(shell, task));
    desk.close(shell);
    desk.finish();
}

void menus()
{
    static_assert(sizeof(ok_window_reposition) == 28);
    ShellDesk desk;
    auto& s = desk.service;
    const auto id = desk.shown(desk.program, 690, 550, 100, 50);
    auto menu = popup(id);
    menu.x = menu.y = 80;
    menu.flags = OK_WINDOW_CREATE_GRABBED;
    CHECK(!desk.window(desk.program, menu));
    desk.click(710, 560);
    menu.serial = desk.program.last_serial;
    desk.click(2, 2);
    CHECK(!desk.window(desk.program, menu));
    desk.click(710, 560);
    menu.serial = desk.program.last_serial;
    auto number = desk.window(desk.program, menu).value();
    auto changes = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(changes.size() == 1 && changes[0].values[2] == 10 && changes[0].values[3] == 0);
    desk.paint(desk.program, number);
    auto sub = popup(number);
    sub.x = sub.y = 100;
    const auto child = desk.window(desk.program, sub).value();
    desk.paint(desk.program, child);
    auto move = sized<ok_window_reposition>();
    move.window = number;
    move.x = move.y = -8192;
    move.width = 8192;
    move.height = 70;
    CHECK(!s.reposition(desk.program, move));
    move.token = 0xfedcba98;
    CHECK(!s.reposition(desk.other, move) && s.reposition(desk.program, move));
    CHECK(desk.at(number).width == 800 && desk.at(number).x == -690 && desk.at(number).y == -550);
    CHECK(desk.at(child).x == 100 && desk.at(child).y == 100);
    auto panel = desk.layer(OK_WINDOW_LAYER_PANEL);
    panel.anchors = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    panel.height = panel.exclusive = 20;
    CHECK(s.set_layer(desk.shell, panel));
    desk.paint(desk.shell, panel.window);
    CHECK(desk.at(number).y == -530);
    CHECK(s.set_screen(desk.compositor, Desk::screen(500, 400)));
    CHECK(desk.at(number).width == 500);
    CHECK(code(s.reposition(desk.program, move)) == StatusCode::busy);
    changes = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(changes.back().window == number && changes.back().token == move.token && changes.back().values[0] == 500);
    CHECK(s.reposition(desk.program, move));
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE).front().token == move.token);
    desk.click(400, 350);
    CHECK(!s.reposition(desk.program, move));
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_DISMISSED).size() == 2);
    menu.flags = OK_WINDOW_CREATE_PASSIVE;
    menu.serial = 0;
    auto tip = desk.window(desk.program, menu).value();
    desk.click(300, 300);
    CHECK(!desk.at(tip).dismissed);
    desk.close(desk.shell);
    desk.finish();
}

struct Typing : ShellDesk
{
    Account client{.pid = 17};
    Account engine_account{};
    Connection engine{};
    ok_window_text_field field = sized<ok_window_text_field>();

    Typing()
    {
        close(program);
        program = {};
        CHECK(service.open(program, 1000, nullptr, &client));
        auto join = role(OK_WINDOW_ROLE_PROGRAM, desktop_number);
        CHECK(service.connect(program, 1000, join));
        field.window = shown(program, 50, 60);
        field.action = OK_WINDOW_FIELD_BEGIN;
        field.caret = {12, 15, 1, 16};
        connect_engine();
    }

    void connect_engine()
    {
        engine = {};
        engine_account = {.pid = 19};
        CHECK(service.open(engine, 1000, nullptr, &engine_account));
        CHECK(designate(19));
        CHECK(service.connect(engine, 1000, role(OK_WINDOW_ROLE_INPUT_METHOD, desktop_number)));
    }

    Status designate(u32 pid)
    {
        Retired retired{};
        auto status = service.designate(manager, {sizeof(ok_window_designate), desktop_number, pid, 0}, retired);
        collect(retired);
        return status;
    }

    void enable()
    {
        field.field = 0;
        field.action = OK_WINDOW_FIELD_BEGIN;
        CHECK(service.set_text_field(program, field) && field.field);
        auto fields = only(engine, OK_WINDOW_EVENT_TEXT_FIELD);
        CHECK(fields.size() == 1 && fields[0].field == field.field && fields[0].window == field.window);
        CHECK(fields[0].values[0] == 12 && fields[0].values[3] == 16);
    }

    Status operation(Connection& endpoint, u32 action, u32 peer = 0)
    {
        auto request = sized<ok_window_text_field>();
        request.window = field.window;
        request.field = field.field;
        request.action = action;
        request.peer_pid = peer;
        return service.set_text_field(endpoint, request);
    }

    Status answer(u32 serial, u32 action = OK_WINDOW_KEY_FORWARD)
    {
        return service.return_key(engine, {sizeof(ok_window_return_key), serial, field.field, action, 0});
    }

    Status dispatched(u32 serial)
    {
        return service.return_key(
            program,
            {sizeof(ok_window_return_key), serial, field.field, OK_WINDOW_KEY_DISPATCHED, 0}
        );
    }

    void finish_typing()
    {
        close(engine);
        close(shell);
        finish();
    }
};

void input_method()
{
    static_assert(sizeof(ok_window_text_field) == 40 && sizeof(ok_window_return_key) == 24);
    Typing desk;
    auto& s = desk.service;
    auto& engine = desk.engine;
    auto& program = desk.program;
    Connection other{};
    CHECK(s.open(other, 1000, nullptr));
    const auto join = role(OK_WINDOW_ROLE_INPUT_METHOD, desk.desktop_number);
    CHECK(code(s.connect(other, 1001, join)) == StatusCode::permission);
    CHECK(code(s.connect(other, 1000, join)) == StatusCode::busy);
    desk.close(other);
    CHECK(!desk.window(engine, toplevel()));
    CHECK(!s.set_text_field(desk.other, desk.field));
    desk.enable();
    desk.press(30);
    desk.press(31);
    desk.release(30);
    desk.release(31);
    CHECK(desk.only(program, OK_WINDOW_EVENT_KEY).empty());
    const auto keys = desk.only(engine, OK_WINDOW_EVENT_KEY);
    CHECK(keys.size() == 2 && keys[0].field == desk.field.field && keys[0].serial == keys[1].serial);
    CHECK(!desk.answer(keys[0].serial + 1) && desk.answer(keys[0].serial));
    CHECK(!desk.answer(keys[0].serial) && !desk.dispatched(keys[0].serial));
    const auto first = desk.only(program, OK_WINDOW_EVENT_KEY);
    CHECK(first.size() == 1 && first[0].values[2] == OK_WINDOW_KEY_FORWARD);
    CHECK(desk.only(engine, OK_WINDOW_EVENT_KEY).empty());
    CHECK(!desk.dispatched(keys[0].serial + 1) && desk.dispatched(keys[0].serial));
    const auto second = desk.only(engine, OK_WINDOW_EVENT_KEY);
    CHECK(second.size() == 2 && second[0].values[0] == 31 && second[0].serial == second[1].serial);
    CHECK(desk.answer(second[0].serial, OK_WINDOW_KEY_CONSUME));
    const auto released = desk.events(program);
    CHECK(
        released.size() == 2 && released[0].type == OK_WINDOW_EVENT_KEY_CONSUMED
        && released[0].field == desk.field.field
    );
    CHECK(released[1].serial == keys[0].serial && !released[1].values[1]);
    CHECK(desk.dispatched(second[0].serial) && !desk.dispatched(second[0].serial));
    desk.press(32);
    const auto old = desk.only(engine, OK_WINDOW_EVENT_KEY).front().serial;
    auto stale = desk.field;
    CHECK(desk.operation(program, OK_WINDOW_FIELD_END));
    CHECK(!s.set_text_field(program, stale));
    desk.release(32);
    desk.press(33);
    desk.release(33);
    CHECK(desk.only(engine, OK_WINDOW_EVENT_KEY).empty());
    auto direct = desk.only(program, OK_WINDOW_EVENT_KEY);
    CHECK(direct.size() == 2 && direct.front().values[0] == 33);
    desk.enable();
    CHECK(stale.field != desk.field.field && !desk.answer(old));
    desk.press(34);
    desk.press(35);
    auto offers = desk.only(engine, OK_WINDOW_EVENT_KEY);
    CHECK(offers.size() == 1 && desk.answer(offers[0].serial));
    desk.release(34);
    desk.close(engine);
    desk.release(35);
    desk.press(36);
    desk.release(36);
    direct = desk.only(program, OK_WINDOW_EVENT_KEY);
    CHECK(direct.size() == 6 && direct[0].values[0] == 34 && direct[1].values[0] == 35 && direct[2].values[0] == 34);
    CHECK(!direct[2].values[1] && !direct[3].values[1]);
    desk.connect_engine();
    desk.enable();
    desk.press(37);
    CHECK(s.show_desktop(desk.manager, desk.greeter));
    desk.release(37);
    CHECK(desk.only(engine, OK_WINDOW_EVENT_KEY).empty() && desk.only(program, OK_WINDOW_EVENT_KEY).empty());
    CHECK(s.show_desktop(desk.manager, desk.desktop_number));
    desk.enable();
    desk.press(38);
    s.tick(method_patience_milliseconds * 1'000'000ULL);
    desk.release(38);
    CHECK(desk.only(program, OK_WINDOW_EVENT_KEY).size() == 2);
    desk.enable();
    for (u32 i = 0; i < OK_WINDOW_MAX_INTERCEPTED / 2 + 1; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    CHECK(desk.only(program, OK_WINDOW_EVENT_KEY).size() == OK_WINDOW_MAX_INTERCEPTED + 2);
    desk.finish_typing();
}

void candidate_popup()
{
    Typing desk;
    auto& engine = desk.engine;
    auto& s = desk.service;
    auto candidate = toplevel(100, 50);
    candidate.kind = OK_WINDOW_KIND_CANDIDATE;
    CHECK(!desk.window(engine, candidate));
    desk.enable();
    candidate.field = desk.field.field;
    CHECK(!desk.window(desk.program, candidate));
    auto number = desk.window(engine, candidate).value();
    CHECK(!desk.window(engine, candidate));
    desk.paint(engine, number);
    auto view = desk.look();
    CHECK(view.size() == 2 && view.back().window == number && view.back().x == 62 && view.back().y == 91);
    desk.click(65, 95);
    CHECK(s.focused()->number == desk.field.window && desk.only(engine, OK_WINDOW_EVENT_BUTTON).size() == 2);
    desk.field.action = OK_WINDOW_FIELD_UPDATE;
    desk.field.caret = {750, 530, 1, 10};
    CHECK(s.set_text_field(desk.program, desk.field) && desk.field.field == candidate.field);
    view = desk.look();
    CHECK(view.back().x == 700 && view.back().y == 540);
    CHECK(desk.operation(desk.program, OK_WINDOW_FIELD_END));
    CHECK(desk.look().size() == 1 && desk.only(engine, OK_WINDOW_EVENT_DISMISSED).size() == 1);
    CHECK(!desk.window(engine, candidate));
    CHECK(desk.destroy_window(engine, number));
    desk.field.caret = {12, 15, 1, 16};
    desk.enable();
    candidate.field = desk.field.field;
    number = desk.window(engine, candidate).value();
    desk.paint(engine, number);
    CHECK(desk.destroy_window(desk.program, desk.field.window));
    CHECK(desk.look().empty() && desk.only(engine, OK_WINDOW_EVENT_DISMISSED).size() == 1);
    desk.finish_typing();
}

void opening_identity()
{
    Model desk;
    Account old{.pid = 9}, next{.pid = 9};
    Connection passed{}, fresh{};
    CHECK(desk.service.open(passed, 1000, nullptr, &old));
    Retired retired{};
    CHECK(!desk.service.retire_process(9, retired));
    CHECK(!passed.opened_by(9, 1000));
    CHECK(desk.service.open(fresh, 1000, nullptr, &next));
    CHECK(fresh.account == &old && old.connections == 2);
    CHECK(fresh.opened_by(9, 1000) && !passed.opened_by(9, 1000));
    // Files of other services count: the reserve stays for the window services.
    Connection full{};
    CHECK(code(desk.service.open(full, 1000, nullptr, nullptr, ordinary_connections + 2)) == StatusCode::no_space);
    CHECK(desk.service.open(full, 1000, nullptr, nullptr, ordinary_connections - 1));
    desk.close(full);
    desk.close(passed);
    desk.close(fresh);
}

void engine_lifetime()
{
    Typing desk;
    auto& service = desk.service;
    Retired retired{};
    Connection next{}, wrong{};
    Account replacement{.pid = 20}, foreign{.pid = 21};
    CHECK(service.open(next, 1000, nullptr, &replacement) && service.open(wrong, 0, nullptr, &foreign));
    auto grant = sized<ok_window_designate>();
    grant.desktop = desk.greeter;
    grant.pid = foreign.pid;
    CHECK(code(service.designate(desk.manager, grant, retired)) == StatusCode::permission);
    CHECK(!service.connect(wrong, 0, role(OK_WINDOW_ROLE_INPUT_METHOD, desk.greeter)));
    CHECK(!desk.designate(foreign.pid) && !desk.designate(99) && !desk.engine.ended);
    desk.enable();
    desk.press(30);
    CHECK(desk.designate(replacement.pid));
    CHECK(desk.engine.ended && !service.readable(desk.engine) && !desk.engine.desktop);
    desk.release(30);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 2);
    CHECK(service.connect(next, 1000, role(OK_WINDOW_ROLE_INPUT_METHOD, desk.desktop_number)));
    service.retire_process(replacement.pid, retired);
    CHECK(next.ended && !desk.program.desktop->method && !desk.program.desktop->method_grant.opener);
    desk.close(next);
    desk.close(wrong);
    desk.finish_typing();
}

void field_peers()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    auto& e = desk.engine;
    auto& f = desk.field;
    const auto verified = [&]
    { return desk.operation(p, OK_WINDOW_FIELD_CHECK, 19) && desk.operation(e, OK_WINDOW_FIELD_CHECK, 17); };
    desk.enable();
    CHECK(verified());
    CHECK(!desk.operation(e, OK_WINDOW_FIELD_CHECK, 19));
    CHECK(!desk.operation(p, OK_WINDOW_FIELD_CHECK, 17));
    CHECK(!desk.operation(desk.other, OK_WINDOW_FIELD_CHECK, 19));
    CHECK(!desk.operation(e, OK_WINDOW_FIELD_END));
    CHECK(!desk.operation(p, OK_WINDOW_FIELD_CHECK));
    CHECK(!desk.operation(p, OK_WINDOW_FIELD_END, 19));
    f.field += u64{1} << 32;
    CHECK(!verified() && !desk.operation(p, OK_WINDOW_FIELD_END));
    f.field -= u64{1} << 32;
    CHECK(verified());
    const auto old = f;
    desk.enable();
    auto newer = f;
    f = old;
    CHECK(!verified() && !desk.operation(p, OK_WINDOW_FIELD_END));
    f.field = 0;
    CHECK(!desk.operation(p, OK_WINDOW_FIELD_END));
    f = newer;
    CHECK(verified());
    auto foreign = f;
    foreign.field = 0;
    foreign.window = desk.window(p, popup(f.window)).value();
    CHECK(!s.set_text_field(p, foreign) && verified());
    CHECK(s.show_desktop(desk.manager, desk.greeter) && !verified());
    CHECK(s.show_desktop(desk.manager, desk.desktop_number) && !verified());
    desk.enable();
    Retired retired{};
    s.retire_process(desk.client.pid, retired);
    desk.collect(retired);
    CHECK(!verified());
    f.field = 0;
    CHECK(!s.set_text_field(p, f));
    desk.finish_typing();

    Typing absent;
    CHECK(absent.designate(0));
    CHECK(!absent.service.set_text_field(absent.program, absent.field));
    absent.finish_typing();
}

void lost_field()
{
    Typing desk;
    desk.enable();
    auto menu = toplevel(70, 40);
    menu.kind = OK_WINDOW_KIND_CANDIDATE;
    menu.field = desk.field.field;
    const auto id = desk.window(desk.engine, menu).value();
    desk.paint(desk.engine, id);
    desk.press(30);
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        desk.click(65, 95);
    }
    CHECK(desk.engine.queue_lost);
    CHECK(desk.only(desk.engine, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
    CHECK(!desk.operation(desk.program, OK_WINDOW_FIELD_CHECK, 19));
    CHECK(desk.engine.windows->dismissed && !desk.engine.queue_lost);
    desk.release(30);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 2);
    desk.enable();
    CHECK(desk.operation(desk.program, OK_WINDOW_FIELD_END));
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        CHECK(desk.service.show_desktop(desk.manager, desk.greeter));
        CHECK(desk.service.show_desktop(desk.manager, desk.desktop_number));
    }
    desk.enable();
    desk.press(31);
    const auto keys = desk.only(desk.engine, OK_WINDOW_EVENT_KEY);
    CHECK(keys.size() == 1 && desk.answer(keys[0].serial));
    CHECK(desk.program.queue_lost && desk.only(desk.program, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
    CHECK(!desk.operation(desk.engine, OK_WINDOW_FIELD_CHECK, 17));
    desk.enable();
    desk.finish_typing();
}

void widget_boundaries()
{
    for (bool tab : {false, true})
    {
        Typing desk;
        auto& p = desk.program;
        desk.enable();
        desk.press(30);
        const auto offer = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
        if (tab)
        {
            desk.press(15);
        }
        else
        {
            desk.go(80, 80);
            desk.press(left_button);
        }
        desk.press(31);
        CHECK(!desk.operation(p, OK_WINDOW_FIELD_CHECK, 19));
        CHECK(!desk.answer(offer.serial));
        CHECK(desk.only(desk.engine, OK_WINDOW_EVENT_KEY).empty());
        auto next = desk.field;
        next.field = 0;
        CHECK(code(desk.service.set_text_field(p, next)) == StatusCode::busy);
        CHECK(desk.designate(0));
        const auto events = desk.events(p);
        CHECK(events.size() >= 4);
        CHECK(
            events[0].type == OK_WINDOW_EVENT_KEY && events[0].field == offer.field && events[0].serial == offer.serial
        );
        CHECK(events[1].type == OK_WINDOW_EVENT_TEXT_FIELD && !events[1].field);
        CHECK(events[2].type == (tab ? OK_WINDOW_EVENT_KEY : OK_WINDOW_EVENT_BUTTON) && !events[2].field);
        CHECK(events[3].type == OK_WINDOW_EVENT_KEY && events[3].values[0] == 31 && !events[3].field);
        desk.release(30);
        desk.release(tab ? 15 : left_button);
        desk.release(31);
        CHECK(desk.only(p, OK_WINDOW_EVENT_KEY).size() == (tab ? 3 : 2));
        desk.finish_typing();
    }
    for (bool same : {false, true})
    {
        Typing desk;
        auto& owner = desk.program;
        desk.shown(same ? owner : desk.other, 410, 100);
        desk.click(70, 80);
        desk.drain();
        desk.enable();
        desk.press(30);
        desk.click(430, 120);
        const auto events = desk.events(owner);
        CHECK(events.size() >= 3);
        CHECK(events[0].type == OK_WINDOW_EVENT_KEY && events[0].field == desk.field.field);
        CHECK(events[0].window == desk.field.window && !events[0].values[2]);
        CHECK(events[1].type == OK_WINDOW_EVENT_TEXT_FIELD && events[2].type == OK_WINDOW_EVENT_FOCUS);
        desk.finish_typing();
    }
    {
        Typing desk;
        desk.enable();
        desk.press(15);
        desk.press(31);
        ok_window_event batch[4]{};
        CHECK(desk.service.read(desk.program, batch).value() == 3);
        CHECK(batch[0].type == OK_WINDOW_EVENT_TEXT_FIELD && batch[1].values[0] == 15 && batch[2].values[0] == 31);
        desk.finish_typing();
    }
    Typing next;
    CHECK(next.service.set_text_field(next.program, next.field, true));
    next.press(15);
    next.release(15);
    CHECK(!next.service.finish_field(next.program, next.field, true));
    next.press(31);
    CHECK(next.only(next.engine, OK_WINDOW_EVENT_KEY).empty());
    next.finish_typing();
}

// However the focus moves, what was typed before reaches the program it was typed
// into. A window that is hidden, locked away or destroyed gets nothing more.
void focus_recovery()
{
    enum class Way
    {
        click,
        title,
        task,
        overlay,
        minimize,
        switched,
        lock,
        destroy
    };
    for (const auto way :
         {Way::click, Way::title, Way::task, Way::overlay, Way::minimize, Way::switched, Way::lock, Way::destroy})
    {
        Typing desk;
        auto& s = desk.service;
        const auto next = desk.shown(desk.other, 410, 100);
        const auto overlay = desk.layer(OK_WINDOW_LAYER_OVERLAY, OK_WINDOW_KEYBOARD_EXCLUSIVE);
        CHECK(s.set_layer(desk.shell, overlay));
        desk.click(70, 80);
        desk.drain();
        desk.enable();
        desk.press(30);
        desk.release(30);
        desk.press(31);
        const auto offer = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
        switch (way)
        {
            case Way::click:
                desk.click(430, 120);
                break;
            case Way::title:
                desk.click(430, 95);
                break;
            case Way::task:
                CHECK(s.task(desk.shell, {sizeof(ok_window_task), next, OK_WINDOW_TASK_ACTIVATE, 0}));
                break;
            case Way::overlay:
                desk.paint(desk.shell, overlay.window);
                break;
            case Way::minimize:
                CHECK(s.task(desk.shell, {sizeof(ok_window_task), desk.field.window, OK_WINDOW_TASK_MINIMIZE, 0}));
                break;
            case Way::switched:
                CHECK(s.show_desktop(desk.manager, desk.greeter));
                break;
            case Way::lock:
                CHECK(s.lock_desktop(desk.manager, desk.desktop_number, 1));
                break;
            case Way::destroy:
                CHECK(desk.destroy_window(desk.program, desk.field.window));
                break;
        }
        const bool kept = way <= Way::overlay;
        CHECK(!s.focused() || s.focused()->number == (way == Way::overlay ? overlay.window : next));
        CHECK(!desk.answer(offer.serial) && desk.only(desk.engine, OK_WINDOW_EVENT_KEY).empty());
        desk.release(31);
        std::vector<i32> told;
        for (const auto& event : desk.events(desk.program))
        {
            if (event.type == OK_WINDOW_EVENT_KEY)
            {
                CHECK(event.window == desk.field.window && !event.values[2]);
                CHECK(event.field == (event.serial == offer.serial && event.values[1] ? offer.field : 0));
                told.push_back(event.values[1] ? event.values[0] : -event.values[0]);
            }
            else if (event.type == OK_WINDOW_EVENT_FOCUS)
            {
                CHECK(!event.values[0]);
                told.push_back(0);
            }
        }
        const std::vector<i32> all{30, -30, 31, 0, -31};
        CHECK(told == (kept ? all : std::vector<i32>(way != Way::destroy)));
        CHECK(desk.only(desk.other, OK_WINDOW_EVENT_KEY).empty() && desk.only(desk.shell, OK_WINDOW_EVENT_KEY).empty());
        desk.finish_typing();
    }
}

void shortcut_transition()
{
    Typing desk;
    desk.enable();
    desk.press(28);
    const auto enter = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
    desk.press(32);
    desk.release(32);
    CHECK(desk.only(desk.engine, OK_WINDOW_EVENT_KEY).empty());
    CHECK(desk.answer(enter.serial));
    CHECK(!desk.dispatched(enter.serial));
    const auto returned = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(returned.size() == 1 && returned[0].field == enter.field);
    CHECK(desk.operation(desk.program, OK_WINDOW_FIELD_END));
    CHECK(!desk.dispatched(enter.serial) && desk.only(desk.engine, OK_WINDOW_EVENT_KEY).empty());
    desk.release(28);
    const auto direct = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(direct.size() == 3 && direct[0].values[0] == 32 && !direct[0].field && direct[2].serial == enter.serial);
    desk.finish_typing();
}

void candidate_fit()
{
    Typing desk;
    auto& s = desk.service;
    auto& e = desk.engine;
    CHECK(s.set_screen(desk.compositor, Desk::screen(120, 100)));
    desk.enable();
    auto menu = toplevel(180, 120);
    menu.kind = OK_WINDOW_KIND_CANDIDATE;
    menu.field = desk.field.field + (u64{1} << 32);
    CHECK(!desk.window(e, menu));
    menu.field = desk.field.field;
    const auto id = desk.window(e, menu).value();
    const auto configured = [&](i32 width, i32 height, i32 y)
    {
        const auto sizes = desk.only(e, OK_WINDOW_EVENT_CONFIGURE);
        CHECK(sizes.size() == 1 && sizes[0].window == id);
        const auto& v = sizes[0].values;
        CHECK(v[0] == width && v[1] == height && v[2] == 0 && v[3] == y);
        return sizes[0].serial;
    };
    auto serial = configured(120, 100, 0);
    auto pixels = desk.buffer(e, picture(id, 180, 120)).value();
    auto present = show(id, pixels.buffer);
    present.serial = serial;
    CHECK(!s.present(e, present));
    CHECK(desk.destroy_buffer(e, pixels.buffer));
    pixels = desk.buffer(e, picture(id, 120, 100)).value();
    present.buffer = pixels.buffer;
    CHECK(s.present(e, present));
    CHECK(desk.look().back().window == id);
    auto panel = desk.layer(OK_WINDOW_LAYER_PANEL);
    panel.anchors = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    panel.height = panel.exclusive = 20;
    CHECK(s.set_layer(desk.shell, panel));
    desk.paint(desk.shell, panel.window);
    serial = configured(120, 80, 20);
    CHECK(!e.windows->content && !desk.destroy_buffer(e, pixels.buffer));
    CHECK(desk.look().size() == 2);
    const auto releases = desk.only(e, OK_WINDOW_EVENT_BUFFER_RELEASED);
    CHECK(releases.size() == 1 && releases[0].values[0] == static_cast<i32>(pixels.buffer));
    CHECK(desk.destroy_buffer(e, pixels.buffer));
    pixels = desk.buffer(e, picture(id, 120, 80)).value();
    present.serial = serial;
    present.buffer = pixels.buffer;
    CHECK(s.present(e, present));
    auto view = desk.look();
    CHECK(view.back().window == id && view.back().height == 80 && view.back().y == 20);
    CHECK(s.set_screen(desk.compositor, Desk::screen(110, 90)));
    configured(110, 70, 20);
    CHECK(!e.windows->content && desk.look().size() == 2);
    desk.paint(e, id);
    CHECK(desk.look().back().window == id);
    CHECK(desk.designate(0) && !e.windows && desk.look().size() == 2);
    desk.finish_typing();
}

void field_admission()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    auto& shell = desk.shell;
    auto request = desk.field;
    Account owner{.pid = 18};
    desk.close(shell);
    shell = {};
    CHECK(
        s.open(shell, 1000, nullptr, &owner) && desk.select_shell(desk.desktop_number, 18)
        && s.connect(shell, 1000, role(OK_WINDOW_ROLE_SHELL, desk.desktop_number))
    );
    request.window = desk.window(shell, toplevel()).value();
    desk.paint(shell, request.window);
    CHECK(s.focused()->number == request.window && !s.set_text_field(shell, request));
    CHECK(!s.set_text_field(p, desk.field));
    auto layer = desk.layer(OK_WINDOW_LAYER_OVERLAY, OK_WINDOW_KEYBOARD_EXCLUSIVE);
    CHECK(s.set_layer(shell, layer));
    desk.paint(shell, layer.window);
    request.window = layer.window;
    CHECK(s.focused()->number == request.window && !s.set_text_field(shell, request));
    CHECK(desk.destroy_window(shell, layer.window));
    CHECK(desk.destroy_window(shell, shell.windows->number));
    desk.enable();
    s.seat_lost();
    CHECK(!desk.operation(p, OK_WINDOW_FIELD_CHECK, 19));
    desk.field.field = 0;
    CHECK(!s.set_text_field(p, desk.field));
    desk.finish_typing();
}

void publication_and_cancellation()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    auto& e = desk.engine;
    desk.enable();
    desk.press(30);
    s.input_lost(0, 12);
    auto keys = desk.only(e, OK_WINDOW_EVENT_KEY);
    CHECK(keys.size() == 2 && keys[1].flags == OK_WINDOW_RELEASE_CANCELLED && keys[1].field == desk.field.field);
    CHECK(desk.answer(keys[0].serial));
    auto delivered = desk.only(p, OK_WINDOW_EVENT_KEY);
    CHECK(delivered.size() == 2 && delivered[1].flags == OK_WINDOW_RELEASE_CANCELLED);
    CHECK(desk.dispatched(keys[0].serial));

    Window first{};
    auto candidate = toplevel(70, 50);
    candidate.kind = OK_WINDOW_KIND_CANDIDATE;
    candidate.field = desk.field.field;
    CHECK(s.reserve_window(e, candidate, first) && !first.connection && !s.readable(e));
    CHECK(desk.operation(p, OK_WINDOW_FIELD_END));
    desk.enable();
    CHECK(!s.finish_window(e, candidate, first, true) && !e.windows && !e.window_count);
    CHECK(desk.operation(p, OK_WINDOW_FIELD_END));
    desk.press(30);
    Window second{};
    auto menu = popup(desk.field.window);
    menu.flags = OK_WINDOW_CREATE_GRABBED;
    menu.serial = p.last_serial;
    CHECK(s.reserve_window(p, menu, second) && !second.connection);
    desk.release(30);
    desk.press(31);
    CHECK(!s.finish_window(p, menu, second, true) && p.window_count == 1);
    desk.release(31);

    Window pending{};
    auto layer = desk.surface();
    CHECK(s.reserve_window(desk.shell, layer, pending));
    for (u32 i = 0; i < OK_WINDOW_MAX_LAYERS; ++i)
    {
        CHECK(desk.window(desk.shell, desk.surface()));
    }
    CHECK(!s.finish_window(desk.shell, layer, pending, true) && desk.shell.window_count == OK_WINDOW_MAX_LAYERS);
    desk.finish_typing();
}

void ordered_close()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    const auto window = desk.field.window;
    for (const bool composing : {false, true})
    {
        if (composing)
        {
            desk.enable();
        }
        desk.press(30);
        u32 serial{};
        if (composing)
        {
            serial = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front().serial;
            CHECK(desk.answer(serial, OK_WINDOW_KEY_CONSUME));
        }
        const ok_window_task close{sizeof(close), window, OK_WINDOW_TASK_CLOSE, 0};
        CHECK(s.task(desk.shell, close));
        desk.release(30);
        CHECK(s.ask_close(window));
        const auto events = desk.events(p);
        CHECK(events.size() == (composing ? 2 : 3));
        CHECK(events[0].type == (composing ? OK_WINDOW_EVENT_KEY_CONSUMED : OK_WINDOW_EVENT_KEY));
        CHECK(events[1].type == OK_WINDOW_EVENT_CLOSE && events[1].window == window && !events[1].serial);
        if (composing)
        {
            CHECK(desk.dispatched(serial) && desk.operation(p, OK_WINDOW_FIELD_END));
            desk.events(p);
        }
    }
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    CHECK(s.ask_close(window));
    const auto events = desk.events(p);
    CHECK(events.size() == OK_WINDOW_MAX_QUEUED + 1 && events.back().type == OK_WINDOW_EVENT_CLOSE);
    desk.finish_typing();
}

void release_fields()
{
    Typing desk;
    desk.enable();
    for (bool early : {true, false})
    {
        desk.press(32);
        const auto key = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
        if (early)
        {
            desk.service.input_lost(0, 1);
        }
        CHECK(desk.answer(key.serial));
        if (!early)
        {
            desk.service.input_lost(0, 2);
        }
        const auto engine = desk.only(desk.engine, OK_WINDOW_EVENT_KEY);
        CHECK(engine.size() == 1 && engine[0].field == key.field && engine[0].flags == OK_WINDOW_RELEASE_CANCELLED);
        const auto pair = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
        CHECK(pair.size() == 2 && pair[0].field == key.field && pair[1].serial == key.serial);
        CHECK(!pair[1].field && pair[1].flags == OK_WINDOW_RELEASE_CANCELLED);
        CHECK(desk.dispatched(key.serial));
    }
    desk.finish_typing();
}

void stop_repeat()
{
    for (bool early : {false, true})
    {
        Typing desk;
        desk.enable();
        desk.press(14);
        const auto key = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
        desk.press(31);
        if (early)
        {
            desk.release(14);
        }
        CHECK(desk.answer(key.serial));
        ok_window_event first{};
        CHECK(desk.service.read(desk.program, {&first, 1}) && first.type == OK_WINDOW_EVENT_KEY && first.values[1]);
        CHECK(desk.dispatched(key.serial));
        if (!early)
        {
            desk.release(14);
        }
        const auto stop = desk.events(desk.program);
        CHECK(stop.size() == 1 && stop[0].type == OK_WINDOW_EVENT_REPEAT_STOP && stop[0].serial == key.serial);
        const auto second = desk.only(desk.engine, OK_WINDOW_EVENT_KEY);
        CHECK(second.size() == 2 && second[early].values[1] && desk.answer(second[early].serial));
        const auto events = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
        CHECK(events.size() == 2 && events[1].serial == key.serial && !events[1].values[1]);
        desk.finish_typing();
    }
}

void candidate_barrier()
{
    Typing desk;
    auto& s = desk.service;
    auto& e = desk.engine;
    desk.enable();
    auto menu = toplevel(100, 50);
    menu.kind = OK_WINDOW_KIND_CANDIDATE;
    menu.field = desk.field.field;
    desk.paint(e, desk.window(e, menu).value());
    desk.press(30);
    const auto first = desk.only(e, OK_WINDOW_EVENT_KEY).front().serial;
    CHECK(desk.answer(first) && desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 1);
    desk.press(31);
    desk.click(65, 95);
    s.wheel(1, -2, 99);
    desk.press(32);
    for (auto event : desk.events(e))
    {
        CHECK(event.type == OK_WINDOW_EVENT_POINTER);
    }
    CHECK(desk.dispatched(first));
    const auto offered = desk.events(e);
    CHECK(offered.size() == 1 && offered[0].values[0] == 31);
    CHECK(desk.answer(offered[0].serial) && desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 1);
    CHECK(!s.readable(e) && desk.dispatched(offered[0].serial));
    const auto events = desk.events(e);
    CHECK(events.size() == 4 && events[0].type == OK_WINDOW_EVENT_BUTTON && events[1].type == OK_WINDOW_EVENT_BUTTON);
    CHECK(events[2].type == OK_WINDOW_EVENT_WHEEL && events[2].values[0] == 1 && events[2].values[1] == -2);
    CHECK(events[2].values[2] == 3 && events[2].values[3] == 4 && events[3].values[0] == 32);
    desk.click(65, 95);
    CHECK(desk.operation(desk.program, OK_WINDOW_FIELD_END));
    CHECK(desk.only(e, OK_WINDOW_EVENT_BUTTON).empty());
    desk.finish_typing();
}

void private_retirement()
{
    for (bool reset : {false, true})
    {
        Typing desk;
        auto& p = desk.program;
        auto& s = desk.service;
        desk.enable();
        auto request = toplevel();
        Window pending{};
        CHECK(s.reserve_window(p, request, pending));
        auto& picture = *p.windows->content;
        const auto pages = p.account->pages;
        Service::duplicate_mapping(picture);
        desk.press(30);
        const auto offer = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
        CHECK(desk.answer(offer.serial));
        if (reset)
        {
            CHECK(desk.operation(p, OK_WINDOW_FIELD_END));
        }
        Retired retired{};
        s.retire_process(17, retired);
        desk.collect(retired);
        CHECK(p.ended && !s.readable(p) && !p.windows && !p.desktop && !s.focused());
        CHECK(!s.finish_window(p, request, pending, true));
        CHECK(!s.desktop(desk.desktop_number)->windows && !p.account->windows);
        CHECK(pages && p.account->pages == pages);
        s.unmap_buffer(picture, retired);
        desk.collect(retired);
        CHECK(!p.account->pages);
        desk.finish_typing();
    }
}

void stale_popup()
{
    Typing desk;
    auto& p = desk.program;
    const auto id = desk.window(p, popup(desk.field.window)).value();
    const auto old = desk.only(p, OK_WINDOW_EVENT_CONFIGURE).front().serial;
    const auto pixels = desk.buffer(p, picture(id, 100, 50)).value();
    CHECK(desk.service.set_screen(desk.compositor, Desk::screen(80, 90)));
    auto present = show(id, pixels.buffer);
    CHECK(code(desk.service.present(p, present)) == StatusCode::would_block);
    present.serial = old;
    CHECK(code(desk.service.present(p, present)) == StatusCode::would_block);
    present.damage_count = 1;
    CHECK(code(desk.service.present(p, present)) == StatusCode::invalid_argument);
    present.damage_count = 0;
    present.serial = desk.only(p, OK_WINDOW_EVENT_CONFIGURE).front().serial;
    CHECK(code(desk.service.present(p, present)) == StatusCode::invalid_argument);
    CHECK(desk.destroy_buffer(p, pixels.buffer));
    desk.finish_typing();
}

void serial_wrap()
{
    Desk desk;
    auto& s = desk.service;
    auto& p = desk.program;
    const auto id = desk.shown(p, 100, 100);
    auto& w = *p.windows;
    w.serial = w.title_serial = ~u32{0};
    auto update = sized<ok_window_set>();
    update.window = id;
    update.fields = OK_WINDOW_SET_TITLE;
    update.title[0] = 'X';
    CHECK(s.set_window(p, update) && w.title_serial == 1);
    auto present = show(id, desk.buffer(p, picture(id)).value().buffer);
    present.serial = 1;
    CHECK(code(s.present(p, present)) == StatusCode::invalid_argument);
    CHECK(s.resize(id, 120, 80) && w.serial == 1);
    present.serial = 1U + (1U << 31);
    CHECK(!s.present(p, present));
    present.serial = ~u32{0};
    CHECK(s.present(p, present));
    p.desktop->input_serial = 0;
    desk.press(30);
    const auto held = p.last_serial;
    p.desktop->input_serial = ~u32{0};
    desk.other.last_serial = 2;
    desk.press(31);
    CHECK(held == 1 && p.last_serial == 2 && !desk.other.last_serial);
    desk.finish();
}

void terminal_frames()
{
    for (bool engine : {false, true})
    {
        Typing desk;
        desk.enable();
        auto& c = engine ? desk.engine : desk.program;
        auto menu = popup(desk.field.window);
        if (engine)
        {
            menu = toplevel(100, 60);
            menu.kind = OK_WINDOW_KIND_CANDIDATE;
            menu.field = desk.field.field;
        }
        const auto id = desk.window(c, menu).value();
        desk.paint(c, id);
        desk.look();
        auto& window = *c.windows;
        CHECK(window.frame_composed);
        if (engine)
        {
            CHECK(desk.operation(desk.program, OK_WINDOW_FIELD_END));
        }
        else
        {
            CHECK(desk.service.dismiss(id));
        }
        CHECK(!window.frame_composed && !window.frame_wanted);
        CHECK(desk.only(c, OK_WINDOW_EVENT_DISMISSED).size() == 1);
        desk.look();
        CHECK(!window.frame_wanted && desk.only(c, OK_WINDOW_EVENT_BUFFER_RELEASED).size() == 1);
        desk.finish_typing();
    }
    Desk desk;
    const auto id = desk.shown(desk.program, 50, 50);
    desk.look();
    Retired retired{};
    CHECK(desk.service.destroy_window(desk.program, id, retired));
    CHECK(retired.windows && !retired.windows->frame_composed && !retired.windows->frame_wanted);
    desk.collect(retired);
    desk.finish();
}

void withdraw_pictures()
{
    for (bool captured : {false, true})
    {
        Typing desk;
        auto& s = desk.service;
        auto& p = desk.program;
        auto menu = popup(desk.field.window);
        const auto parent = desk.window(p, menu).value();
        desk.draw(p, parent, 100, 50);
        const auto child = desk.window(p, popup(parent)).value();
        desk.draw(p, child, 60, 25);
        desk.go(desk.at(child).shown_x + 2, desk.at(child).shown_y + 2);
        desk.press(left_button);
        CHECK(desk.only(p, OK_WINDOW_EVENT_BUTTON).front().window == child);
        if (captured)
        {
            CHECK(desk.look().size() == 3);
        }
        CHECK(s.reposition(p, {sizeof(ok_window_reposition), parent, 700, 0, 40, 30, 1}));
        CHECK(!desk.at(parent).content && !desk.at(child).shown && s.readable(desk.compositor));
        const auto events = desk.events(p);
        unsigned frames = 0, cancellations = 0;
        for (const auto& event : events)
        {
            frames += event.type == OK_WINDOW_EVENT_FRAME && event.window != desk.field.window;
            cancellations += event.type == OK_WINDOW_EVENT_BUTTON && event.flags == OK_WINDOW_RELEASE_CANCELLED;
        }
        CHECK(frames == 2 && cancellations == 1);
        desk.release(left_button);
        CHECK(desk.look().size() == 1 && desk.only(p, OK_WINDOW_EVENT_FRAME).empty());
        desk.draw(p, parent, 40, 30);
        CHECK(desk.at(child).shown && desk.look().size() == 3);
        desk.finish_typing();
    }
    Typing desk;
    desk.enable();
    auto menu = toplevel(100, 60);
    menu.kind = OK_WINDOW_KIND_CANDIDATE;
    menu.field = desk.field.field;
    const auto id = desk.window(desk.engine, menu).value();
    desk.paint(desk.engine, id);
    CHECK(desk.service.set_screen(desk.compositor, Desk::screen(35, 100)));
    const auto frames = desk.only(desk.engine, OK_WINDOW_EVENT_FRAME);
    CHECK(frames.size() == 1 && frames[0].window == id && !desk.engine.windows->content);
    desk.finish_typing();
}

void repeated_notifications()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    auto& e = desk.engine;
    const auto first = desk.field.window;
    const auto second = desk.window(p, toplevel()).value();
    desk.events(p);
    CHECK(s.ask_close(first) && s.ask_close(second));
    ok_window_event event{};
    CHECK(s.read(p, {&event, 1}) && event.window == second);
    CHECK(s.ask_close(second));
    CHECK(s.read(p, {&event, 1}) && event.window == first);
    desk.events(p);
    desk.enable();
    auto menu = toplevel(100, 60);
    menu.kind = OK_WINDOW_KIND_CANDIDATE;
    menu.field = desk.field.field;
    desk.paint(e, desk.window(e, menu).value());
    desk.events(e);
    auto output = sized<ok_window_output>();
    CHECK(s.get_output(e, output) && s.set_screen(desk.compositor, Desk::screen(600, 500)));
    unsigned dismissed = 0, released = 0, changed = 0;
    for (unsigned i = 0; i < 10; ++i)
    {
        desk.field.field = 0;
        CHECK(s.set_text_field(p, desk.field));
        CHECK(s.read(e, {&event, 1}));
        dismissed += event.type == OK_WINDOW_EVENT_DISMISSED;
        released += event.type == OK_WINDOW_EVENT_BUFFER_RELEASED;
        changed += event.type == OK_WINDOW_EVENT_OUTPUT_CHANGED;
    }
    CHECK(dismissed == 1 && released == 1 && changed == 1);
    desk.field.field = 0;
    CHECK(s.set_text_field(p, desk.field));
    desk.press(30);
    const auto events = desk.events(e);
    CHECK(
        events.size() == 2 && events.front().type == OK_WINDOW_EVENT_TEXT_FIELD
        && events.back().type == OK_WINDOW_EVENT_KEY
    );
    desk.finish_typing();
}

void short_state_reads()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    auto& e = desk.engine;
    ok_window_event event{};
    const auto read = [&](Connection& connection)
    {
        CHECK(s.read(connection, {&event, 1}).value() == 1);
        return event.type;
    };
    CHECK(s.set_text_field(p, desk.field));
    desk.press(30);
    CHECK(read(e) == OK_WINDOW_EVENT_TEXT_FIELD && event.field == desk.field.field);
    desk.field.action = OK_WINDOW_FIELD_UPDATE;
    CHECK(s.set_text_field(p, desk.field));
    CHECK(read(e) == OK_WINDOW_EVENT_KEY && desk.answer(event.serial));
    CHECK(desk.operation(p, OK_WINDOW_FIELD_END));
    CHECK(read(p) == OK_WINDOW_EVENT_KEY);
    desk.release(30);
    CHECK(read(p) == OK_WINDOW_EVENT_TEXT_FIELD && !event.field);
    CHECK(read(p) == OK_WINDOW_EVENT_KEY && !event.values[1]);

    auto output = sized<ok_window_output>();
    CHECK(s.get_output(desk.shell, output));
    auto layer = desk.layer(OK_WINDOW_LAYER_OVERLAY, OK_WINDOW_KEYBOARD_EXCLUSIVE);
    CHECK(s.set_layer(desk.shell, layer));
    desk.paint(desk.shell, layer.window);
    desk.events(desk.shell);
    desk.press(31);
    bool key = false;
    for (u32 i = 0; i < 6 && !key; ++i)
    {
        CHECK(s.set_screen(desk.compositor, Desk::screen(600 + i, 450)));
        auto set = sized<ok_window_set>();
        set.window = desk.field.window;
        set.fields = OK_WINDOW_SET_TITLE;
        CHECK(s.set_window(p, set));
        key = read(desk.shell) == OK_WINDOW_EVENT_KEY;
    }
    CHECK(key);
    auto list = sized<ok_window_desktops>();
    CHECK(s.get_desktops(desk.manager, list));
    s.seat_lost();
    CHECK(s.lock_desktop(desk.manager, desk.desktop_number, 1));
    CHECK(read(desk.manager) == OK_WINDOW_EVENT_LOCKED);
    CHECK(s.lock_desktop(desk.manager, desk.desktop_number, 2));
    CHECK(read(desk.manager) == OK_WINDOW_EVENT_DESKTOPS_CHANGED);
    desk.finish_typing();
}

void exclusive_retirement()
{
    ShellDesk desk;
    auto& s = desk.service;
    const auto root = desk.shown(desk.program, 45, 55);
    auto& shell = desk.shell;
    auto& manager = desk.manager;
    desk.close(shell);
    desk.close(manager);
    shell = {};
    manager = {};
    Account shell_account{.pid = 20}, manager_account{.pid = 22};
    CHECK(s.open(manager, 0, nullptr, &manager_account) && s.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
    CHECK(s.open(shell, 1000, nullptr, &shell_account));
    const auto join = role(OK_WINDOW_ROLE_SHELL, desk.desktop_number);
    CHECK(desk.select_shell(desk.desktop_number, 20) && s.connect(shell, 1000, join));
    auto overlay = desk.layer(OK_WINDOW_LAYER_OVERLAY, OK_WINDOW_KEYBOARD_EXCLUSIVE);
    CHECK(s.set_layer(shell, overlay));
    desk.paint(shell, overlay.window);
    CHECK(s.focused()->number == overlay.window);
    Retired retired{};
    s.retire_process(20, retired);
    desk.collect(retired);
    CHECK(shell.ended && !s.readable(shell) && s.focused()->number == root);
    CHECK(s.lock_desktop(manager, desk.desktop_number, 1));
    s.retire_process(22, retired);
    CHECK(manager.ended && !s.readable(manager) && !s.show_desktop(manager, desk.greeter));
    Connection successor{};
    CHECK(s.open(successor, 0, nullptr) && s.connect(successor, 0, role(OK_WINDOW_ROLE_MANAGER)));
    s.seat_lost();
    CHECK(desk.only(successor, OK_WINDOW_EVENT_LOCKED).size() == 1);
    desk.close(successor);
    desk.close(shell);
    desk.finish();
}

void passive_chain()
{
    Desk desk;
    auto& p = desk.program;
    auto parent = desk.shown(p, 100, 100);
    std::vector<u32> order;
    for (u32 i = 1; i < OK_WINDOW_MAX_WINDOWS; ++i)
    {
        auto menu = popup(parent);
        menu.flags = i == 32 ? 0 : OK_WINDOW_CREATE_PASSIVE;
        parent = desk.window(p, menu).value();
        order.push_back(parent);
    }
    usize count = 0;
    p.desktop->visit_popups([&](Window& popup) { CHECK(order.at(count++) == popup.number); });
    CHECK(count == order.size());
    desk.click(2, 2);
    CHECK(desk.only(p, OK_WINDOW_EVENT_DISMISSED).size() == 32);
    for (usize i = 0; i < order.size(); ++i)
    {
        CHECK(desk.at(order[i]).dismissed == (i >= 31));
    }
    desk.finish();
}

void one_popup_fit()
{
    ShellDesk desk;
    auto& s = desk.service;
    auto layer = desk.layer(OK_WINDOW_LAYER_PANEL);
    layer.anchors = OK_WINDOW_EDGE_RIGHT | OK_WINDOW_EDGE_TOP;
    layer.width = 150;
    layer.height = 100;
    CHECK(s.set_layer(desk.shell, layer));
    desk.paint(desk.shell, layer.window);
    auto menu = popup(layer.window);
    menu.x = 0;
    menu.flags = OK_WINDOW_CREATE_PASSIVE;
    const auto child = desk.window(desk.shell, menu).value();
    desk.paint(desk.shell, child);
    desk.events(desk.shell);
    CHECK(s.set_screen(desk.compositor, Desk::screen(1100, 600)));
    CHECK(desk.shell.windows->shown_x == 950 && desk.shell.windows->serial == 1);
    desk.close(desk.shell);
    desk.finish();
}

// Programs that hold all they can get cannot stop a panel, its successor or a
// lock screen from being drawn, and drawn again.
void protected_pictures()
{
    Typing desk;
    auto& s = desk.service;
    auto& shell = desk.shell;
    CHECK(s.set_screen(desk.compositor, Desk::screen(1024, 768)));
    const auto room = [&](Connection& connection)
    {
        auto budget = sized<ok_window_budget>();
        CHECK(s.get_budget(connection, budget));
        return budget;
    };
    const auto cost = [](u32 pages) { return pages + buffer_tables(pages); };
    CHECK(room(shell).service_pixels == 1024 * 768 && !room(desk.program).service_pixels);
    CHECK(room(desk.engine).service_pixels / 1024 == cost(768) / 4 - 1);
    const auto claim = [&](Connection& connection, u32 window, u32 rows)
    {
        auto request = picture(window, 1024, rows);
        request.flags = OK_WINDOW_BUFFER_SERVICE;
        return desk.buffer(connection, request);
    };
    CHECK(code(claim(desk.program, desk.field.window, 1).status()) == StatusCode::permission);
    const auto held = s.pages();
    desk.fill(desk.other);
    CHECK(!room(shell).available_pixels && s.pages() >= 4095);

    auto options = desk.layer(OK_WINDOW_LAYER_PANEL);
    CHECK(s.set_layer(shell, options));
    CHECK(code(claim(shell, options.window, 769).status()) == StatusCode::overflow);
    const auto full = s.pages();
    const auto whole = claim(shell, options.window, 768).value();
    CHECK(s.pages() == full + cost(768) && !room(shell).service_pixels);
    CHECK(code(claim(shell, options.window, 1).status()) == StatusCode::no_space);
    CHECK(desk.destroy_buffer(shell, whole.buffer) && s.pages() == full);
    const std::array pictures{claim(shell, options.window, 383).value(), claim(shell, options.window, 383).value()};
    CHECK(code(claim(shell, options.window, 1).status()) == StatusCode::no_space); // Two, whatever their size.
    for (u32 i = 0; i < 6; ++i)
    {
        const auto& next = pictures[i % 2];
        CHECK(s.present(shell, show(options.window, next.buffer)));
        CHECK(desk.look().back().window == options.window && desk.done(desk.scene.serial));
        const auto released = desk.only(shell, OK_WINDOW_EVENT_BUFFER_RELEASED);
        CHECK(released.size() == (i ? 1 : 0));
    }

    // A successor gets the same as soon as nothing maps the old pictures.
    auto* const old = s.map_buffer(shell, pictures[0].offset, pictures[0].length, true).value();
    desk.close(shell);
    shell = {};
    CHECK(s.open(shell, 1000, nullptr, &desk.panel_owner) && desk.select_shell(desk.desktop_number, 12));
    CHECK(s.connect(shell, 1000, role(OK_WINDOW_ROLE_SHELL, desk.desktop_number)));
    options = desk.layer(OK_WINDOW_LAYER_PANEL);
    CHECK(code(claim(shell, options.window, 768).status()) == StatusCode::no_space);
    CHECK(claim(shell, options.window, room(shell).service_pixels / 1024));
    desk.unmap(*old);
    CHECK(claim(shell, options.window, 383));
    CHECK(s.pages() == full + cost(768));

    // The screen is what it is. The shares grow as programs give memory back.
    CHECK(s.set_screen(desk.compositor, Desk::screen(1920, 1080)) && desk.output().width == 1920);
    CHECK(!room(desk.program).available_pixels);
    desk.close(desk.other);
    desk.other = {};
    CHECK(room(desk.program).available_pixels && s.pages() < full && s.pages() > held);
    desk.finish_typing();
}

// On any screen the shares of one desktop fit beside all that its programs may use.
void one_desktop_pays_nothing()
{
    for (const auto& [width, height] : {std::pair{800U, 600U}, {1024U, 768U}, {1920U, 1080U}, {8192U, 8192U}})
    {
        ShellDesk desk;
        CHECK(desk.service.set_screen(desk.compositor, Desk::screen(width, height)));
        desk.fill(desk.other);
        CHECK(desk.service.desktop(desk.desktop_number)->pages >= 4095);
        Connection login{};
        CHECK(
            desk.service.open(login, 0, nullptr, &desk.login_owner) && desk.select_shell(desk.greeter, 13)
            && desk.service.connect(login, 0, role(OK_WINDOW_ROLE_SHELL, desk.greeter))
        );
        auto budget = sized<ok_window_budget>();
        CHECK(desk.service.get_budget(login, budget));
        CHECK(width > 1920 || budget.service_pixels >= width * height); // The lock screen covers it.
        desk.close(login);
        if (width <= 1024)
        {
            CHECK(desk.desktop(desk.manager, 3000)); // Another user still logs in.
        }
        desk.close(desk.shell);
        desk.finish();
    }
}

void repaint_budget()
{
    Typing desk;
    auto& s = desk.service;
    auto& p = desk.program;
    s.limit({8191, 4096, 2048});
    const auto id = desk.window(p, toplevel()).value();
    Buffer record{};
    auto large = picture(id, 1280, 1024);
    const auto before = p.account->pages;
    CHECK(code(s.reserve_buffer(p, large, record)) == StatusCode::overflow);
    CHECK(!record.pages && p.account->pages == before);
    ok_window_budget budget{};
    CHECK(s.get_budget(p, budget));
    CHECK(budget.max_pixels == (sizeof(uptr) == 8 ? 1022U : 1023U) * 1024);
    CHECK(budget.pair_pixels && budget.pair_pixels < budget.max_pixels);
    const auto safe = picture(id, 1024, budget.pair_pixels / 1024);
    const auto first = desk.buffer(p, safe).value();
    CHECK(s.present(p, show(id, first.buffer)));
    const auto next = desk.buffer(p, safe).value();
    CHECK(s.present(p, show(id, next.buffer)));
    CHECK(s.get_budget(p, budget) && !budget.pair_pixels);
    CHECK(code(desk.buffer(p, safe).status()) == StatusCode::no_space);
    desk.finish_typing();
}

void close_during_offer()
{
    Typing desk;
    desk.enable();
    desk.press(30);
    const auto offered = desk.only(desk.engine, OK_WINDOW_EVENT_KEY).front();
    desk.release(30);
    CHECK(desk.service.ask_close(desk.field.window));
    CHECK(!desk.answer(offered.serial, OK_WINDOW_KEY_CONSUME));
    const auto events = desk.events(desk.program);
    CHECK(events.size() == 4 && events[0].type == OK_WINDOW_EVENT_KEY && events[0].values[1]);
    CHECK(!events[0].values[2] && events[0].field == offered.field);
    CHECK(events[1].serial == offered.serial && !events[1].field && !events[1].values[1]);
    CHECK(events[2].type == OK_WINDOW_EVENT_CLOSE && events[3].type == OK_WINDOW_EVENT_TEXT_FIELD);
    desk.finish_typing();
}

void shell_tests()
{
    close_during_offer();
    protected_pictures();
    one_desktop_pays_nothing();
    repaint_budget();
    passive_chain();
    one_popup_fit();
    exclusive_retirement();
    repeated_notifications();
    short_state_reads();
    serial_wrap();
    terminal_frames();
    withdraw_pictures();
    stale_popup();
    private_retirement();
    candidate_barrier();
    stop_repeat();
    release_fields();
    ordered_close();
    publication_and_cancellation();
    field_admission();
    candidate_fit();
    shortcut_transition();
    focus_recovery();
    widget_boundaries();
    lost_field();
    field_peers();
    engine_lifetime();
    opening_identity();
    candidate_popup();
    input_method();
    menus();
    shell_tasks();
    layers();
    manager_state();
    client_frame();
}
