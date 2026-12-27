#include "ok/window/service.hpp"

namespace ok::window
{
Status Service::get_desktops(Connection& manager, ok_window_desktops& request)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    request = {};
    request.size = sizeof(request);
    for (const auto& desktop : desktops_)
    {
        if (desktop.number)
        {
            auto& entry = request.entries[request.count++];
            entry.size = sizeof(entry);
            entry.desktop = desktop.number;
            entry.uid = desktop.uid;
            entry.flags = (desktop.greeter ? OK_WINDOW_DESKTOP_GREETER : 0U)
                          | (desktop.number == shown_ ? OK_WINDOW_DESKTOP_SHOWN : 0U)
                          | (desktop.locked ? OK_WINDOW_DESKTOP_LOCKED : 0U)
                          | (desktop.cover_wanted || desktop.retiring ? OK_WINDOW_DESKTOP_LOCK_PENDING : 0U)
                          | (desktop.locked && desktop.blanked ? OK_WINDOW_DESKTOP_BLANKED : 0U)
                          | (desktop.ready ? OK_WINDOW_DESKTOP_READY : 0U);
            if (desktop.shell)
            {
                entry.shell_pid = desktop.shell->account ? desktop.shell->account->pid : 0;
                entry.shell = desktop.shell_generation;
                entry.flags |= desktop.shell->unresponsive ? OK_WINDOW_DESKTOP_SHELL_UNRESPONSIVE : 0U;
            }
            entry.flags |= desktop.method ? OK_WINDOW_DESKTOP_INPUT_METHOD : 0U;
            entry.activity_ns = desktop.activity_ns;
        }
    }
    manager.watch_desktops = true;
    return Status::success();
}

Status Service::retire_shell(const Connection& manager, const ok_window_retire_shell& request, Retired& retired)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    auto* desktop = find_desktop(request.desktop);
    if (!desktop || !desktop->shell || request.shell != desktop->shell_generation)
    {
        return Status::no_device("old shell");
    }
    hang_up(*desktop->shell, retired);
    return Status::success();
}

void Service::activity(u64 nanoseconds)
{
    tick(nanoseconds);
    if (auto* desktop = find_desktop(shown_); desktop && nanoseconds > desktop->activity_ns)
    {
        desktop->activity_ns = nanoseconds;
    }
}

void Service::desktops_changed()
{
    if (manager_ && manager_->watch_desktops && !manager_->desktops_unread)
    {
        manager_->desktops_unread = true;
        notify(*manager_);
    }
}

void Service::ready_changed(Desktop& desktop, bool added)
{
    const bool was = desktop.ready != 0;
    if (added)
    {
        ++desktop.ready;
    }
    else
    {
        --desktop.ready;
    }
    if (was != (desktop.ready != 0))
    {
        desktops_changed();
    }
}
} // namespace ok::window
