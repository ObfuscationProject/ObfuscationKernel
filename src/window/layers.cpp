#include "ok/core/lowest_bit.hpp"
#include "ok/window/service.hpp"

namespace ok::window
{
namespace
{
constexpr u32 horizontal = OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
constexpr u32 vertical = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_BOTTOM;

u32 exclusive_edge(u32 anchors)
{
    const auto x = anchors & horizontal;
    const auto y = anchors & vertical;
    return (x == horizontal ? 0 : x) | (y == vertical ? 0 : y);
}

u32 lesser(u32 a, u32 b)
{
    return a < b ? a : b;
}

struct Axis
{
    i32 start;
    u32 extent;
};

Axis fit(u32 available, u32 wanted, u32 before, u32 after, bool first, bool last)
{
    const auto left = lesser(before, available - 1);
    const auto room = available - left - lesser(after, available - left - 1);
    const auto extent = wanted ? lesser(room, wanted) : room;
    const auto offset = first == last ? (room - extent) / 2 : first ? 0 : room - extent;
    return {static_cast<i32>(left + offset), extent};
}
} // namespace

void Service::mark(WindowMask& mask, u32 number, bool present)
{
    const auto slot = number % OK_WINDOW_MAX_DESKTOP_WINDOWS;
    const auto bit = 1U << (slot % 32);
    auto& word = mask[slot / 32];
    word = present ? word | bit : word & ~bit;
}

Status Service::get_output(Connection& connection, ok_window_output& request)
{
    if (connection.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!connection.desktop)
    {
        return Status::permission("no desktop");
    }
    auto& desktop = *connection.desktop;
    if (!connection.observer_link)
    {
        connection.observer_next = desktop.observers;
        connection.observer_link = &desktop.observers;
        if (desktop.observers)
        {
            desktop.observers->observer_link = &connection.observer_next;
        }
        desktop.observers = &connection;
    }
    request = {sizeof(request), 0, 1, screen_.width, screen_.height, desktop.work, 0};
    return Status::success();
}

void Service::detach_observer(Connection& connection)
{
    if (connection.observer_link)
    {
        *connection.observer_link = connection.observer_next;
        if (connection.observer_next)
        {
            connection.observer_next->observer_link = connection.observer_link;
        }
        connection.observer_link = nullptr;
        connection.output_unread = false;
    }
}

Status Service::set_layer(Connection& connection, const ok_window_layer& request)
{
    if (connection.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!connection.desktop || connection.desktop->shell != &connection
        || (request.layer == OK_WINDOW_LAYER_LOCK && !connection.desktop->greeter))
    {
        return Status::permission("layer rights");
    }
    const u32 edge = exclusive_edge(request.anchors);
    constexpr u32 far = OK_WINDOW_MAX_EDGE;
    if (!request.layer || request.layer > OK_WINDOW_LAYER_LOCK || request.output || request.scale
        || (request.anchors & ~(horizontal | vertical)) || request.width > far || request.height > far
        || (!request.width && (request.anchors & horizontal) != horizontal)
        || (!request.height && (request.anchors & vertical) != vertical) || request.left > far || request.right > far
        || request.top > far || request.bottom > far || request.keyboard > OK_WINDOW_KEYBOARD_EXCLUSIVE
        || request.exclusive > far || (request.exclusive && (!edge || (edge & (edge - 1)))))
    {
        return Status::invalid_argument("layer options");
    }
    auto& desktop = *connection.desktop;
    for (auto& entry : desktop.layers)
    {
        auto* window = entry.window;
        if (window && window->number == request.window)
        {
            if (window->shown && desktop.number == shown_)
            {
                scene_changed();
            }
            entry.options = request;
            window->layer = request.layer;
            window->keyboard = request.keyboard;
            if (focused_ == window && window->layer == OK_WINDOW_LAYER_LOCK)
            {
                end_field(false);
            }
            if (desktop.focus == window && window->keyboard != OK_WINDOW_KEYBOARD_ON_DEMAND)
            {
                desktop.focus = nullptr;
            }
            raise_root(*window);
            layout_layer(entry);
            index_window(*window);
            if (!update_work(desktop) && window->above && window->above->parent)
            {
                index_group(*window->above);
            }
            settle();
            return Status::success();
        }
    }
    return Status::no_device("no such layer");
}

void Service::layout_layer(Layer& entry)
{
    if (!screen_.width)
    {
        return;
    }
    auto& window = *entry.window;
    const auto& r = entry.options;
    const auto x =
        fit(screen_.width, r.width, r.left, r.right, r.anchors & OK_WINDOW_EDGE_LEFT, r.anchors & OK_WINDOW_EDGE_RIGHT);
    const auto y =
        fit(screen_.height,
            r.height,
            r.top,
            r.bottom,
            r.anchors & OK_WINDOW_EDGE_TOP,
            r.anchors & OK_WINDOW_EDGE_BOTTOM);
    window.x = x.start;
    window.y = y.start;
    configure(window, x.extent, y.extent);
}

void Service::remove_layer(Window& window)
{
    auto& desktop = *window.connection->desktop;
    for (auto& entry : desktop.layers)
    {
        if (entry.window == &window)
        {
            entry = {};
            update_work(desktop);
            return;
        }
    }
}

Window* Service::keyboard_focus(Desktop& desktop)
{
    Window* best{};
    for (const auto& entry : desktop.layers)
    {
        auto* window = entry.window;
        if (window && window->keyboard == OK_WINDOW_KEYBOARD_EXCLUSIVE && window->content
            && (!best || desktop.index->rank(*window) > desktop.index->rank(*best)))
        {
            best = window;
        }
    }
    return best ? best : desktop.focus;
}

bool Service::update_work(Desktop& desktop, bool screen_changed)
{
    if (!screen_.width)
    {
        return false;
    }
    u32 left{}, right{}, top{}, bottom{};
    for (const auto& entry : desktop.layers)
    {
        if (!entry.window || !entry.window->content || !entry.options.exclusive)
        {
            continue;
        }
        const auto edge = exclusive_edge(entry.options.anchors);
        auto& depth = edge == OK_WINDOW_EDGE_LEFT    ? left
                      : edge == OK_WINDOW_EDGE_RIGHT ? right
                      : edge == OK_WINDOW_EDGE_TOP   ? top
                                                     : bottom;
        if (entry.options.exclusive > depth)
        {
            depth = entry.options.exclusive;
        }
    }
    // A mode change can leave less room than the sum of the zones.
    const auto x = screen_.width - 2 * screen_.border - 1;
    const auto y = screen_.height - screen_.title - 2 * screen_.border - 1;
    left = lesser(left, x);
    top = lesser(top, y);
    const auto width = screen_.width - left - lesser(right, x - left);
    const auto height = screen_.height - top - lesser(bottom, y - top);
    auto& work = desktop.work;
    if (!screen_changed && work.x == left && work.y == top && work.width == width && work.height == height)
    {
        return false;
    }
    work = {left, top, width, height};
    for (auto* observer = desktop.observers; observer; observer = observer->observer_next)
    {
        if (!observer->output_unread)
        {
            observer->output_unread = true;
            notify(*observer);
        }
    }
    if (screen_changed)
    {
        return true; // SET_SCREEN already visits each affected group.
    }
    for (usize i = 0; i < desktop.maximized.size(); ++i)
    {
        for (auto bits = desktop.maximized[i]; bits; bits &= bits - 1)
        {
            auto& window = *desktop.index->slots[32 * i + lowest_bit(bits)];
            fill_screen(window);
            index_window(window); // fit_popups visits the children once.
        }
    }
    fit_popups(desktop);
    if (candidate_ && candidate_->connection->desktop == &desktop && !(field_->state & OK_WINDOW_STATE_MAXIMIZED))
    {
        place_candidate();
    }
    return true;
}
} // namespace ok::window
