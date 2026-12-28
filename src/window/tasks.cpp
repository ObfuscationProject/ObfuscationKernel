#include "ok/core/lowest_bit.hpp"
#include "ok/window/service.hpp"

namespace ok::window
{
namespace
{
Status shell_role(const Connection& shell)
{
    if (shell.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    return shell.desktop && shell.desktop->shell == &shell ? Status::success() : Status::permission("not the shell");
}
} // namespace

void Service::list_changed(Desktop& desktop)
{
    if (auto* shell = desktop.shell; shell && !shell->ended && !shell->list_unread)
    {
        shell->list_unread = true;
        notify(*shell);
    }
}

u32 Service::scene_flags(const Window& window) const
{
    return (focused_ == &window ? OK_WINDOW_SCENE_FOCUSED : 0U)
           | (window.undecorated ? OK_WINDOW_SCENE_UNDECORATED : 0U)
           | (window.connection->unresponsive ? OK_WINDOW_SCENE_UNRESPONSIVE : 0U);
}

Status Service::get_toplevel(const Connection& shell, ok_window_toplevel& request) const
{
    if (auto status = shell_role(shell); !status)
    {
        return status;
    }
    const auto start = request.cursor;
    if (start > OK_WINDOW_MAX_DESKTOP_WINDOWS)
    {
        return Status::invalid_argument("task cursor");
    }
    request = {};
    request.size = sizeof(request);
    const auto& desktop = *shell.desktop;
    for (u32 word = start / 32; word < desktop.toplevels.size(); ++word)
    {
        const auto mask = word == start / 32 ? ~0U << (start % 32) : ~0U;
        if (const auto bits = desktop.toplevels[word] & mask)
        {
            const auto slot = 32 * word + lowest_bit(bits);
            const auto& window = *desktop.index->slots[slot];
            request.cursor = slot + 1;
            request.window = window.number;
            request.pid = window.connection->account ? window.connection->account->pid : 0;
            request.state = window.state;
            request.flags = scene_flags(window);
            for (usize i = 0; i < window.title.size; ++i)
            {
                request.title[i] = window.title.bytes[i];
            }
            for (usize i = 0; i < window.application.size; ++i)
            {
                request.application[i] = window.application.bytes[i];
            }
            break;
        }
    }
    return Status::success();
}

Status Service::task(const Connection& shell, const ok_window_task& request)
{
    if (auto status = shell_role(shell); !status)
    {
        return status;
    }
    if (request.reserved)
    {
        return Status::invalid_argument("task record");
    }
    auto* window = shell.desktop->index->slots[request.window % OK_WINDOW_MAX_DESKTOP_WINDOWS];
    if (!window || window->number != request.window || window->kind != OK_WINDOW_KIND_TOPLEVEL || !window->content)
    {
        return Status::no_device("no such task");
    }
    switch (request.action)
    {
        case OK_WINDOW_TASK_ACTIVATE:
            activate(*window);
            break;
        case OK_WINDOW_TASK_MINIMIZE:
            if (window->state & OK_WINDOW_STATE_MINIMIZED)
            {
                return Status::success();
            }
            set_state(*window, window->state | OK_WINDOW_STATE_MINIMIZED);
            break;
        case OK_WINDOW_TASK_CLOSE:
            return ask_close(window->number);
        default:
            return Status::invalid_argument("task action");
    }
    settle();
    return Status::success();
}

// Only nonempty queues awaiting their first late event need a deadline.
void Service::watch_queue(Connection& connection)
{
    constexpr u32 delay = 5000;
    const auto age = connection.queue_count
                         ? static_cast<u32>(milliseconds_) - connection.queue[connection.queue_head].queued_ms
                         : 0;
    const bool slow = age >= delay;
    if (connection.unresponsive != slow)
    {
        connection.unresponsive = slow;
        if (connection.desktop && connection.desktop->shell == &connection)
        {
            desktops_changed();
        }
        if (connection.desktop && connection.window_count)
        {
            list_changed(*connection.desktop);
            if (shown_ == connection.desktop->number)
            {
                scene_changed();
            }
        }
    }
    if (connection.queue_count && !slow)
    {
        const auto deadline = milliseconds_ + delay - age;
        if (deadline < next_check_)
        {
            next_check_ = deadline;
        }
        if (!connection.timed_link)
        {
            connection.timed_link = &timed_;
            connection.timed_next = timed_;
            if (timed_)
            {
                timed_->timed_link = &connection.timed_next;
            }
            timed_ = &connection;
        }
    }
    else if (connection.timed_link)
    {
        *connection.timed_link = connection.timed_next;
        if (connection.timed_next)
        {
            connection.timed_next->timed_link = connection.timed_link;
        }
        connection.timed_link = nullptr;
    }
}

void Service::tick(u64 nanoseconds)
{
    const auto now = nanoseconds / 1'000'000;
    if (now > milliseconds_)
    {
        milliseconds_ = now;
    }
    check_method();
    if (milliseconds_ >= next_check_)
    {
        next_check_ = ~u64{0};
        for (auto* at = timed_; at; at = at->timed_next)
        {
            watch_queue(*at);
        }
    }
}
} // namespace ok::window
