#include "ok/window/service.hpp"

namespace ok::window
{
Status Service::designate(const Connection& manager, const ok_window_input_method& request, Retired& retired)
{
    if (manager_ != &manager)
    {
        return Status::permission("not the manager");
    }
    if (request.reserved)
    {
        return Status::invalid_argument("input method record");
    }
    auto* desktop = find_desktop(request.desktop);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    if (desktop->greeter)
    {
        return Status::permission("no input method on the greeter");
    }
    Account* next{};
    if (request.pid)
    {
        for (auto* at = connections_; at; at = at->next)
        {
            if (!at->role && at->account && at->account->pid == request.pid && !at->account->retired)
            {
                if (at->owner != desktop->uid)
                {
                    return Status::permission("another user's engine");
                }
                next = at->account;
                break;
            }
        }
        if (!next)
        {
            return Status::no_device("no live engine opener");
        }
    }
    revoke_method(*desktop, retired);
    desktop->designated = next;
    return Status::success();
}

void Service::revoke_method(Desktop& desktop, Retired& retired)
{
    desktop.designated = nullptr;
    auto* method = desktop.method;
    if (!method)
    {
        return;
    }
    if (focused_ && focused_->connection->desktop == &desktop)
    {
        end_field(true);
    }
    desktop.method = nullptr;
    remove_all(*method, retired);
    detach_observer(*method);
    --desktop.connections;
    method->desktop = nullptr;
    method->ended = true;
    method->field_unread = false;
    method->queue_count = 0;
    method->queue_lost = false;
    watch_queue(*method);
    notify(*method);
    settle();
}

void Service::field_changed(Connection& connection)
{
    connection.field_unread = true;
    notify(connection);
}

Status Service::set_text_field(Connection& connection, ok_window_text_field& request, bool defer)
{
    if (connection.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!focused_ || focused_->connection != &connection || focused_->number != request.window)
    {
        return Status::permission("only the focused window has a field");
    }
    if (request.flags & ~(OK_WINDOW_FIELD_ENABLED | OK_WINDOW_FIELD_SECRET))
    {
        return Status::invalid_argument("field flags");
    }
    if (request.generation && (!field_ || request.generation != generation_))
    {
        return Status::no_device("old field");
    }
    if (request.flags != OK_WINDOW_FIELD_ENABLED || focused_->layer == OK_WINDOW_LAYER_LOCK)
    {
        end_field(false);
        request.generation = 0;
        return Status::success();
    }
    const auto& caret = request.caret;
    if (caret.x > OK_WINDOW_MAX_EDGE || caret.y > OK_WINDOW_MAX_EDGE || caret.width > OK_WINDOW_MAX_EDGE - caret.x
        || caret.height > OK_WINDOW_MAX_EDGE - caret.y)
    {
        return Status::invalid_argument("field caret");
    }
    if (!request.generation)
    {
        end_field(false);
        if (!++generation_)
        {
            ++generation_;
        }
        request.generation = generation_;
        field_pending_ = true;
        return defer ? Status::success() : finish_field(connection, request, true);
    }
    caret_ = caret;
    if (candidate_)
    {
        place_candidate();
        rehover();
    }
    if (auto* method = connection.desktop->method)
    {
        field_changed(*method);
    }
    return Status::success();
}

// Focus or a newer field can supersede a reply while it is being copied.
Status Service::finish_field(const Connection& connection, const ok_window_text_field& request, bool copied)
{
    if (!field_pending_ || !focused_ || focused_->connection != &connection || focused_->number != request.window
        || request.generation != generation_)
    {
        return Status::no_device("old activation");
    }
    field_pending_ = false;
    if (!copied)
    {
        return Status::fault("field reply");
    }
    if (focused_->layer == OK_WINDOW_LAYER_LOCK)
    {
        return Status::permission("lock layer");
    }
    field_ = focused_;
    caret_ = request.caret;
    if (auto* method = connection.desktop->method)
    {
        field_changed(*method);
    }
    return Status::success();
}

void Service::deliver_key(Window& window, const QueuedEvent& event)
{
    auto& connection = *window.connection;
    if (event.on && event.serial == connection.desktop->input_serial)
    {
        connection.last_serial = event.serial;
        connection.press_root = window.number;
    }
    queue(connection, event);
    notify(connection);
}

// A release can precede the decision on its press or wait behind another key.
bool Service::intercept(Pressed& pressed, QueuedEvent event)
{
    if (!field_ || field_->number != event.window || !field_->connection->desktop->method)
    {
        return false;
    }
    auto& method = *field_->connection->desktop->method;
    const bool offer = event.on || pressed.route != Route::direct;
    if (key_count_ == intercepted_.size() || method.queue_lost || method.queue_count == OK_WINDOW_MAX_QUEUED)
    {
        end_field(true);
        return false;
    }
    if (offer)
    {
        auto copy = event;
        copy.x = static_cast<i32>(generation_);
        queue(method, copy);
        notify(method);
    }
    if (!event.on && (!key_count_ || pressed.route == Route::consumed))
    {
        return false;
    }
    if (event.on)
    {
        pressed.route = Route::waiting;
    }
    event.queued_ms = static_cast<u32>(milliseconds_);
    intercepted_[(first_key_ + key_count_++) % intercepted_.size()] = {event, pressed.route};
    return true;
}

void Service::decide(bool forward)
{
    const auto& press = intercepted_[first_key_].event;
    const auto route = forward ? Route::forwarded : Route::consumed;
    for (auto& down : pressed_)
    {
        if (down.window == press.window && down.serial == press.serial)
        {
            down.route = route;
        }
    }
    for (u32 i = 1; i < key_count_; ++i)
    {
        auto& later = intercepted_[(first_key_ + i) % intercepted_.size()];
        if (later.event.serial == press.serial)
        {
            later.route = route;
            break;
        }
    }
    if (forward)
    {
        deliver_key(*field_, press);
    }
    do
    {
        first_key_ = (first_key_ + 1) % intercepted_.size();
        --key_count_;
        const auto& next = intercepted_[first_key_];
        if (!key_count_ || next.event.on)
        {
            break;
        }
        if (next.route != Route::consumed)
        {
            deliver_key(*field_, next.event);
        }
    } while (true);
}

Status Service::return_key(Connection& method, const ok_window_return_key& request)
{
    if (method.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!method.desktop || method.desktop->method != &method)
    {
        return Status::permission("not the input method");
    }
    if (!field_ || field_->connection->desktop != method.desktop || request.generation != generation_)
    {
        return Status::no_device("old field");
    }
    if (!offered_ || !key_count_ || intercepted_[first_key_].event.serial != request.serial
        || (request.action != OK_WINDOW_KEY_FORWARD && request.action != OK_WINDOW_KEY_CONSUME))
    {
        return Status::invalid_argument("not the oldest offered key");
    }
    --offered_;
    decide(request.action == OK_WINDOW_KEY_FORWARD);
    check_method();
    return Status::success();
}

void Service::check_method()
{
    if (field_
        && (field_->connection->queue_lost
            || (key_count_ && static_cast<u32>(milliseconds_) - intercepted_[first_key_].event.queued_ms >= 1000)))
    {
        end_field(!field_->connection->queue_lost);
    }
}

void Service::end_field(bool recover)
{
    field_pending_ = false;
    if (!field_)
    {
        return;
    }
    auto& owner = *field_->connection;
    while (key_count_)
    {
        decide(recover);
    }
    for (auto& down : pressed_)
    {
        if (down.window == field_->number)
        {
            if (down.route == Route::consumed)
            {
                down.window = 0;
            }
            down.route = Route::direct;
        }
    }
    dismiss_candidate();
    field_ = nullptr;
    offered_ = 0;
    if (auto* method = owner.desktop->method)
    {
        // Drop unread offers. Preserve independent pointer events.
        u32 kept = 0;
        for (u32 i = 0; i < method->queue_count; ++i)
        {
            const auto& item = method->queue[(method->queue_head + i) % OK_WINDOW_MAX_QUEUED];
            if (item.type != OK_WINDOW_EVENT_KEY)
            {
                method->queue[(method->queue_head + kept++) % OK_WINDOW_MAX_QUEUED] = item;
            }
        }
        method->queue_count = kept;
        watch_queue(*method);
        field_changed(*method);
    }
    field_changed(owner);
}

void Service::place_candidate()
{
    auto& window = *candidate_;
    const auto& work = window.connection->desktop->work;
    const auto area = content_area(*field_);
    const auto fit = [](i32 wanted, u32 start, u32 room, u32& size)
    {
        if (!room)
        {
            return wanted;
        }
        size = size > room ? room : size;
        const auto low = static_cast<i32>(start);
        const auto high = static_cast<i32>(start + room - size);
        return wanted < low ? low : wanted > high ? high : wanted;
    };
    u32 width = window.popup_width;
    u32 height = window.popup_height;
    const auto x = fit(area.x + static_cast<i32>(caret_.x), work.x, work.width, width);
    const auto top = area.y + static_cast<i32>(caret_.y);
    const auto below = top + static_cast<i32>(caret_.height);
    const auto y =
        fit(below + static_cast<i32>(height) > static_cast<i32>(work.y + work.height) ? top - static_cast<i32>(height)
                                                                                      : below,
            work.y,
            work.height,
            height);
    if (x != window.x || y != window.y || width != window.width || height != window.height)
    {
        window.x = x;
        window.y = y;
        configure(window, width, height);
        index_window(window);
        scene_changed();
    }
}

void Service::dismiss_candidate()
{
    if (!candidate_)
    {
        return;
    }
    auto& window = *candidate_;
    candidate_ = nullptr;
    window.dismissed = true;
    window.dismissed_unread = true;
    window.dismissed_serial = generation_;
    if (window.content)
    {
        give_back(window, *window.content);
        window.content = nullptr;
    }
    if (grab_.window == &window)
    {
        grab_ = {};
    }
    index_window(window);
    notify(*window.connection);
    scene_changed();
    rehover();
}
} // namespace ok::window
