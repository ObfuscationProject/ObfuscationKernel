#include "ok/window/service.hpp"

namespace ok::window
{
Status Service::reposition(Connection& connection, const ok_window_reposition& request)
{
    if (connection.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!connection.extended)
    {
        return Status::invalid_argument("popup coordinates require version 2");
    }
    if (!connection.desktop)
    {
        return Status::permission("no desktop");
    }
    auto* window = connection.desktop->index->slots[request.window % OK_WINDOW_MAX_DESKTOP_WINDOWS];
    if (!window || window->number != request.window || window->connection != &connection || !window->parent
        || window->dismissed)
    {
        return Status::no_device("no such popup");
    }
    constexpr i32 far = OK_WINDOW_MAX_EDGE;
    if (request.x < -far || request.x > far || request.y < -far || request.y > far || !request.width || !request.height
        || request.width > OK_WINDOW_MAX_EDGE || request.height > OK_WINDOW_MAX_EDGE)
    {
        return Status::invalid_argument("popup placement");
    }
    window->popup_x = request.x;
    window->popup_y = request.y;
    window->popup_width = request.width;
    window->popup_height = request.height;
    resolve_popup(*window, true);
    index_group(*window);
    settle();
    return Status::success();
}

void Service::resolve_popup(Window& window, bool force)
{
    if (window.dismissed)
    {
        return;
    }
    if (!window.connection->extended)
    {
        if (force)
        {
            configure(window, window.popup_width, window.popup_height);
        }
        return;
    }
    const auto& work = window.connection->desktop->work;
    const auto parent = content_area(*window.parent);
    const auto axis = [](i32 origin, i32 wanted, u32 start, u32 room, u32& extent)
    {
        if (!room)
        {
            return wanted;
        }
        extent = extent > room ? room : extent;
        const i32 first = static_cast<i32>(start) - origin;
        const i32 last = first + static_cast<i32>(room - extent);
        return wanted < first ? first : wanted > last ? last : wanted;
    };
    u32 width = window.popup_width;
    u32 height = window.popup_height;
    const auto x = axis(parent.x, window.popup_x, work.x, work.width, width);
    const auto y = axis(parent.y, window.popup_y, work.y, work.height, height);
    if (force || x != window.x || y != window.y || width != window.width || height != window.height)
    {
        if (window.shown && window.connection->desktop->number == shown_ && (x != window.x || y != window.y))
        {
            scene_changed();
        }
        withdraw_oversized(window, width, height);
        window.x = x;
        window.y = y;
        configure(window, width, height);
    }
}

void Service::withdraw_oversized(Window& window, u32 width, u32 height)
{
    if (window.content && (window.content->width > width || window.content->height > height))
    {
        if (window.shown && window.connection->desktop->number == shown_)
        {
            scene_changed();
        }
        give_back(window, *window.content);
        window.content = nullptr;
        hide_popup(window);
    }
}

void Service::hide_popup(Window& window)
{
    // A superseded scene must not rearm this wait.
    if (window.frame_wanted || window.frame_composed)
    {
        window.frame_wanted = window.frame_composed = false;
        window.frame_time = now_;
        window.frame_unread = true;
        notify(*window.connection);
    }
    if (hover_ == &window)
    {
        tell_pointer(window, false, now_);
        hover_ = nullptr;
    }
    if (grab_.window == &window || grab_.origin == window.number)
    {
        grab_ = {};
    }
    for (auto& down : pressed_)
    {
        if (down.window == window.number)
        {
            auto logical = down;
            down.window = down.desktop = 0;
            release(logical, now_, true);
        }
    }
}

void Service::fit_popups(Desktop& desktop)
{
    if (!desktop.popups)
    {
        return;
    }
    // The popup list is newest first. Place parents before their children.
    std::array<u8, OK_WINDOW_MAX_DESKTOP_WINDOWS> slots;
    usize count = 0;
    for (auto* popup = desktop.popups; popup; popup = popup->popup_next)
    {
        slots[count++] = static_cast<u8>(popup->number);
    }
    while (count)
    {
        auto& window = *desktop.index->slots[slots[--count]];
        resolve_popup(window);
        index_window(window);
    }
}
} // namespace ok::window
