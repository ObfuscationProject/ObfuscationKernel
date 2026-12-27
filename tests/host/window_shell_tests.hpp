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

void shell_tests()
{
    manager_state();
    client_frame();
}
