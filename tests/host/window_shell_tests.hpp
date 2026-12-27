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
    static_assert(sizeof(ok_window_desktops) == 224 && offsetof(ok_window_desktop_info, activity_ns) == 16);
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

    ShellDesk()
    {
        CHECK(
            service.open(shell, 1000, nullptr)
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
    CHECK(s.open(second, 1000, nullptr));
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
    CHECK(s.set_layer(shell, overlay));
    desk.paint(shell, overlay.window);
    CHECK(s.focused()->number == overlay.window);
    desk.click(90, 80);
    CHECK(s.focused()->number == overlay.window && desk.only(shell, OK_WINDOW_EVENT_CLOSE).size() == 1);
    overlay.keyboard = OK_WINDOW_KEYBOARD_ON_DEMAND;
    CHECK(s.set_layer(shell, overlay) && s.focused()->number == id);
    desk.click(5, 5);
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
    CHECK(s.connect(second, 1000, join));
    desk.close(second);
    Connection login{};
    CHECK(s.open(login, 0, nullptr) && s.connect(login, 0, role(OK_WINDOW_ROLE_SHELL, desk.greeter)));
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
    CHECK(s.open(foreign, 0, nullptr) && s.connect(foreign, 0, role(OK_WINDOW_ROLE_SHELL, desk.greeter)));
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
    CHECK(desk.destroy_window(desk.program, id) && !s.task(shell, task));
    desk.close(shell);
    desk.finish();
}

void menus()
{
    static_assert(sizeof(ok_window_reposition) == 24);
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

void shell_tests()
{
    menus();
    shell_tasks();
    layers();
    manager_state();
    client_frame();
}
