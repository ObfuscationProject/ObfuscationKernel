#include "ok/sched/terminal.hpp"
#include "ok/window/service.hpp"

namespace ok::window
{
Status Service::designate(const Connection& manager, const ok_window_designate& request, Retired& retired, bool shell)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    if (request.flags & ~OK_WINDOW_DESIGNATE_NEXT_OPEN || (!request.pid && request.flags))
    {
        return Status::invalid_argument("designation flags");
    }
    auto* desktop = find_desktop(request.desktop);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    if (shell && desktop->shell)
    {
        return Status::busy("retire the shell first");
    }
    if (!shell && desktop->greeter)
    {
        return Status::permission("no input method on the greeter");
    }
    Designation grant{};
    if (request.flags)
    {
        grant.next_pid = request.pid;
    }
    else if (request.pid)
    {
        for (auto* at = connections_; at; at = at->next)
        {
            if (!at->role && at->account && at->account->pid == request.pid && !at->opener_retired)
            {
                if (at->owner != desktop->uid)
                {
                    return Status::permission("another user's opener");
                }
                grant.opener = at;
                break;
            }
        }
        if (!grant.opener)
        {
            return Status::no_device("no live service opener");
        }
    }
    if (!shell)
    {
        revoke_method(*desktop, retired);
    }
    (shell ? desktop->shell_grant : desktop->method_grant) = grant;
    return Status::success();
}

void Service::revoke_method(Desktop& desktop, Retired& retired)
{
    desktop.method_grant = {};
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
    hang_up(*method, retired);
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
    const auto action = request.action;
    const bool begin = action == OK_WINDOW_FIELD_BEGIN;
    const bool check = action == OK_WINDOW_FIELD_CHECK;
    const auto& caret = request.caret;
    if (action < OK_WINDOW_FIELD_BEGIN || action > OK_WINDOW_FIELD_CHECK || !request.window || begin != !request.field
        || check != (request.peer_pid != 0)
        || ((!begin && action != OK_WINDOW_FIELD_UPDATE) && (caret.x || caret.y || caret.width || caret.height))
        || caret.x > OK_WINDOW_MAX_EDGE || caret.y > OK_WINDOW_MAX_EDGE || caret.width > OK_WINDOW_MAX_EDGE - caret.x
        || caret.height > OK_WINDOW_MAX_EDGE - caret.y)
    {
        return Status::invalid_argument("field record");
    }
    auto* desktop = connection.desktop;
    if (!desktop || desktop->greeter || !connection.account || connection.opener_retired
        || connection.owner != desktop->uid
        || (connection.role != OK_WINDOW_ROLE_PROGRAM && !(check && desktop->method == &connection)))
    {
        return Status::permission("field endpoint");
    }
    if (!begin && (!field_ || field_->number != request.window || request.field != generation_))
    {
        return Status::no_device("old field");
    }
    if (!focused_ || focused_->kind != OK_WINDOW_KIND_TOPLEVEL || focused_->number != request.window
        || focused_->connection->role != OK_WINDOW_ROLE_PROGRAM || focused_->connection->desktop != desktop
        || (desktop->method != &connection && focused_->connection != &connection))
    {
        return Status::permission("only the focused program has a field");
    }
    auto& owner = *focused_->connection;
    auto* method = desktop->method;
    if (!method || !compositor_ || desktop->locked || shown_ != desktop->number || owner.queue_lost
        || method->queue_lost)
    {
        return Status::no_device("no live field endpoints");
    }
    if (check)
    {
        auto& peer = &owner == &connection ? *method : owner;
        return peer.opened_by(request.peer_pid, desktop->uid) ? Status::success()
                                                              : Status::permission("wrong field peer");
    }
    if (action == OK_WINDOW_FIELD_END)
    {
        end_field(dispatch_ != 0);
        return Status::success();
    }
    if (begin)
    {
        if (dispatch_ && key_count_)
        {
            return Status::busy("finish dispatch first");
        }
        // The program must dispatch earlier input before selecting a widget.
        for (u32 i = 0; i < owner.queue_count; ++i)
        {
            const auto& event = owner.queue[(owner.queue_head + i) % OK_WINDOW_MAX_QUEUED];
            if (event.type == OK_WINDOW_EVENT_BUTTON || event.decided
                || (event.type == OK_WINDOW_EVENT_KEY && event.on))
            {
                return Status::busy("dispatch earlier input");
            }
        }
        if (generation_ == ~u64{0})
        {
            return Status::no_space("field generations");
        }
        end_field(false);
        request.field = ++generation_;
        field_pending_ = true;
        return defer ? Status::success() : finish_field(connection, request, true);
    }
    caret_ = caret;
    if (candidate_)
    {
        place_candidate();
        rehover();
    }
    field_changed(*method);
    return Status::success();
}

// Focus or a newer field can supersede a reply while it is being copied.
Status Service::finish_field(Connection& connection, const ok_window_text_field& request, bool copied)
{
    if (!field_pending_ || !focused_ || focused_->connection != &connection || focused_->number != request.window
        || request.field != generation_)
    {
        return Status::no_device("old activation");
    }
    field_pending_ = false;
    if (!copied)
    {
        end_field(false);
        return Status::fault("field reply");
    }
    connection.field_unread = false;
    field_ = focused_;
    caret_ = request.caret;
    field_changed(*connection.desktop->method);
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

// The program may change widgets in response to any forwarded key.
void Service::offer_key()
{
    if (!key_count_ || dispatch_)
    {
        return;
    }
    auto& method = *field_->connection->desktop->method;
    auto& press = intercepted_[first_key_].event;
    press.x = static_cast<i32>(generation_);
    press.y = static_cast<i32>(generation_ >> 32);
    queue(method, press);
    for (u32 i = 1; i < key_count_; ++i)
    {
        auto& later = intercepted_[(first_key_ + i) % intercepted_.size()].event;
        if (later.serial == press.serial)
        {
            later.x = press.x;
            later.y = press.y;
            queue(method, later);
            break;
        }
    }
    notify(method);
}

// The latest earlier press can still be waiting for its first offer.
void Service::candidate_action(QueuedEvent event)
{
    auto& method = *candidate_->connection;
    if (!key_count_ && !dispatch_)
    {
        queue(method, event);
        notify(method);
        check_method();
        return;
    }
    if (action_count_ == actions_.size())
    {
        method.queue_lost = true;
        end_field(true);
        return;
    }
    u32 after = dispatch_;
    for (u32 i = key_count_; i; --i)
    {
        const auto& key = intercepted_[(first_key_ + i - 1) % intercepted_.size()].event;
        if (key.on)
        {
            after = key.serial;
            break;
        }
    }
    event.queued_ms = static_cast<u32>(milliseconds_);
    actions_[(first_action_ + action_count_++) % actions_.size()] = {event, after};
}

void Service::dispatch_actions(u32 serial)
{
    while (action_count_ && actions_[first_action_].after == serial)
    {
        const auto& event = actions_[first_action_].event;
        if (candidate_ && candidate_->number == event.window)
        {
            queue(*candidate_->connection, event);
            notify(*candidate_->connection);
        }
        first_action_ = (first_action_ + 1) % actions_.size();
        --action_count_;
    }
}

void Service::stop_repeat(u32 serial)
{
    QueuedEvent stop{};
    stop.type = OK_WINDOW_EVENT_REPEAT_STOP;
    stop.serial = serial;
    stop.milliseconds = now_;
    send(*field_, stop);
}

bool Service::intercept(Pressed& pressed, QueuedEvent event)
{
    if (!field_ || field_->number != event.window)
    {
        return false;
    }
    auto& method = *field_->connection->desktop->method;
    if (key_count_ == intercepted_.size() || method.queue_count == OK_WINDOW_MAX_QUEUED)
    {
        end_field(true);
        return false;
    }
    if (!event.on)
    {
        const bool offered = !dispatch_ && key_count_ && intercepted_[first_key_].event.serial == event.serial;
        if (offered || pressed.route == Route::forwarded || pressed.route == Route::consumed)
        {
            event.x = static_cast<i32>(generation_);
            event.y = static_cast<i32>(generation_ >> 32);
            queue(method, event);
            notify(method);
        }
        if (!key_count_ || pressed.route == Route::consumed)
        {
            return false;
        }
        if (pressed.route != Route::waiting)
        {
            stop_repeat(event.serial);
        }
    }
    else
    {
        pressed.route = Route::waiting;
    }
    event.queued_ms = static_cast<u32>(milliseconds_);
    intercepted_[(first_key_ + key_count_++) % intercepted_.size()] = {event, pressed.route};
    if (key_count_ == 1)
    {
        offer_key();
    }
    return true;
}

void Service::decide(bool forward, bool answered)
{
    auto press = intercepted_[first_key_].event;
    press.decided = answered;
    const auto route = forward ? Route::forwarded : Route::consumed;
    for (auto& down : pressed_)
    {
        if (down.window == press.window && down.serial == press.serial)
        {
            down.route = route;
        }
    }
    bool released_behind_press = false;
    for (u32 i = 1; i < key_count_; ++i)
    {
        auto& later = intercepted_[(first_key_ + i) % intercepted_.size()];
        if (later.event.serial == press.serial)
        {
            later.route = route;
            released_behind_press = i > 1;
            break;
        }
    }
    if (forward)
    {
        deliver_key(*field_, press);
        if (answered && released_behind_press)
        {
            stop_repeat(press.serial);
        }
    }
    else if (answered)
    {
        press.type = OK_WINDOW_EVENT_KEY_CONSUMED;
        press.code = 0;
        press.on = false;
        queue(*field_->connection, press);
        notify(*field_->connection);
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

Status Service::return_key(Connection& connection, const ok_window_return_key& request)
{
    if (connection.ended)
    {
        return Status::no_device("the connection has ended");
    }
    if (request.reserved || !request.serial || !request.field)
    {
        return Status::invalid_argument("key record");
    }
    if (!field_ || request.field != generation_)
    {
        return Status::no_device("old field");
    }
    if (request.action == OK_WINDOW_KEY_DISPATCHED)
    {
        if (field_->connection != &connection)
        {
            return Status::permission("not the program");
        }
        if (!decision_read_ || request.serial != dispatch_)
        {
            return Status::invalid_argument("not the delivered decision");
        }
        dispatch_ = 0;
        decision_read_ = false;
        dispatch_actions(request.serial);
        offer_key();
    }
    else
    {
        if (field_->connection->desktop->method != &connection)
        {
            return Status::permission("not the input method");
        }
        if (!offer_read_ || !key_count_ || intercepted_[first_key_].event.serial != request.serial
            || (request.action != OK_WINDOW_KEY_FORWARD && request.action != OK_WINDOW_KEY_CONSUME))
        {
            return Status::invalid_argument("not the offered key");
        }
        offer_read_ = false;
        dispatch_ = request.serial;
        decide(request.action == OK_WINDOW_KEY_FORWARD, true);
    }
    check_method();
    return Status::success();
}

void Service::check_method()
{
    if (!field_ && !field_pending_)
    {
        return;
    }
    const auto& owner = *focused_->connection;
    if (owner.queue_lost || owner.desktop->method->queue_lost
        || (action_count_
            && static_cast<u32>(milliseconds_) - actions_[first_action_].event.queued_ms
                   >= method_patience_milliseconds)
        || (key_count_
            && static_cast<u32>(milliseconds_) - intercepted_[first_key_].event.queued_ms
                   >= method_patience_milliseconds))
    {
        end_field(!owner.queue_lost);
    }
}

void Service::revoke_pty(u64 generation)
{
    if (pty_ && generation == generation_)
    {
        end_field(true);
    }
}

void Service::end_field(bool recover)
{
    if (pty_)
    {
        pty_->foreground.store(0, std::memory_order_relaxed);
        pty_ = nullptr;
    }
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
    action_count_ = 0;
    dismiss_candidate();
    field_ = nullptr;
    dispatch_ = 0;
    offer_read_ = false;
    decision_read_ = false;
    if (auto* method = owner.desktop->method)
    {
        // All ordered engine events belong to the retired field.
        method->pass.queued = 0;
        method->queue_count = 0;
        watch_queue(*method);
        field_changed(*method);
    }
    owner.reset_after = owner.queue_count;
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
        if (window.shown && window.connection->desktop->number == shown_)
        {
            scene_changed();
        }
        withdraw_oversized(window, width, height);
        window.x = x;
        window.y = y;
        configure(window, width, height);
        index_window(window);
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
    for (auto& down : pressed_)
    {
        if (down.window == window.number)
        {
            down.window = down.desktop = 0;
        }
    }
    if (window.shown && window.connection->desktop->number == shown_)
    {
        scene_changed();
    }
    window.cancel_frame();
    window.dismissed = true;
    window.dismissed_unread = true;
    window.dismissed_serial = 0;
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
    rehover();
}
} // namespace ok::window
