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

void shell_tests()
{
    client_frame();
}
