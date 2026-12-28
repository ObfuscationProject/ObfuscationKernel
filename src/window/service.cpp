#include "ok/window/service.hpp"

#include "ok/uapi/input.h"

namespace ok::window
{
namespace
{
// A title goes to the compositor and the shell as it is: well-formed UTF-8
// without control characters, ended by a zero inside the array.
bool valid_text(const char (&source)[OK_WINDOW_TEXT_CAPACITY])
{
    usize size = 0;
    while (size < OK_WINDOW_TEXT_CAPACITY && source[size])
    {
        ++size;
    }
    if (size == OK_WINDOW_TEXT_CAPACITY)
    {
        return false;
    }
    for (usize at = 0; at < size;)
    {
        const u32 first = static_cast<u8>(source[at]);
        const usize length = first < 0x80   ? 1
                             : first < 0xc2 ? 0
                             : first < 0xe0 ? 2
                             : first < 0xf0 ? 3
                             : first < 0xf5 ? 4
                                            : 0;
        if (!length || length > size - at)
        {
            return false;
        }
        u32 code = length == 1 ? first : first & (0x7fU >> length);
        for (usize i = 1; i < length; ++i)
        {
            const u32 next = static_cast<u8>(source[at + i]);
            if ((next & 0xc0) != 0x80)
            {
                return false;
            }
            code = (code << 6) | (next & 0x3f);
        }
        if ((length == 3 && code < 0x800) || (length == 4 && code < 0x10000) || code > 0x10ffff
            || (code >= 0xd800 && code < 0xe000) || code < 0x20 || (code >= 0x7f && code < 0xa0))
        {
            return false;
        }
        at += length;
    }
    return true;
}

void take_text(const char (&source)[OK_WINDOW_TEXT_CAPACITY], Text& text)
{
    text = {};
    while (source[text.size])
    {
        text.bytes[text.size] = source[text.size];
        ++text.size;
    }
}

// Printable ASCII; spaces only among the parameters, after the first semicolon.
bool valid_type(const char (&source)[OK_WINDOW_TYPE_CAPACITY])
{
    usize size = 0;
    bool parameters = false;
    while (size < OK_WINDOW_TYPE_CAPACITY && source[size] >= (parameters ? ' ' : '!') && source[size] <= '~')
    {
        parameters |= size && source[size] == ';';
        ++size;
    }
    return size && size < OK_WINDOW_TYPE_CAPACITY && !source[size] && source[size - 1] != ' ' && source[0] != ';';
}

constexpr u32 next_serial(u32 serial)
{
    return serial == ~u32{0} ? 1 : serial + 1;
}

bool edge(u32 value)
{
    return value != 0 && value <= OK_WINDOW_MAX_EDGE;
}

u32 clamp(u32 value, u32 minimum, u32 maximum)
{
    if (maximum && value > maximum)
    {
        value = maximum;
    }
    return value < minimum ? minimum : value;
}

// The window whose popups, and theirs, `window` is among.
Window& root_of(Window& window)
{
    auto* root = &window;
    while (root->parent)
    {
        root = root->parent;
    }
    return *root;
}

bool within(const Window& window, const Window& ancestor)
{
    const auto* at = &window;
    while (at && at != &ancestor)
    {
        at = at->parent;
    }
    return at != nullptr;
}

template <usize Count>
bool zero(const u32 (&words)[Count])
{
    for (const auto word : words)
    {
        if (word)
        {
            return false;
        }
    }
    return true;
}

// The keys a modifier mask is made of; the locks are kept apart.
constexpr u32 key_tab = 15;
constexpr u32 key_caps_lock = 58;
constexpr u32 key_num_lock = 69;

u8 modifier_of(u32 code)
{
    switch (code)
    {
        case 42:
        case 54:
            return OK_WINDOW_MODIFIER_SHIFT;
        case 29:
        case 97:
            return OK_WINDOW_MODIFIER_CONTROL;
        case 56:
            return OK_WINDOW_MODIFIER_ALT;
        case 100:
            return OK_WINDOW_MODIFIER_ALT_GR;
        case 125:
        case 126:
            return OK_WINDOW_MODIFIER_SUPER;
        default:
            return 0;
    }
}

bool is_button(u32 code)
{
    return code >= OK_INPUT_BTN_LEFT && code < OK_INPUT_BTN_LEFT + 8;
}

// Joysticks, tablets' tools and touch: no window gets them yet.
bool is_other_button(u32 code)
{
    return code >= 0x100 && code < 0x160 && !is_button(code);
}

i32 bounded(i64 value, i64 minimum, i64 maximum)
{
    return static_cast<i32>(value < minimum ? minimum : value > maximum ? maximum : value);
}

// The last window of a toplevel's group: its popups follow it in the order.
Window& group_end(Window& toplevel)
{
    auto* last = &toplevel;
    while (last->above && last->above->parent)
    {
        last = last->above;
    }
    return *last;
}

// Moves a toplevel and its popups directly above `below`, null for the bottom.
void restack(Desktop& desktop, Window& toplevel, Window* below)
{
    auto& last = group_end(toplevel);
    if (below == &last || toplevel.below == below)
    {
        return;
    }
    for (auto* at = &toplevel; at != last.above; at = at->above)
    {
        desktop.index->erase(*at);
    }
    u32 rank = below ? desktop.index->rank(*below) + 1 : 0;
    for (auto* at = &toplevel; at != last.above; at = at->above)
    {
        desktop.index->insert(*at, rank++);
    }
    (toplevel.below ? toplevel.below->above : desktop.bottom) = last.above;
    (last.above ? last.above->below : desktop.top) = toplevel.below;
    auto* const above = below ? below->above : desktop.bottom;
    toplevel.below = below;
    last.above = above;
    (below ? below->above : desktop.bottom) = &toplevel;
    (above ? above->below : desktop.top) = &last;
}

// A connection whose desktop or seat has gone answers nothing else any more.
Status ended(const Connection& connection)
{
    return connection.ended ? Status::no_device("the connection has ended") : Status::success();
}

// Whether the connection may ask for windows at all.
Status usable(const Connection& connection)
{
    if (auto status = ended(connection); !status)
    {
        return status;
    }
    if (!connection.role)
    {
        return Status::invalid_argument("the connection has no role");
    }
    if (connection.role != OK_WINDOW_ROLE_PROGRAM && connection.role != OK_WINDOW_ROLE_SHELL
        && connection.role != OK_WINDOW_ROLE_INPUT_METHOD)
    {
        return Status::permission("not a program");
    }
    return Status::success();
}

constexpr u32 slot_of(u32 number)
{
    static_assert(OK_WINDOW_MAX_DESKTOP_WINDOWS == 256 && OK_WINDOW_MAX_EDGE == 8192);
    return number % OK_WINDOW_MAX_DESKTOP_WINDOWS;
}

Window* own_window(const Connection& connection, uptr number)
{
    auto* window = connection.desktop->index->slots[slot_of(static_cast<u32>(number))];
    return window && window->number == number && window->connection == &connection ? window : nullptr;
}

struct Owned
{
    Window* window{};
    Buffer** slot{};
};

Owned own_buffer(const Connection& connection, uptr number)
{
    for (auto* window = connection.windows; window; window = window->next)
    {
        for (auto& slot : window->buffers)
        {
            if (slot && slot->number == number)
            {
                return {window, &slot};
            }
        }
    }
    return {};
}

// A toplevel goes on top, a popup directly above its toplevel's other popups.
void stack(Desktop& desktop, Window& window)
{
    auto* below = desktop.top;
    if (window.parent)
    {
        below = &group_end(root_of(window));
    }
    window.below = below;
    window.above = below ? below->above : nullptr;
    (window.above ? window.above->below : desktop.top) = &window;
    (below ? below->above : desktop.bottom) = &window;
    if (window.parent)
    {
        window.popup_link = &desktop.popups;
        window.popup_next = desktop.popups;
        if (desktop.popups)
        {
            desktop.popups->popup_link = &window.popup_next;
        }
        desktop.popups = &window;
    }
    desktop.index->insert(window, below ? desktop.index->rank(*below) + 1 : 0);
    ++desktop.windows;
}

void unlink_popup(Window& window)
{
    *window.popup_link = window.popup_next;
    if (window.popup_next)
    {
        window.popup_next->popup_link = window.popup_link;
    }
    window.popup_link = nullptr;
}

void unstack(Desktop& desktop, Window& window)
{
    (window.above ? window.above->below : desktop.top) = window.below;
    (window.below ? window.below->above : desktop.bottom) = window.above;
    window.above = nullptr;
    window.below = nullptr;
    const u32 slot = slot_of(window.number);
    auto& block = desktop.index->blocks[slot / 32];
    block.visible &= ~(1U << (slot % 32));
    block.focusable &= ~(1U << (slot % 32));
    desktop.index->erase(window);
    --desktop.windows;
}

ok_window_event event_of(u32 type, u32 window)
{
    ok_window_event event{};
    event.size = sizeof(event);
    event.type = type;
    event.window = window;
    return event;
}

// One bit per slot in each plane, least significant plane first.
template <usize N>
void write_bits(std::array<u32, N>& planes, u32 bit, u32 value)
{
    for (auto& plane : planes)
    {
        plane = (value & 1) ? plane | bit : plane & ~bit;
        value >>= 1;
    }
}

template <usize N>
u32 greater_than(const std::array<u32, N>& planes, u32 value)
{
    u32 greater = 0;
    for (const auto plane : planes)
    {
        greater = (value & 1) ? greater & plane : greater | plane;
        value >>= 1;
    }
    return greater;
}

// Shift the ranks above a cut without walking the stacking list.
void shift_ranks(WindowIndex& index, u32 cut, bool insert)
{
    for (auto& block : index.blocks)
    {
        u32 carry = cut ? greater_than(block.rank, cut - 1) : ~u32{0};
        for (auto& plane : block.rank)
        {
            const u32 next = carry & (insert ? plane : ~plane);
            plane ^= carry;
            carry = next;
        }
    }
}
} // namespace

u32 WindowIndex::rank(const Window& window) const
{
    const u32 slot = slot_of(window.number);
    const auto& planes = blocks[slot / 32].rank;
    u32 result = 0;
    for (usize i = 0; i < planes.size(); ++i)
    {
        result |= ((planes[i] >> (slot % 32)) & 1) << i;
    }
    return result;
}

void WindowIndex::insert(Window& window, u32 position)
{
    const u32 slot = slot_of(window.number);
    shift_ranks(*this, position, true);
    write_bits(blocks[slot / 32].rank, 1U << (slot % 32), position);
    slots[slot] = &window;
}

void WindowIndex::erase(Window& window)
{
    shift_ranks(*this, rank(window) + 1, false);
    slots[slot_of(window.number)] = nullptr;
}

Window* WindowIndex::highest(i32 x, i32 y, bool focus) const
{
    Window* best = nullptr;
    u32 highest = 0;
    for (usize i = 0; i < blocks.size(); ++i)
    {
        const auto& block = blocks[i];
        u32 candidates = focus ? block.focusable : block.visible;
        if (!focus && candidates)
        {
            candidates &= ~greater_than(block.left, x) & ~greater_than(block.top, y);
            candidates &= (x ? greater_than(block.right, x - 1) : ~u32{0});
            candidates &= (y ? greater_than(block.bottom, y - 1) : ~u32{0});
        }
        if (!candidates)
        {
            continue;
        }
        // Select the greatest rank, even when every rectangle overlaps.
        u32 position = 0;
        for (usize j = block.rank.size(); j; --j)
        {
            if (const u32 upper = candidates & block.rank[j - 1])
            {
                position |= 1U << (j - 1);
                candidates = upper;
            }
        }
        if (!best || position > highest)
        {
            highest = position;
            usize bit = 0;
            while (!(candidates & 1))
            {
                candidates >>= 1;
                ++bit;
            }
            best = slots[i * 32 + bit];
        }
    }
    return best;
}

// Its parent is indexed as it is now: a group goes from the bottom up, and
// whatever moves or hides a window indexes the group. So a chain of popups
// costs one step for each and not a walk to its toplevel for each.
void Service::index_window(Window& window)
{
    const auto* const parent = window.parent;
    const bool was_shown = window.shown;
    window.shown_x = window.x + (parent ? parent->shown_x : 0);
    window.shown_y = window.y + (parent ? parent->shown_y : 0);
    window.shown = window.content && !window.dismissed && !(window.state & OK_WINDOW_STATE_MINIMIZED)
                   && (!parent || parent->shown);
    if (field_ == &window && candidate_)
    {
        place_candidate();
    }
    const u32 slot = slot_of(window.number);
    const u32 bit = 1U << (slot % 32);
    auto& block = window.connection->desktop->index->blocks[slot / 32];
    block.visible &= ~bit;
    block.focusable &= ~bit;
    if (!window.shown)
    {
        if (was_shown && parent && !window.dismissed && window.content)
        {
            hide_popup(window);
        }
        return;
    }
    if (window.kind == OK_WINDOW_KIND_TOPLEVEL)
    {
        block.focusable |= bit;
    }
    const auto area = content_area(window);
    const i64 grip = !window.framed() ? 0 : window.state & OK_WINDOW_STATE_MAXIMIZED ? screen_.border : screen_.grip;
    const i64 left = area.x - grip;
    const i64 top = area.y - grip - (window.framed() ? screen_.title : 0);
    const i64 right = i64{area.x} + area.width + grip - 1;
    const i64 bottom = i64{area.y} + area.height + grip - 1;
    constexpr i64 last = OK_WINDOW_MAX_EDGE - 1;
    if (right < 0 || bottom < 0 || left > last || top > last)
    {
        return;
    }
    block.visible |= bit;
    write_bits(block.left, bit, bounded(left, 0, last));
    write_bits(block.top, bit, bounded(top, 0, last));
    write_bits(block.right, bit, bounded(right, 0, last));
    write_bits(block.bottom, bit, bounded(bottom, 0, last));
}

void Service::index_group(Window& window, bool force)
{
    if (window.parent)
    {
        resolve_popup(window, force);
    }
    index_window(window);
    for (auto* at = window.above; at && at->parent; at = at->above)
    {
        resolve_popup(*at);
        index_window(*at);
    }
}

// ---- Connections and desktops ------------------------------------------------

Designation* Service::pending_open(u32 pid, u32 uid, Connection* connection)
{
    if (pid)
    {
        for (auto& desktop : desktops_)
        {
            if (desktop.number && desktop.uid == uid)
            {
                if (desktop.shell_grant.next_pid == pid || desktop.method_grant.next_pid == pid)
                {
                    const bool shell = desktop.shell_grant.next_pid == pid;
                    if (connection)
                    {
                        connection->reserved_role = shell ? OK_WINDOW_ROLE_SHELL : OK_WINDOW_ROLE_INPUT_METHOD;
                        connection->reserved_desktop = desktop.number;
                    }
                    return shell ? &desktop.shell_grant : &desktop.method_grant;
                }
            }
        }
    }
    return nullptr;
}

Status Service::open(Connection& connection, u32 uid, void* file, Account* candidate, u32 files)
{
    auto* grant = pending_open(candidate ? candidate->pid : 0, uid, &connection);
    u32 open = 0, total = 0, protected_opens = 0, managers = 0;
    for (const auto* other = connections_; other; other = other->next)
    {
        if (!other->reserved_role)
        {
            ++total;
            open += other->owner == uid;
        }
        else
        {
            protected_opens += other->reserved_role == connection.reserved_role
                               && other->reserved_desktop == connection.reserved_desktop;
            managers += other->reserved_role == OK_WINDOW_ROLE_MANAGER;
        }
        files -= files != 0;
    }
    total += files; // The files left are other services'.
    if (grant && protected_opens >= 2)
    {
        return Status::no_space("service files still held");
    }
    if (!grant && total >= ordinary_connections)
    {
        if (uid || managers >= 2)
        {
            return Status::no_space("window connections");
        }
        connection.reserved_role = OK_WINDOW_ROLE_MANAGER;
    }
    if (!grant && uid && open >= user_connection_capacity)
    {
        return Status::no_space("the user's connections");
    }
    if (candidate)
    {
        auto* account = accounts_;
        while (account && account->pid != candidate->pid)
        {
            account = account->next;
        }
        if (!account)
        {
            account = candidate;
            account->next = accounts_;
            accounts_ = account;
        }
        if (!uid && !grant && account->connections >= process_connection_capacity && managers < 2)
        {
            connection.reserved_role = OK_WINDOW_ROLE_MANAGER;
        }
        if (!connection.reserved_role && account->connections >= process_connection_capacity)
        {
            return Status::no_space("the process's connections");
        }
        ++account->connections;
        connection.account = account;
    }
    if (grant)
    {
        *grant = {&connection, 0};
    }
    connection.owner = uid;
    connection.file = file;
    connection.next = connections_;
    connections_ = &connection;
    return Status::success();
}

bool Service::retire_process(u32 pid, Retired& retired)
{
    bool manager = false;
    // Quotas stay with the opening PID. Authority ends with the process image.
    for (auto* at = connections_; at; at = at->next)
    {
        if (at->account && at->account->pid == pid)
        {
            at->opener_retired = true;
            if (at == compositor_)
            {
                // The seat retains its views until translation retirement.
                notify(*at);
            }
            else if (at == manager_)
            {
                manager_ = nullptr;
                manager = true;
                at->ended = true;
                at->desktops_unread = false;
                notify(*at);
            }
            else if (
                at->desktop
                && (at->role == OK_WINDOW_ROLE_SHELL || (at->role == OK_WINDOW_ROLE_PROGRAM && private_input(*at)))
            )
            {
                hang_up(*at, retired);
            }
        }
    }
    for (auto& desktop : desktops_)
    {
        if (desktop.method && desktop.method->opener_retired)
        {
            revoke_method(desktop, retired);
        }
        for (auto* grant : {&desktop.method_grant, &desktop.shell_grant})
        {
            if (grant->next_pid == pid || (grant->opener && grant->opener->opener_retired))
            {
                *grant = {};
            }
        }
    }
    return manager;
}

// Keep the open file, mappings and their charges until the last reference.
void Service::hang_up(Connection& connection, Retired& retired)
{
    auto& desktop = *connection.desktop;
    if (desktop.shell == &connection)
    {
        desktop.shell = nullptr;
    }
    desktops_changed();
    remove_all(connection, retired);
    // A pending copy still owns its record and opening PID charge.
    for (auto* at = connection.reservations; at; at = at->next)
    {
        desktop.index->slots[slot_of(at->number)] = nullptr;
        --desktop.windows;
    }
    detach_observer(connection);
    --desktop.connections;
    connection.desktop = nullptr;
    connection.ended = true;
    connection.field_unread = connection.list_unread = connection.clipboard_unread = false;
    connection.queue_count = 0;
    connection.queue_lost = false;
    connection.pass = {};
    watch_queue(connection);
    notify(connection);
    settle();
}

void Service::close(Connection& connection, Retired& retired)
{
    if (connection.desktop && connection.desktop->method == &connection)
    {
        revoke_method(*connection.desktop, retired);
    }
    remove_all(connection, retired);
    connection.queue_count = 0;
    watch_queue(connection);
    if (manager_ == &connection)
    {
        manager_ = nullptr;
    }
    if (compositor_ == &connection)
    {
        compositor_gone();
        if (cover_ != Cover::blanking)
        {
            complete_lock(false);
        }
    }
    settle();
    if (connection.desktop)
    {
        detach_observer(connection);
        if (connection.desktop->shell == &connection)
        {
            connection.desktop->shell = nullptr;
            desktops_changed();
        }
        --connection.desktop->connections;
    }
    auto** link = &connections_;
    while (*link != &connection)
    {
        link = &(*link)->next;
    }
    *link = connection.next;
    if (connection.wake)
    {
        for (link = &wakes_; *link != &connection;)
        {
            link = &(*link)->wake_next;
        }
        *link = connection.wake_next;
    }
    if (connection.account)
    {
        --connection.account->connections;
        for (auto& desktop : desktops_)
        {
            for (auto* grant : {&desktop.method_grant, &desktop.shell_grant})
            {
                if (grant->opener == &connection)
                {
                    *grant = {};
                }
            }
        }
        release_account(*connection.account, retired);
    }
}

void Service::release_account(Account& account, Retired& retired)
{
    if (account.connections || account.pages)
    {
        return;
    }
    auto** link = &accounts_;
    while (*link != &account)
    {
        link = &(*link)->next;
    }
    *link = account.next;
    account.next = retired.accounts;
    retired.accounts = &account;
}

Status Service::connect(Connection& connection, u32 uid, const ok_window_connect& request, bool seat)
{
    if (auto status = ended(connection); !status)
    {
        return status;
    }
    if (request.version != OK_WINDOW_UAPI_VERSION)
    {
        return Status::unsupported("window interface version");
    }
    if (!zero(request.reserved))
    {
        return Status::invalid_argument("connect record");
    }
    if (connection.role)
    {
        return Status::busy("the connection has a role");
    }
    if (connection.reserved_role
        && (request.role != connection.reserved_role || request.desktop != connection.reserved_desktop))
    {
        return Status::permission("open reserved for another role");
    }
    if (request.role != OK_WINDOW_ROLE_PROGRAM && connection.opener_retired)
    {
        return Status::permission("retired opener");
    }
    if (request.role == OK_WINDOW_ROLE_MANAGER)
    {
        if (request.desktop)
        {
            return Status::invalid_argument("a manager has no desktop");
        }
        if (uid)
        {
            return Status::permission("only root manages desktops");
        }
        if (manager_)
        {
            return Status::busy("the desktops have a manager");
        }
        manager_ = &connection;
        connection.role = request.role;
        if (readable(connection))
        {
            notify(connection); // A LOCKED the manager before it has not read; somebody may poll already.
        }
        return Status::success();
    }
    if (request.role == OK_WINDOW_ROLE_COMPOSITOR)
    {
        if (request.desktop)
        {
            return Status::invalid_argument("a compositor shows every desktop");
        }
        if (!seat)
        {
            return Status::permission("the caller does not hold the seat");
        }
        if (compositor_)
        {
            return Status::busy("the screen has a compositor");
        }
        compositor_ = &connection;
        connection.role = request.role;
        scene_changed();
        settle(); // The pointer rests on something, and nobody may move it.
        return Status::success();
    }
    if (request.role != OK_WINDOW_ROLE_PROGRAM && request.role != OK_WINDOW_ROLE_SHELL
        && request.role != OK_WINDOW_ROLE_INPUT_METHOD)
    {
        return Status::invalid_argument("window service role");
    }
    auto* desktop = find_desktop(request.desktop);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    if (desktop->uid != uid)
    {
        return Status::permission("another user's desktop");
    }
    if (request.role == OK_WINDOW_ROLE_PROGRAM
        && desktop->connections
               >= desktop_connection_capacity + (desktop->shell != nullptr) + (desktop->method != nullptr))
    {
        return Status::no_space("the desktop's connections");
    }
    if (request.role == OK_WINDOW_ROLE_SHELL)
    {
        if (desktop->shell)
        {
            return Status::busy("the desktop has a shell");
        }
        if (desktop->shell_grant.opener != &connection || connection.owner != uid)
        {
            return Status::permission("not the designated shell");
        }
        if (desktop->shell_generation == ~u64{0})
        {
            return Status::no_space("shell generations");
        }
        desktop->shell_grant = {};
        ++desktop->shell_generation;
        desktop->shell = &connection;
        desktops_changed();
    }
    if (request.role == OK_WINDOW_ROLE_INPUT_METHOD)
    {
        if (desktop->method)
        {
            return Status::busy("the desktop has an input method");
        }
        if (desktop->greeter || desktop->method_grant.opener != &connection || connection.owner != uid
            || connection.opener_retired)
        {
            return Status::permission("not the designated engine");
        }
        desktop->method_grant = {};
        desktop->method = &connection;
        desktops_changed();
    }
    connection.role = request.role;
    connection.desktop = desktop;
    ++desktop->connections;
    return Status::success();
}

Status Service::check_manager(const Connection& connection) const
{
    if (auto status = ended(connection); !status)
    {
        return status;
    }
    return manager_ == &connection ? Status::success() : Status::permission("not the manager");
}

Status Service::create_desktop(const Connection& manager, ok_window_desktop& request, WindowIndex& index)
{
    const auto status = reserve_desktop(manager, request);
    return status ? finish_desktop(manager, request.desktop, index, true) : status;
}

Status Service::reserve_desktop(const Connection& manager, ok_window_desktop& request)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    if (request.flags & ~OK_WINDOW_DESKTOP_GREETER)
    {
        return Status::invalid_argument("desktop flags");
    }
    const bool greeter = request.flags != 0;
    Desktop* slot{};
    u32 same = 0;
    for (auto& desktop : desktops_)
    {
        if (!desktop.number && !desktop.reserved)
        {
            slot = &desktop;
        }
        same += (desktop.number || desktop.reserved) && desktop.greeter == greeter;
    }
    // One slot is the greeter's, so its desktop always fits.
    if (same == (greeter ? 1 : OK_WINDOW_MAX_DESKTOPS - 1))
    {
        return greeter ? Status::busy("the greeter has a desktop") : Status::no_space("the desktops");
    }
    if (last_desktop_ == ~u32{0})
    {
        return Status::no_space("desktop numbers");
    }
    slot->reserved = request.desktop = ++last_desktop_;
    slot->uid = request.uid;
    slot->greeter = greeter;
    if (!space().fits)
    {
        *slot = {};
        return Status::no_space("desktop service pictures");
    }
    return Status::success();
}

Status Service::finish_desktop(const Connection& manager, u32 number, WindowIndex& index, bool copied)
{
    for (auto& desktop : desktops_)
    {
        if (number && desktop.reserved == number)
        {
            const auto status = check_manager(manager);
            if (!copied || !status)
            {
                desktop = {};
                return copied ? status : Status::fault("desktop answer");
            }
            desktop.reserved = 0;
            desktop.number = number;
            desktop.index = &index;
            desktop.work = {0, 0, screen_.width, screen_.height};
            desktops_changed();
            return Status::success();
        }
    }
    return Status::no_device("desktop reservation");
}

Status Service::end_desktop(const Connection& manager, uptr number, Retired& retired)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    auto* desktop = find_desktop(number);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    if (desktop->cover_wanted || desktop->retiring)
    {
        return Status::busy("lock still awaits display completion");
    }
    if (field_ && field_->connection->desktop == desktop)
    {
        end_field(false);
    }
    for (auto* connection = connections_; connection; connection = connection->next)
    {
        if (connection->desktop == desktop)
        {
            remove_all(*connection, retired);
            detach_observer(*connection);
            connection->desktop = nullptr;
            connection->ended = true;
            connection->ended_unread = true;
            connection->queue_count = 0;
            watch_queue(*connection);
            connection->list_unread = false;
            connection->field_unread = false;
            connection->queue_lost = false;
            connection->clipboard_unread = false;
            notify(*connection);
        }
    }
    if (shown_ == desktop->number)
    {
        show(nullptr);
    }
    if (desktop->clipboard)
    {
        drop_buffer(*desktop->clipboard, retired);
    }
    retired.index = desktop->index;
    *desktop = {};
    desktops_changed();
    return Status::success();
}

Status Service::show_desktop(const Connection& manager, uptr number)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    auto* desktop = find_desktop(number);
    if (number && !desktop)
    {
        return Status::no_device("no such desktop");
    }
    if (desktop && desktop->locked)
    {
        return Status::busy("the desktop is locked");
    }
    show(desktop);
    return Status::success();
}

Status Service::lock_desktop(const Connection& manager, uptr number, u64 nanoseconds)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    auto* desktop = find_desktop(number);
    Desktop* greeter{};
    for (auto& other : desktops_)
    {
        greeter = other.number && other.greeter ? &other : greeter;
    }
    if (!desktop || !greeter)
    {
        return Status::no_device("no such desktop, or no login screen");
    }
    if (desktop == greeter)
    {
        return Status::invalid_argument("the login screen locks the others");
    }
    ++cover_generation_;
    uncovered_ = exposed_;
    desktop->locked = true;
    desktops_changed();
    if (shown_ == desktop->number)
    {
        show(greeter);
    }
    if (!lock_waits())
    {
        cover_nanoseconds_ = nanoseconds > ~u64{0} - cover_nanoseconds ? ~u64{0} : nanoseconds + cover_nanoseconds;
    }
    // Even a desktop hidden before may be on the screen until the next frame.
    desktop->cover_wanted = true;
    desktop->retiring = retiring_;
    desktop->blanked = false;
    desktop->locked_unread = false;
    scene_.lock_eligible = false;
    if (compositor_)
    {
        scene_changed();
    }
    else if (exposed_ || cover_ == Cover::blanking)
    {
        cover_ = Cover::blanking;
    }
    else
    {
        complete_lock(false);
    }
    return Status::success();
}

Status Service::unlock_desktop(const Connection& manager, uptr number)
{
    if (auto status = check_manager(manager); !status)
    {
        return status;
    }
    auto* desktop = find_desktop(number);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    ++cover_generation_;
    desktop->locked = false;
    desktops_changed();
    desktop->cover_wanted = false;
    desktop->retiring = 0;
    desktop->locked_unread = false;
    return Status::success();
}

// ---- Windows -----------------------------------------------------------------

Status Service::create_window(Connection& connection, ok_window_create& request, Window& record)
{
    const auto status = reserve_window(connection, request, record);
    return status ? finish_window(connection, request, record, true) : status;
}

Status Service::reserve_window(Connection& connection, ok_window_create& request, Window& record)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const bool popup = request.kind == OK_WINDOW_KIND_POPUP;
    constexpr i32 far = OK_WINDOW_MAX_EDGE;
    const bool grabbed = request.flags & OK_WINDOW_CREATE_GRABBED;
    const bool passive = request.flags & OK_WINDOW_CREATE_PASSIVE;
    const bool layer = request.kind == OK_WINDOW_KIND_LAYER;
    const bool top = request.kind == OK_WINDOW_KIND_TOPLEVEL;
    const bool candidate = request.kind == OK_WINDOW_KIND_CANDIDATE;
    if (candidate != (connection.role == OK_WINDOW_ROLE_INPUT_METHOD))
    {
        return Status::permission("candidate rights");
    }
    if (candidate && (!field_ || field_->connection->desktop->method != &connection || request.field != generation_))
    {
        return Status::no_device("old field");
    }
    if (candidate && candidate_)
    {
        return Status::busy("the field has a candidate");
    }
    if (layer && connection.role != OK_WINDOW_ROLE_SHELL)
    {
        return Status::permission("not the shell");
    }
    if ((!popup && !top && !layer && !candidate)
        || (layer ? (request.width || request.height) : (!edge(request.width) || !edge(request.height)))
        || (request.flags
            & ~(top     ? OK_WINDOW_CREATE_UNDECORATED
                : popup ? OK_WINDOW_CREATE_GRABBED | OK_WINDOW_CREATE_PASSIVE
                        : 0U))
        || (passive && grabbed) || (grabbed != (request.serial != 0)) || (!candidate && request.field)
        || (!popup && (request.parent || request.x || request.y)) || request.x < -far || request.x > far
        || request.y < -far || request.y > far)
    {
        return Status::invalid_argument("window record");
    }
    auto& desktop = *connection.desktop;
    if (popup)
    {
        auto* parent = own_window(connection, request.parent);
        if (!parent || parent->dismissed)
        {
            return Status::no_device("no such parent");
        }
        const auto& root = root_of(*parent);
        if (grabbed
            && (!newest_press(connection, request.serial) || root.number != connection.press_root
                || (root.kind == OK_WINDOW_KIND_TOPLEVEL && &root != focused_)))
        {
            return Status::permission("not the opening press");
        }
        record.passive = passive;
        record.popup_x = request.x;
        record.popup_y = request.y;
        record.popup_width = request.width;
        record.popup_height = request.height;
    }
    Layer* available{};
    if (layer)
    {
        for (auto& place : desktop.layers)
        {
            if (!place.window)
            {
                available = &place;
                break;
            }
        }
        if (!available)
        {
            return Status::no_space("desktop layers");
        }
    }
    const auto shell = desktop.shell ? desktop.shell->window_count : 0;
    const auto method = desktop.method ? desktop.method->window_count : 0;
    const bool protected_window =
        (&connection == desktop.shell && shell < OK_WINDOW_MAX_LAYERS) || (&connection == desktop.method && !method);
    const auto ordinary =
        desktop.windows - (shell < OK_WINDOW_MAX_LAYERS ? shell : OK_WINDOW_MAX_LAYERS) - (method != 0);
    if (connection.window_count == OK_WINDOW_MAX_WINDOWS
        || (!protected_window && ordinary >= OK_WINDOW_MAX_PROGRAM_WINDOWS))
    {
        return Status::no_space("the windows");
    }
    if (connection.account)
    {
        if (!protected_window && connection.account->windows >= process_window_capacity)
        {
            return Status::no_space("the process's windows");
        }
        ++connection.account->windows;
    }
    do
    {
        ++last_window_;
    } while (!last_window_ || desktop.index->slots[slot_of(last_window_)] || find_window(last_window_));
    record.number = last_window_;
    record.kind = request.kind;
    record.undecorated = request.flags & OK_WINDOW_CREATE_UNDECORATED;
    record.born = desktop.input_serial;
    record.x = request.x;
    record.y = request.y;
    if (!popup)
    {
        // Each new one a little further from the corner.
        record.x = record.y = static_cast<i32>(32 * (1 + desktop.windows % 8));
    }
    // A slot without a connection reserves the number but cannot be used.
    desktop.index->slots[slot_of(record.number)] = &record;
    record.next = connection.reservations;
    connection.reservations = &record;
    ++connection.window_count;
    ++desktop.windows;
    request.window = record.number;
    return Status::success();
}

Status Service::finish_window(Connection& connection, const ok_window_create& request, Window& record, bool publish)
{
    auto** link = &connection.reservations;
    while (*link != &record)
    {
        link = &(*link)->next;
    }
    *link = record.next;
    auto* desktop = connection.desktop;
    Layer* available{};
    if (desktop)
    {
        --desktop->windows;
        desktop->index->slots[slot_of(record.number)] = nullptr;
        if (request.parent)
        {
            record.parent = own_window(connection, request.parent);
            publish &= record.parent && !record.parent->dismissed;
            if (publish && request.serial)
            {
                const auto& root = root_of(*record.parent);
                publish = newest_press(connection, request.serial) && root.number == connection.press_root
                          && (root.kind != OK_WINDOW_KIND_TOPLEVEL || &root == focused_);
            }
        }
        else if (record.kind == OK_WINDOW_KIND_CANDIDATE)
        {
            publish &= field_ && field_->connection->desktop->method == &connection && request.field == generation_
                       && !candidate_;
        }
        else if (record.kind == OK_WINDOW_KIND_LAYER)
        {
            for (auto& layer : desktop->layers)
            {
                if (!layer.window)
                {
                    available = &layer;
                    break;
                }
            }
            publish &= available != nullptr;
        }
    }
    if (!desktop || !publish)
    {
        --connection.window_count;
        if (connection.account)
        {
            --connection.account->windows;
        }
        return Status::no_device("window creation cancelled");
    }
    record.connection = &connection;
    record.next = connection.windows;
    connection.windows = &record;
    stack(*desktop, record);
    if (available)
    {
        available->window = &record;
    }
    else if (record.kind == OK_WINDOW_KIND_CANDIDATE)
    {
        candidate_ = &record;
        record.layer = OK_WINDOW_LAYER_OVERLAY;
        record.popup_width = request.width;
        record.popup_height = request.height;
        raise_root(record);
        place_candidate();
    }
    else if (record.parent)
    {
        resolve_popup(record, true);
    }
    else
    {
        if (record.kind == OK_WINDOW_KIND_TOPLEVEL)
        {
            raise_root(record);
        }
        configure(record, request.width, request.height);
    }
    index_window(record);
    return Status::success();
}

Status Service::destroy_window(Connection& connection, uptr number, Retired& retired)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    auto* window = own_window(connection, number);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    remove_window(*window, retired);
    settle();
    return Status::success();
}

Status Service::set_window(Connection& connection, const ok_window_set& request)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    auto* window = own_window(connection, request.window);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    constexpr u32 known = OK_WINDOW_SET_TITLE | OK_WINDOW_SET_APPLICATION | OK_WINDOW_SET_LIMITS | OK_WINDOW_SET_STATE
                          | OK_WINDOW_SET_CURSOR;
    if (!request.fields || (request.fields & ~known) || !zero(request.reserved)
        || ((request.fields & OK_WINDOW_SET_CURSOR) && request.cursor > OK_WINDOW_CURSOR_HIDDEN))
    {
        return Status::invalid_argument("window fields");
    }
    // All of it is checked before any of it is taken.
    const bool limits = request.fields & OK_WINDOW_SET_LIMITS;
    const auto fits = [](u32 minimum, u32 maximum)
    { return minimum <= OK_WINDOW_MAX_EDGE && maximum <= OK_WINDOW_MAX_EDGE && (!maximum || minimum <= maximum); };
    if (limits
        && (!fits(request.minimum_width, request.maximum_width)
            || !fits(request.minimum_height, request.maximum_height)))
    {
        return Status::invalid_argument("window limits");
    }
    const bool state = request.fields & OK_WINDOW_SET_STATE;
    if ((limits && window->kind != OK_WINDOW_KIND_TOPLEVEL)
        || (state
            && (window->kind != OK_WINDOW_KIND_TOPLEVEL
                || (request.state & ~(OK_WINDOW_STATE_MINIMIZED | OK_WINDOW_STATE_MAXIMIZED)))))
    {
        return Status::invalid_argument("window state");
    }
    if (((request.fields & OK_WINDOW_SET_TITLE) && !valid_text(request.title))
        || ((request.fields & OK_WINDOW_SET_APPLICATION) && !valid_text(request.application)))
    {
        return Status::invalid_argument("window text");
    }
    if (window->kind == OK_WINDOW_KIND_TOPLEVEL && window->content
        && (request.fields & (OK_WINDOW_SET_TITLE | OK_WINDOW_SET_APPLICATION)))
    {
        list_changed(*connection.desktop);
    }
    if (request.fields & OK_WINDOW_SET_TITLE)
    {
        take_text(request.title, window->title);
        window->title_serial = next_serial(window->title_serial);
    }
    if (request.fields & OK_WINDOW_SET_CURSOR)
    {
        window->cursor = static_cast<u8>(request.cursor);
    }
    if (connection.desktop->number == shown_ && visible(*window)
        && ((request.fields & OK_WINDOW_SET_TITLE)
            || ((request.fields & OK_WINDOW_SET_CURSOR) && cursor() != scene_.cursor)))
    {
        scene_changed();
    }
    if (request.fields & OK_WINDOW_SET_APPLICATION)
    {
        take_text(request.application, window->application);
    }
    if (limits)
    {
        window->minimum_width = request.minimum_width;
        window->minimum_height = request.minimum_height;
        window->maximum_width = request.maximum_width;
        window->maximum_height = request.maximum_height;
    }
    if (state && window->state != request.state)
    {
        auto& desktop = *connection.desktop;
        if ((window->state & OK_WINDOW_STATE_MINIMIZED) && !(request.state & OK_WINDOW_STATE_MINIMIZED) && desktop.focus
            && desktop.focus != window && desktop.focus->kind == OK_WINDOW_KIND_TOPLEVEL)
        {
            restack(desktop, *window, desktop.focus->below);
        }
        set_state(*window, request.state);
        settle();
    }
    else if (
        clamp(window->width, window->minimum_width, window->maximum_width) != window->width
        || clamp(window->height, window->minimum_height, window->maximum_height) != window->height
    )
    {
        configure(*window, window->width, window->height);
    }
    return Status::success();
}

// ---- Buffers -----------------------------------------------------------------

namespace
{
usize storage_pages(usize pages)
{
    return pages + buffer_tables(pages);
}

u32 picture_pixels(usize storage)
{
    // Each full group contains one table. A partial group needs one too.
    constexpr usize group = table_entries + 1;
    const usize pages = storage - storage / group - (storage % group != 0);
    constexpr usize pixels = buffer_page_size / 4;
    constexpr u32 largest = OK_WINDOW_MAX_EDGE * OK_WINDOW_MAX_EDGE;
    return pages >= largest / pixels ? largest : static_cast<u32>(pages * pixels);
}

usize smaller(usize a, usize b)
{
    return a < b ? a : b;
}

// The two pictures of a desktop's shell, or of its engine.
Buffer* const* pair_of(const Desktop& desktop, bool shell)
{
    return desktop.protected_pictures.data() + (shell ? 0 : 2);
}
} // namespace

// What ordinary programs leave to a shell: one output, which is a panel that can
// still be redrawn or one picture of the whole screen. Candidates need less. With
// at most an eighth of all, one desktop's shares cost its own programs nothing.
// The greeter's lock screen has the memory that ordinary desktops never get.
usize Service::service_share(const Desktop& desktop, bool shell) const
{
    if (!shell && desktop.greeter)
    {
        return 0;
    }
    const usize output = storage_pages((usize{screen_.width} * screen_.height + 1023) / 1024);
    const usize share = smaller(output, desktop.greeter ? limits_.reserve : limits_.total / 8);
    return shell ? share : share / 4;
}

// A retired service's pictures count until their last mapping goes.
usize Service::service_rest(const Desktop& desktop, bool shell) const
{
    usize rest = service_share(desktop, shell);
    for (usize i = 0; i < 2; ++i)
    {
        if (const auto* picture = pair_of(desktop, shell)[i])
        {
            rest -= smaller(rest, storage_pages(picture->pages));
        }
    }
    return rest;
}

// For one more picture out of the connection's share.
usize Service::service_room(const Connection& connection) const
{
    const auto& desktop = *connection.desktop;
    const bool shell = connection.role == OK_WINDOW_ROLE_SHELL;
    const auto* const pair = pair_of(desktop, shell);
    if (!connection.service_role() || (pair[0] && pair[1]))
    {
        return 0;
    }
    // The screen may have grown while programs held the memory.
    const usize room = smaller(service_rest(desktop, shell), limits_.total - pages_);
    return desktop.greeter ? room : smaller(room, limits_.total - limits_.reserve - ordinary_pages_);
}

Service::Space Service::space() const
{
    usize total = 0, ordinary = 0;
    for (const auto& desktop : desktops_)
    {
        if (desktop.number || desktop.reserved)
        {
            const usize rest = service_rest(desktop, true) + service_rest(desktop, false);
            total += rest;
            ordinary += desktop.greeter ? 0 : rest;
        }
    }
    if (total > limits_.total - pages_ || ordinary > limits_.total - limits_.reserve - ordinary_pages_)
    {
        return {};
    }
    return {limits_.total - pages_ - total, limits_.total - limits_.reserve - ordinary_pages_ - ordinary, true};
}

Status Service::get_budget(const Connection& connection, ok_window_budget& request) const
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const auto& desktop = *connection.desktop;
    const auto process = limits_.desktop / 2;
    const auto ordinary = limits_.total - limits_.reserve;
    const auto limit = smaller(process, desktop.greeter ? limits_.total : ordinary);
    const auto available = space();
    auto free = smaller(limits_.desktop - desktop.pages, available.total);
    if (!desktop.greeter)
    {
        free = smaller(free, available.ordinary);
    }
    free = smaller(free, process - (connection.account ? connection.account->pages : 0));
    request = {
        sizeof(request),
        picture_pixels(limit / 2),
        picture_pixels(smaller(free, limit / 2)),
        picture_pixels(free / 2),
        picture_pixels(service_room(connection))
    };
    return Status::success();
}

Status Service::reserve_buffer(Connection& connection, ok_window_buffer& request, Buffer& record)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    if (!edge(request.width) || !edge(request.height) || (request.flags & ~OK_WINDOW_BUFFER_SERVICE)
        || (request.format != OK_WINDOW_FORMAT_XRGB8888 && request.format != OK_WINDOW_FORMAT_ARGB8888))
    {
        return Status::invalid_argument("buffer record");
    }
    auto* window = own_window(connection, request.window);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    bool room = false;
    for (const auto* buffer : window->buffers)
    {
        room |= !buffer;
    }
    auto& desktop = *connection.desktop;
    const usize bytes = usize{request.width} * 4 * request.height;
    const usize pages = (bytes + buffer_page_size - 1) / buffer_page_size;
    ok_window_budget budget{};
    if (auto status = get_budget(connection, budget); !status)
    {
        return status;
    }
    record.service = request.flags;
    // Only shells have layers and only engines have candidates.
    if (record.service && window->kind != OK_WINDOW_KIND_LAYER && window->kind != OK_WINDOW_KIND_CANDIDATE)
    {
        return Status::permission("no protected picture");
    }
    const bool shell = connection.role == OK_WINDOW_ROLE_SHELL;
    const usize share = picture_pixels(service_share(desktop, shell));
    if (bytes / 4 > (record.service ? share : budget.max_pixels))
    {
        return Status::overflow("picture exceeds budget");
    }
    if (!room)
    {
        return Status::no_space("the window's buffers");
    }
    if (bytes / 4 > (record.service ? budget.service_pixels : budget.available_pixels))
    {
        return Status::no_space("the buffer memory");
    }
    if (auto status = charge(desktop, pages, record); !status)
    {
        return status;
    }
    if (record.service)
    {
        const usize first = shell ? 0 : 2;
        desktop.protected_pictures[first + (desktop.protected_pictures[first] != nullptr)] = &record;
    }
    else if (connection.account)
    {
        record.account = connection.account;
        record.account->pages += storage_pages(pages);
    }
    record.width = request.width;
    record.height = request.height;
    record.format = request.format;
    record.pitch = request.width * 4;
    return Status::success();
}

Status Service::charge(Desktop& desktop, usize pages, Buffer& record)
{
    const usize storage = storage_pages(pages);
    if (!record.service)
    {
        const auto available = space();
        if (desktop.pages + storage > limits_.desktop || storage > available.total
            || (!desktop.greeter && storage > available.ordinary))
        {
            return Status::no_space("the desktop's memory");
        }
        desktop.pages += storage;
    }
    record.pages = pages;
    record.desktop = desktop.number;
    record.greeter = desktop.greeter;
    if (!record.greeter)
    {
        ordinary_pages_ += storage;
    }
    pages_ += storage;
    return Status::success();
}

Status Service::attach_buffer(Connection& connection, ok_window_buffer& request, Buffer& record)
{
    // Another thread may have ended the window or filled it meanwhile.
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    auto* window = own_window(connection, request.window);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    for (auto& slot : window->buffers)
    {
        if (slot)
        {
            continue;
        }
        do
        {
            connection.last_buffer = connection.last_buffer % last_buffer_number + 1;
        } while (own_buffer(connection, connection.last_buffer).window);
        record.number = connection.last_buffer;
        if (!record.service && ordinary_pictures_ == last_buffer_number - service_pictures)
        {
            return Status::no_space("service picture numbers");
        }
        record.picture = next_picture();
        if (!record.picture)
        {
            return Status::no_space("picture numbers");
        }
        ordinary_pictures_ += !record.service;
        record.state = BufferState::pending;
        record.references = 2; // The window may disappear during copyout.
        slot = &record;
        request.buffer = record.number;
        request.pitch = record.pitch;
        request.length = u64{record.pages} * buffer_page_size;
        request.offset = u64{record.number} << buffer_offset_shift;
        return Status::success();
    }
    return Status::no_space("the window's buffers");
}

Status Service::finish_buffer(Connection& connection, Buffer& record, bool publish, Retired& retired)
{
    const auto owned = own_buffer(connection, record.number);
    if (!owned.slot || *owned.slot != &record)
    {
        drop_buffer(record, retired);
        return Status::no_device("the window closed during buffer creation");
    }
    if (publish)
    {
        record.state = BufferState::program;
    }
    else
    {
        *owned.slot = nullptr;
        drop_buffer(record, retired);
    }
    drop_buffer(record, retired);
    return Status::success();
}

void Service::refund_pages(Retired& retired)
{
    pages_ -= retired.pages;
    ordinary_pages_ -= retired.ordinary_pages;
    retired.pages = retired.ordinary_pages = 0;
}

Status Service::destroy_buffer(Connection& connection, uptr number, Retired& retired)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const auto owned = own_buffer(connection, number);
    if (!owned.window || (*owned.slot)->state == BufferState::pending)
    {
        return Status::no_device("no such buffer");
    }
    auto& buffer = **owned.slot;
    if (buffer.state != BufferState::program)
    {
        return Status::busy("the buffer is in use");
    }
    *owned.slot = nullptr;
    drop_buffer(buffer, retired);
    return Status::success();
}

Status Service::present(Connection& connection, const ok_window_present& request)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    auto* window = own_window(connection, request.window);
    Buffer* selected = nullptr;
    if (window && !window->dismissed)
    {
        for (auto* candidate : window->buffers)
        {
            if (candidate && candidate->number == request.buffer)
            {
                selected = candidate;
            }
        }
    }
    if (!selected || selected->state == BufferState::pending)
    {
        return Status::no_device("no such window or buffer");
    }
    if (window->kind == OK_WINDOW_KIND_LAYER && !window->serial)
    {
        return Status::invalid_argument("set the layer first");
    }
    auto& buffer = *selected;
    if (request.damage_count > OK_WINDOW_MAX_DAMAGE || !zero(request.reserved)
        || (request.serial && window->serial - request.serial >= (1U << 31)))
    {
        return Status::invalid_argument("present record");
    }
    for (u32 i = 0; i < request.damage_count; ++i)
    {
        const auto& area = request.damage[i];
        if (!area.width || !area.height || area.width > buffer.width || area.height > buffer.height
            || area.x > buffer.width - area.width || area.y > buffer.height - area.height)
        {
            return Status::invalid_argument("damage outside the buffer");
        }
    }
    if (buffer.state != BufferState::program)
    {
        return Status::busy("the buffer is in use");
    }
    if ((window->parent || window == candidate_) && (buffer.width > window->width || buffer.height > window->height))
    {
        return request.serial == window->serial ? Status::invalid_argument("picture exceeds popup")
                                                : Status::would_block("reconfigure popup");
    }
    const auto* const old = window->content;
    const bool changed = !old || old->width != buffer.width || old->height != buffer.height;
    if (old)
    {
        if (window->moving_edges & OK_WINDOW_EDGE_LEFT)
        {
            window->x += static_cast<i32>(old->width) - static_cast<i32>(buffer.width);
        }
        if (window->moving_edges & OK_WINDOW_EDGE_TOP)
        {
            window->y += static_cast<i32>(old->height) - static_cast<i32>(buffer.height);
        }
        give_back(*window, *window->content);
    }
    // The anchor belongs to the configure, even if the button is still down.
    if (request.serial == window->serial || (buffer.width == window->width && buffer.height == window->height))
    {
        window->moving_edges = 0;
    }
    buffer.state = BufferState::content;
    buffer.release_unread = false;
    window->content = &buffer;
    window->frame_wanted = true;
    if (!old && !window->parent && window != candidate_)
    {
        if (!(window->state & OK_WINDOW_STATE_MINIMIZED))
        {
            ready_changed(*connection.desktop, true);
        }
        if (window->kind == OK_WINDOW_KIND_LAYER)
        {
            update_work(*connection.desktop);
        }
        else
        {
            mark(connection.desktop->toplevels, window->number, true);
            list_changed(*connection.desktop);
            appear(*window);
        }
    }
    if (changed)
    {
        if (old && window->kind == OK_WINDOW_KIND_TOPLEVEL && !(window->state & OK_WINDOW_STATE_MAXIMIZED))
        {
            keep_reachable(*window);
        }
        index_group(*window);
        settle();
    }
    picture_changed(*window, request, changed);
    return Status::success();
}

Result<Buffer*> Service::map_buffer(Connection& connection, u64 offset, u64 length, bool write)
{
    const u64 number = offset >> buffer_offset_shift;
    Buffer* buffer{};
    if (&connection == compositor_)
    {
        // Only what the scene shows, so nothing of a desktop that was hidden since.
        for (auto* each = held_[number % held_.size()]; each; each = each->next)
        {
            if (each->picture == number && each->desktop == shown_)
            {
                buffer = each;
                break;
            }
        }
        if (buffer && write)
        {
            return Status::denied("the compositor only reads pictures");
        }
    }
    else if (auto status = usable(connection); !status)
    {
        return status;
    }
    else if (number <= last_buffer_number)
    {
        const auto owned = own_buffer(connection, static_cast<uptr>(number));
        buffer = owned.window ? *owned.slot : nullptr;
    }
    if (!buffer || buffer->state == BufferState::pending)
    {
        return Status::no_device("no such buffer");
    }
    if (offset != number << buffer_offset_shift || !length || length > u64{buffer->pages} * buffer_page_size)
    {
        return Status::invalid_argument("buffer range");
    }
    ++buffer->references;
    return buffer;
}

void Service::duplicate_mapping(Buffer& buffer)
{
    ++buffer.references;
}

void Service::unmap_buffer(Buffer& buffer, Retired& retired)
{
    drop_buffer(buffer, retired);
}

// ---- What the user asks ------------------------------------------------------

Status Service::resize(u32 number, u32 width, u32 height)
{
    auto* window = find_window(number);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    if (window->kind != OK_WINDOW_KIND_TOPLEVEL || !edge(width) || !edge(height))
    {
        return Status::invalid_argument("window size");
    }
    configure(*window, width, height);
    return Status::success();
}

Status Service::ask_close(u32 number)
{
    auto* window = find_window(number);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    if (window->parent)
    {
        return Status::invalid_argument("a popup is dismissed");
    }
    if (window->kind != OK_WINDOW_KIND_TOPLEVEL)
    {
        if (!window->close_unread)
        {
            window->dismissed_serial = 0;
            window->close_unread = true;
        }
    }
    else if (!window->close_unread)
    {
        // A later answer must not commit an earlier edit behind CLOSE.
        if (field_ == window && key_count_)
        {
            end_field(true);
        }
        window->close_unread = true;
        window->close_after = window->connection->queue_count;
        ++window->connection->closes;
    }
    notify(*window->connection);
    return Status::success();
}

Status Service::dismiss(u32 number)
{
    auto* popup = find_window(number);
    if (!popup)
    {
        return Status::no_device("no such window");
    }
    if (!popup->parent)
    {
        return Status::invalid_argument("not a popup");
    }
    dismiss_popup(*popup);
    settle();
    return Status::success();
}

void Service::dismiss_one(Window& popup, u32 serial)
{
    if (popup.connection->desktop->number == shown_ && visible(popup))
    {
        scene_changed();
    }
    unlink_popup(popup);
    popup.cancel_frame();
    popup.dismissed = true;
    popup.dismissed_serial = serial;
    popup.dismissed_unread = true;
    if (popup.content)
    {
        give_back(popup, *popup.content);
        popup.content = nullptr;
    }
    index_window(popup);
    notify(*popup.connection);
}

void Service::dismiss_popup(Window& popup)
{
    for (auto* at = &popup; at && at->parent; at = at->above)
    {
        if (!at->dismissed && within(*at, popup))
        {
            dismiss_one(*at);
        }
    }
}

// ---- The scene ---------------------------------------------------------------

Status Service::check_compositor(const Connection& connection) const
{
    if (auto status = ended(connection); !status)
    {
        return status;
    }
    return compositor_ == &connection && !connection.opener_retired ? Status::success()
                                                                    : Status::permission("not the compositor");
}

Status Service::take_scene(
    const Connection& compositor,
    ok_window_scene& request,
    const SceneWindows& windows,
    u64& generation
)
{
    if (auto status = check_compositor(compositor); !status)
    {
        return status;
    }
    if (!zero(request.reserved))
    {
        return Status::invalid_argument("scene record");
    }
    const auto* desktop = find_desktop(shown_);
    auto* const bottom = desktop ? desktop->bottom : nullptr;
    usize count = 0;
    for (const auto* window = bottom; window; window = window->above)
    {
        count += visible(*window);
    }
    if (count > request.capacity)
    {
        return Status::no_space("the scene's room");
    }
    for (usize i = 0; i * SceneWindows::per_page < count; ++i)
    {
        if (!windows.pages[i])
        {
            return Status::no_space("missing scene page");
        }
    }
    let_go(true);
    count = 0;
    for (auto* window = bottom; window; window = window->above)
    {
        if (!visible(*window))
        {
            continue;
        }
        auto& picture = *window->content;
        const auto area = content_area(*window);
        auto& entry = windows[count++];
        entry = {};
        entry.size = sizeof(entry);
        entry.window = window->number;
        entry.kind = window->kind;
        entry.state = window->state;
        entry.flags = scene_flags(*window);
        entry.x = area.x;
        entry.y = area.y;
        entry.width = picture.width;
        entry.height = picture.height;
        entry.format = picture.format;
        entry.pitch = picture.pitch;
        entry.picture = picture.picture;
        entry.title = window->title_serial;
        entry.length = u64{picture.pages} * buffer_page_size;
        entry.offset = u64{picture.picture} << buffer_offset_shift;
        entry.damage_count = window->damage_count;
        for (u32 i = 0; i < window->damage_count; ++i)
        {
            entry.damage[i] = window->damage[i];
        }
        window->damage_count = 0;
        window->frame_composed = window->frame_wanted;
        window->frame_wanted = false;
        picture.held = true;
        auto& bucket = held_[picture.picture % held_.size()];
        picture.next = bucket;
        bucket = &picture;
        window->scene_next = composing_;
        window->scene_link = &composing_;
        if (composing_)
        {
            composing_->scene_link = &window->scene_next;
        }
        composing_ = window;
    }
    scene_ = {next_serial(scene_.serial), ScenePhase::copying};
    // All displays must confirm the same snapshot.
    uncovered_ = exposed_;
    compositor_->scene_unread = false;
    generation = cover_generation_;
    request.serial = scene_.serial;
    request.desktop = shown_;
    request.count = static_cast<u32>(count);
    request.cursor = scene_.cursor = cursor();
    request.pointer_x = pointer_x_;
    request.pointer_y = pointer_y_;
    return Status::success();
}

void Service::finish_scene(const Connection& compositor, u32 serial, u64 generation, bool copied)
{
    if (compositor_ != &compositor || serial != scene_.serial || scene_.phase != ScenePhase::copying)
    {
        scene_changed();
        return;
    }
    if (!copied)
    {
        let_go(true);
        scene_changed();
        return;
    }
    scene_.phase = ScenePhase::delivered;
    if (generation != cover_generation_ || cover_ == Cover::blanking)
    {
        scene_changed();
        return;
    }
    cover_ = Cover::open;
    scene_.lock_eligible = true;
}

Status Service::frame_done(const Connection& compositor, const ok_window_frame& request)
{
    if (auto status = check_compositor(compositor); !status)
    {
        return status;
    }
    if (request.reserved || !request.serial || request.serial != scene_.serial)
    {
        return Status::invalid_argument("not the newest scene");
    }
    if (scene_.phase == ScenePhase::copying)
    {
        return Status::would_block("scene copy in progress");
    }
    if (scene_.lock_eligible && !uncovered_ && !covered() && !scene_.black)
    {
        complete_lock(false);
    }
    if (scene_.phase == ScenePhase::done)
    {
        return Status::success();
    }
    // A vblank for black still ends the scene, but cannot pace its windows.
    if (covered() || scene_.black)
    {
        let_go(true);
        scene_changed();
        return Status::success();
    }
    let_go(false, request.milliseconds);
    return Status::success();
}

Status Service::read_title(const Connection& compositor, ok_window_title& request)
{
    if (auto status = check_compositor(compositor); !status)
    {
        return status;
    }
    const auto* window = find_window(request.window);
    if (!window || window->connection->desktop->number != shown_)
    {
        return Status::no_device("no such window");
    }
    if (request.reserved)
    {
        return Status::invalid_argument("title record");
    }
    request.serial = window->title_serial;
    for (usize at = 0; at < OK_WINDOW_TEXT_CAPACITY; ++at)
    {
        request.title[at] = window->title.bytes[at];
    }
    return Status::success();
}

// A present can race LOCK between its first pixel and the driver's flush.
Result<bool> Service::begin_present(u32 display, u32 serial)
{
    if (covered())
    {
        scene_.black |= 1U << display;
        return false;
    }
    if (compositor_ ? (!serial || serial != scene_.serial || !scene_.lock_eligible) : serial != 0)
    {
        return Status::would_block("present needs the current scene");
    }
    exposed_ |= 1U << display;
    uncovered_ |= 1U << display;
    return true;
}

void Service::presented(u32 display, u32 serial)
{
    if (scene_.lock_eligible && serial == scene_.serial)
    {
        scene_.black &= ~(1U << display);
        uncovered_ &= ~(1U << display);
    }
}

u64 Service::cover(u64 nanoseconds)
{
    if (cover_ != Cover::blanking)
    {
        if (!lock_waits())
        {
            return 0;
        }
        if (compositor_ && nanoseconds < cover_nanoseconds_)
        {
            return 0;
        }
        cover_ = Cover::blanking;
    }
    return cover_generation_;
}

void Service::confirm_cover(u64 generation, bool performed)
{
    if (cover_ != Cover::blanking || generation != cover_generation_)
    {
        return;
    }
    ++cover_generation_; // A scene still being copied predates this blank.
    cover_ = Cover::covered;
    exposed_ = uncovered_ = 0;
    scene_.lock_eligible = false;
    // Even a greeter already awaiting vblank was erased.
    scene_changed();
    complete_lock(performed);
}

bool Service::lock_waits() const
{
    bool waits = false;
    for (const auto& desktop : desktops_)
    {
        waits |= desktop.cover_wanted;
    }
    return waits;
}

void Service::complete_lock(bool blanked)
{
    for (auto& desktop : desktops_)
    {
        if (desktop.cover_wanted)
        {
            desktop.cover_wanted = false;
            desktop.retiring = retiring_;
            desktop.blanked |= blanked;
            publish_lock(desktop);
        }
    }
}

void Service::publish_lock(Desktop& desktop)
{
    if (!desktop.cover_wanted && !desktop.retiring)
    {
        desktop.locked_unread = true;
        desktops_changed();
        if (manager_)
        {
            notify(*manager_);
        }
    }
}

void Service::scene_changed()
{
    if (compositor_ && !compositor_->scene_unread)
    {
        compositor_->scene_unread = true;
        notify(*compositor_);
    }
}

void Service::picture_changed(Window& window, const ok_window_present& request, bool size)
{
    if (size || !request.damage_count || window.damage_count + request.damage_count > OK_WINDOW_MAX_DAMAGE)
    {
        window.damage[0] = {0, 0, window.content->width, window.content->height};
        window.damage_count = 1;
    }
    else
    {
        for (u32 i = 0; i < request.damage_count; ++i)
        {
            window.damage[window.damage_count++] = request.damage[i];
        }
    }
    if (window.connection->desktop->number == shown_ && visible(window))
    {
        scene_changed();
    }
}

u32 Service::cursor() const
{
    const auto target = grab_.part == Part::none ? hit() : Hit{grab_.window, grab_.part, grab_.edges};
    if (target.part == Part::content)
    {
        return target.window->cursor;
    }
    if (target.part != Part::edge)
    {
        return OK_WINDOW_CURSOR_ARROW;
    }
    constexpr u32 across = OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    constexpr u32 along = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_BOTTOM;
    if (!(target.edges & across) || !(target.edges & along))
    {
        return target.edges & across ? OK_WINDOW_CURSOR_HORIZONTAL : OK_WINDOW_CURSOR_VERTICAL;
    }
    const bool same = !(target.edges & OK_WINDOW_EDGE_LEFT) == !(target.edges & OK_WINDOW_EDGE_TOP);
    return same ? OK_WINDOW_CURSOR_DIAGONAL : OK_WINDOW_CURSOR_ANTIDIAGONAL;
}

void Service::give_back(Window& window, Buffer& buffer)
{
    if (buffer.held)
    {
        buffer.state = BufferState::screen;
        return;
    }
    buffer.state = BufferState::program;
    buffer.release_unread = true;
    notify(*window.connection);
}

void Service::release_picture(Buffer& buffer)
{
    auto** link = &held_[buffer.picture % held_.size()];
    while (*link != &buffer)
    {
        link = &(*link)->next;
    }
    *link = buffer.next;
    buffer.next = nullptr;
    buffer.held = false;
}

void Service::let_go(bool superseded, u32 milliseconds)
{
    scene_.phase = ScenePhase::done;
    while (auto* window = composing_)
    {
        composing_ = window->scene_next;
        window->scene_link = nullptr;
        if (window->frame_composed)
        {
            window->frame_composed = false;
            if (superseded)
            {
                window->frame_wanted = true;
            }
            else
            {
                window->frame_unread = true;
                window->frame_time = milliseconds;
                notify(*window->connection);
            }
        }
        for (auto* buffer : window->buffers)
        {
            if (buffer && buffer->held)
            {
                release_picture(*buffer);
                if (buffer->state == BufferState::screen)
                {
                    give_back(*window, *buffer);
                }
            }
        }
    }
}

void Service::compositor_gone()
{
    end_field(false);
    drop_input();
    compositor_->scene_unread = false;
    compositor_ = nullptr;
    let_go(true);
    scene_.lock_eligible = false;
    cover_ = exposed_ || cover_ == Cover::blanking ? Cover::blanking : Cover::covered;
}

// Retired mappings still own their picture numbers.
u32 Service::next_picture()
{
    for (u32 tried = 0; tried < last_buffer_number; ++tried)
    {
        last_picture_ = last_picture_ % last_buffer_number + 1;
        auto& word = pictures_[last_picture_ / 64];
        const u64 bit = u64{1} << (last_picture_ % 64);
        if (!(word & bit))
        {
            word |= bit;
            return last_picture_;
        }
    }
    return 0;
}

// ---- The screen, the pointer and the keys ------------------------------------

Status Service::set_screen(const Connection& compositor, const ok_window_screen& request)
{
    if (auto status = check_compositor(compositor); !status)
    {
        return status;
    }
    constexpr u32 far = 256;
    if (!edge(request.width) || !edge(request.height) || request.reserved || request.title > far || request.button > far
        || request.border > far || request.grip > far || request.grip < request.border
        || request.title + 2 * request.border >= request.height || 2 * request.border >= request.width)
    {
        return Status::invalid_argument("screen record");
    }
    const bool resized = screen_.width != request.width || screen_.height != request.height;
    const bool first = !screen_.width;
    screen_ = request;
    scene_changed();
    if (first)
    {
        pointer_x_ = static_cast<i32>(request.width / 2);
        pointer_y_ = static_cast<i32>(request.height / 2);
    }
    pointer_x_ = bounded(pointer_x_, 0, request.width - 1);
    pointer_y_ = bounded(pointer_y_, 0, request.height - 1);
    for (auto& desktop : desktops_)
    {
        if (!desktop.number)
        {
            continue;
        }
        for (auto& layer : desktop.layers)
        {
            if (layer.window && layer.window->layer)
            {
                layout_layer(layer);
            }
        }
        update_work(desktop, resized);
        for (auto* window = desktop.bottom; window; window = window->above)
        {
            if (window->state & OK_WINDOW_STATE_MAXIMIZED)
            {
                fill_screen(*window);
            }
            else if (window->kind == OK_WINDOW_KIND_TOPLEVEL)
            {
                keep_reachable(*window);
            }
            else if (window->parent)
            {
                resolve_popup(*window);
            }
            index_window(*window);
        }
    }
    settle();
    return Status::success();
}

void Service::seat_lost(u32 pending, bool blanked)
{
    if (compositor_)
    {
        compositor_->ended = true;
        notify(*compositor_);
        compositor_gone();
        settle();
    }
    ++cover_generation_;
    cover_ = Cover::open;
    exposed_ = uncovered_ = 0;
    retiring_ = pending;
    complete_lock(blanked);
}

void Service::retirement_blanked(u32 displays)
{
    retiring_ &= ~displays;
    for (auto& desktop : desktops_)
    {
        if (desktop.retiring & displays)
        {
            desktop.retiring &= ~displays;
            desktop.blanked = true;
            publish_lock(desktop);
        }
    }
}

void Service::input_lost(u32 device, u32 milliseconds)
{
    if (device >= OK_INPUT_MAX_DEVICES)
    {
        return;
    }
    const u32 bit = 1U << device;
    now_ = milliseconds;
    for (auto& down : pressed_)
    {
        if (down.devices & bit)
        {
            down.devices &= ~bit;
            if (!down.devices)
            {
                release(down, milliseconds, true);
            }
        }
    }
    check_method();
    if (!button_down())
    {
        grab_ = {}; // Unplugging must not click a frame button.
    }
    else if (grab_.device == bit && grab_.part != Part::content)
    {
        // Nor may a button that another device still holds finish the action.
        grab_.part = Part::none;
        scene_changed();
    }
    settle();
}

// Every key and button is up again and the pointer over no window.
void Service::drop_input()
{
    for (auto& pressed : pressed_)
    {
        if (pressed.code)
        {
            release(pressed, now_, true);
        }
    }
    if (hover_)
    {
        tell_pointer(*hover_, false, now_);
        hover_ = nullptr;
    }
    grab_ = {};
}

void Service::key(u32 code, bool pressed, u32 milliseconds, u32 device)
{
    static_assert(OK_INPUT_MAX_DEVICES <= 32);
    if (device >= OK_INPUT_MAX_DEVICES || !compositor_ || !code || is_other_button(code))
    {
        return;
    }
    now_ = milliseconds;
    Pressed* found{};
    for (auto& entry : pressed_)
    {
        if (entry.code == code)
        {
            found = &entry;
        }
    }
    const u32 bit = 1U << device;
    if (pressed && !found)
    {
        press(code, milliseconds, bit);
    }
    else if (pressed)
    {
        found->devices |= bit;
    }
    else if (found)
    {
        found->devices &= ~bit;
        if (found->devices)
        {
            return;
        }
        release(*found, milliseconds);
        if (is_button(code) && !button_down())
        {
            release_frame();
            grab_ = {};
        }
    }
    check_method();
    settle();
}

void Service::press(u32 code, u32 milliseconds, u32 devices)
{
    Pressed* slot{};
    for (auto& entry : pressed_)
    {
        if (!entry.code)
        {
            slot = &entry;
            break;
        }
    }
    if (!slot)
    {
        return;
    }
    const bool first = !button_down();
    auto* desktop = find_desktop(shown_);
    if (!desktop)
    {
        return;
    }
    if (desktop->input_serial == ~u32{0})
    {
        // No permission or first-presentation privilege crosses a full turn.
        for (auto* at = connections_; at; at = at->next)
        {
            if (at->desktop == desktop)
            {
                at->last_serial = 0;
            }
        }
        for (auto* at : desktop->index->slots)
        {
            if (at)
            {
                at->born = 0;
            }
        }
    }
    bool held;
    do
    {
        desktop->input_serial = next_serial(desktop->input_serial);
        held = false;
        for (const auto& down : pressed_)
        {
            held |= down.code && down.desktop == shown_ && down.serial == desktop->input_serial;
        }
    } while (held);
    *slot = {code, devices, 0, shown_, desktop->input_serial};
    desktop->caps_lock ^= code == key_caps_lock;
    desktop->num_lock ^= code == key_num_lock;
    if (is_button(code))
    {
        press_button(*slot, first, milliseconds);
    }
    else if (focused_)
    {
        // The next key may already belong to a password entry.
        if (code == key_tab || field_pending_)
        {
            end_field(true);
        }
        slot->window = focused_->number;
        QueuedEvent event{};
        event.type = OK_WINDOW_EVENT_KEY;
        event.code = static_cast<u16>(code);
        event.on = true;
        event.serial = slot->serial;
        event.milliseconds = milliseconds;
        event.window = focused_->number;
        event.modifiers = modifiers(*desktop);
        if (!intercept(*slot, event))
        {
            deliver_key(*focused_, event);
        }
    }
}

void Service::press_button(Pressed& pressed, bool first, u32 milliseconds)
{
    if (first)
    {
        grab_ = {};
        auto* desktop = find_desktop(shown_);
        const auto target = hit();
        if (desktop)
        {
            if (focused_ && (!candidate_ || target.window != candidate_) && focused_->layer == OK_WINDOW_LAYER_OVERLAY
                && (!target.window || &root_of(*target.window) != focused_))
            {
                if (!focused_->close_unread)
                {
                    focused_->dismissed_serial = pressed.serial;
                    focused_->close_unread = true;
                }
                notify(*focused_->connection);
            }
            dismiss_others(*desktop, target.part == Part::content ? target.window : nullptr, pressed.serial);
        }
        if (!target.window)
        {
            return;
        }
        auto& toplevel = root_of(*target.window);
        pressed.window = target.window->number;
        activate(toplevel);
        settle(); // The focus is told before the press.
        if (pressed.window != target.window->number || target.window->connection->queue_lost)
        {
            pressed.window = pressed.desktop = 0; // Its release is not told either.
            return;
        }
        // Even a frame press without a drag owns the whole sequence.
        grab_.window = target.window;
        grab_.device = pressed.devices;
        if (target.part == Part::content)
        {
            grab_.part = Part::content;
        }
        else if (pressed.code == OK_INPUT_BTN_LEFT)
        {
            const bool twice = target.part == Part::title && title_window_ == &toplevel
                               && milliseconds - title_time_ <= double_click_milliseconds;
            title_window_ = target.part == Part::title && !twice ? &toplevel : nullptr;
            title_time_ = milliseconds;
            if (twice)
            {
                set_state(toplevel, toplevel.state ^ OK_WINDOW_STATE_MAXIMIZED);
            }
            else
            {
                begin_drag(toplevel, target.part, target.edges);
            }
        }
    }
    if (grab_.window)
    {
        pressed.window = grab_.window->number;
    }
    if (grab_.part != Part::content)
    {
        pressed.frame = true;
        return;
    }
    const auto area = content_area(*grab_.window);
    QueuedEvent event{};
    event.type = OK_WINDOW_EVENT_BUTTON;
    event.code = static_cast<u16>(pressed.code);
    event.on = true;
    event.serial = pressed.serial;
    event.milliseconds = milliseconds;
    event.x = pointer_x_ - area.x;
    event.y = pointer_y_ - area.y;
    grab_.window->connection->last_serial = pressed.serial;
    grab_.window->connection->press_root = root_of(*grab_.window).number;
    send(*grab_.window, event);
}

void Service::release(Pressed& pressed, u32 milliseconds, bool cancelled)
{
    auto was = pressed;
    pressed = {};
    auto* window = was.window && !was.frame ? find_window(was.window) : nullptr;
    if (!window)
    {
        return;
    }
    QueuedEvent event{};
    event.type = is_button(was.code) ? OK_WINDOW_EVENT_BUTTON : OK_WINDOW_EVENT_KEY;
    event.code = static_cast<u16>(was.code);
    event.serial = was.serial;
    event.milliseconds = milliseconds;
    // A desktop switch has ended the pointer's sequence before.
    event.cancelled = cancelled || (is_button(was.code) && !was.desktop);
    if (!is_button(was.code))
    {
        event.window = window->number;
        event.modifiers = modifiers(*window->connection->desktop);
        if (!intercept(was, event) && was.route != Route::consumed)
        {
            deliver_key(*window, event);
        }
        return;
    }
    if (is_button(was.code) && window->connection->desktop->number == shown_)
    {
        const auto area = content_area(*window);
        event.x = pointer_x_ - area.x;
        event.y = pointer_y_ - area.y;
    }
    else if (is_button(was.code))
    {
        event.x = window->pointer_x; // Where it was when the desktop was hidden.
        event.y = window->pointer_y;
    }
    send(*window, event);
}

// The last button went up: a frame button counts when it is still under the pointer.
void Service::release_frame()
{
    const auto target = hit();
    if (!grab_.window || target.window != grab_.window || target.part != grab_.part)
    {
        return;
    }
    auto& window = *grab_.window;
    switch (grab_.part)
    {
        case Part::minimize:
            set_state(window, window.state | OK_WINDOW_STATE_MINIMIZED);
            break;
        case Part::maximize:
            set_state(window, window.state ^ OK_WINDOW_STATE_MAXIMIZED);
            break;
        case Part::close:
            static_cast<void>(ask_close(window.number));
            break;
        default:
            break;
    }
}

void Service::move_pointer(i32 right, i32 down, u32 milliseconds)
{
    if (!compositor_ || !screen_.width)
    {
        return;
    }
    pointer_x_ = bounded(i64{pointer_x_} + right, 0, i64{screen_.width} - 1);
    pointer_y_ = bounded(i64{pointer_y_} + down, 0, i64{screen_.height} - 1);
    pointer_moved(milliseconds);
}

void Service::place_pointer(u32 x, u32 y, u32 milliseconds)
{
    if (!compositor_ || !screen_.width)
    {
        return;
    }
    constexpr u32 range = 65535;
    const auto pixel = [](u32 value, u32 extent)
    { return static_cast<i32>(((value < range ? value : range) * (extent - 1) + range / 2) / range); };
    pointer_x_ = pixel(x, screen_.width);
    pointer_y_ = pixel(y, screen_.height);
    pointer_moved(milliseconds);
}

void Service::pointer_moved(u32 milliseconds)
{
    now_ = milliseconds;
    scene_changed();
    if (grab_.part == Part::title || grab_.part == Part::edge)
    {
        drag();
    }
    settle();
}

void Service::wheel(i32 up, i32 right, u32 milliseconds)
{
    auto* window = grab_.part == Part::content ? grab_.window : hover_;
    if (!compositor_ || !window || (!up && !right))
    {
        return;
    }
    if (focused_ && focused_->connection == window->connection)
    {
        end_field(true);
    }
    if (window == candidate_)
    {
        QueuedEvent event{};
        event.window = window->number;
        event.type = OK_WINDOW_EVENT_WHEEL;
        event.milliseconds = milliseconds;
        event.modifiers = modifiers(*window->connection->desktop);
        event.x = up;
        event.y = right;
        // Wheels have no serial. Both offsets fit signed 16 bits on this output.
        event.serial = static_cast<u16>(pointer_x_ - window->shown_x)
                       | (static_cast<u32>(static_cast<u16>(pointer_y_ - window->shown_y)) << 16);
        candidate_action(event);
        return;
    }
    constexpr i32 far = 1 << 20;
    window->wheel_up = bounded(i64{window->wheel_up} + up, -far, far);
    window->wheel_right = bounded(i64{window->wheel_right} + right, -far, far);
    const u32 slot = slot_of(window->number);
    window->connection->wheel_updated[slot / 32] |= 1U << (slot % 32);
    window->wheel_modifiers = modifiers(*window->connection->desktop);
    const auto area = content_area(*window);
    window->wheel_x = pointer_x_ - area.x;
    window->wheel_y = pointer_y_ - area.y;
    window->wheel_time = milliseconds;
    notify(*window->connection);
}

void Service::tell_pointer(Window& window, bool inside, u32 milliseconds)
{
    const auto area = content_area(window);
    window.pointer_x = pointer_x_ - area.x;
    window.pointer_y = pointer_y_ - area.y;
    window.pointer_inside = inside;
    window.pointer_time = milliseconds;
    const u32 slot = slot_of(window.number);
    window.connection->pointer_updated[slot / 32] |= 1U << (slot % 32);
    window.pointer_modifiers = modifiers(*window.connection->desktop);
    window.pointer_unread = true;
    notify(*window.connection);
}

u8 Service::modifiers(const Desktop& desktop) const
{
    u32 mask =
        (desktop.caps_lock ? OK_WINDOW_MODIFIER_CAPS_LOCK : 0U) | (desktop.num_lock ? OK_WINDOW_MODIFIER_NUM_LOCK : 0U);
    for (const auto& pressed : pressed_)
    {
        if (pressed.desktop == desktop.number)
        {
            mask |= modifier_of(pressed.code);
        }
    }
    return static_cast<u8>(mask);
}

bool Service::button_down() const
{
    for (const auto& pressed : pressed_)
    {
        if (pressed.desktop == shown_ && is_button(pressed.code))
        {
            return true;
        }
    }
    return false;
}

void Service::queue(Connection& connection, const QueuedEvent& event)
{
    if (connection.queue_lost || connection.queue_count == OK_WINDOW_MAX_QUEUED)
    {
        connection.queue_lost = true;
        if (title_window_ && title_window_->connection == &connection)
        {
            title_window_ = nullptr;
        }
        connection.last_serial = 0;
        // Keep the physical codes so repeats cannot start new presses.
        for (auto& down : pressed_)
        {
            if (down.window && own_window(connection, down.window))
            {
                down.window = down.desktop = 0;
            }
        }
        if (grab_.window && grab_.window->connection == &connection)
        {
            grab_ = {};
            scene_changed();
        }
        connection.recovery_modifiers =
            modifiers(*connection.desktop) & (OK_WINDOW_MODIFIER_CAPS_LOCK | OK_WINDOW_MODIFIER_NUM_LOCK);
        connection.pointer_updated = {};
        connection.wheel_updated = {};
        return;
    }
    auto& slot = connection.queue[(connection.queue_head + connection.queue_count++) % OK_WINDOW_MAX_QUEUED];
    slot = event;
    slot.queued_ms = static_cast<u32>(milliseconds_);
    if (connection.queue_count == 1)
    {
        watch_queue(connection);
    }
}

void Service::send(Window& window, const QueuedEvent& event)
{
    if (event.type == OK_WINDOW_EVENT_BUTTON && focused_ && focused_->connection == window.connection)
    {
        end_field(true);
    }
    auto sent = event;
    sent.window = window.number;
    sent.modifiers = modifiers(*window.connection->desktop);
    if (&window == candidate_ && sent.type == OK_WINDOW_EVENT_BUTTON)
    {
        candidate_action(sent);
        return;
    }
    queue(*window.connection, sent);
    notify(*window.connection);
}

// ---- Places ------------------------------------------------------------------

bool Service::visible(const Window& window)
{
    return window.shown;
}

Service::Area Service::content_area(const Window& window)
{
    return {
        window.shown_x,
        window.shown_y,
        window.content ? window.content->width : window.width,
        window.content ? window.content->height : window.height
    };
}

Service::Hit Service::hit() const
{
    const auto* desktop = this->desktop(shown_);
    if (!desktop || !screen_.width)
    {
        return {};
    }
    const i64 x = pointer_x_;
    const i64 y = pointer_y_;
    if (auto* window = desktop->index->highest(pointer_x_, pointer_y_, false))
    {
        const auto area = content_area(*window);
        const i64 left = area.x;
        const i64 right = left + area.width;
        const i64 top = area.y;
        const i64 bottom = top + area.height;
        if (x >= left && x < right && y >= top && y < bottom)
        {
            return {window, Part::content};
        }
        if (!window->framed())
        {
            return {};
        }
        const i64 title = top - screen_.title;
        if (x >= left && x < right && y >= title && y < top)
        {
            const i64 from_right = right - 1 - x;
            const i64 button = screen_.button;
            const auto fits = [&](i64 width) { return area.width >= width && from_right < width; };
            const auto part = fits(button)       ? Part::close
                              : fits(2 * button) ? Part::maximize
                              : fits(3 * button) ? Part::minimize
                                                 : Part::title;
            return {window, part};
        }
        const i64 grip = window->state & OK_WINDOW_STATE_MAXIMIZED ? screen_.border : screen_.grip;
        if (x < left - grip || x >= right + grip || y < title - grip || y >= bottom + grip)
        {
            return {};
        }
        if (window->state & OK_WINDOW_STATE_MAXIMIZED)
        {
            return {window, Part::none};
        }
        // Near a corner the edge beside it moves too.
        constexpr i64 corner = 16;
        const bool side = x < left || x >= right;
        const bool end = y < title || y >= bottom;
        const u32 edges = (x < left || (end && x < left + corner) ? OK_WINDOW_EDGE_LEFT : 0U)
                          | (x >= right || (end && x >= right - corner) ? OK_WINDOW_EDGE_RIGHT : 0U)
                          | (y < title || (side && y < title + corner) ? OK_WINDOW_EDGE_TOP : 0U)
                          | (y >= bottom || (side && y >= bottom - corner) ? OK_WINDOW_EDGE_BOTTOM : 0U);
        constexpr u32 across = OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
        constexpr u32 along = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_BOTTOM;
        // A window smaller than its corners: only the edges themselves.
        const u32 exact = (x < left     ? OK_WINDOW_EDGE_LEFT
                           : x >= right ? OK_WINDOW_EDGE_RIGHT
                                        : 0U)
                          | (y < title     ? OK_WINDOW_EDGE_TOP
                             : y >= bottom ? OK_WINDOW_EDGE_BOTTOM
                                           : 0U);
        const bool both = (edges & across) == across || (edges & along) == along;
        return {window, Part::edge, both ? exact : edges};
    }
    return {};
}

void Service::begin_drag(Window& window, Part part, u32 edges)
{
    grab_ = {
        &window,
        part,
        edges,
        pointer_x_,
        pointer_y_,
        window.x,
        window.y,
        window.content ? window.content->width : window.width,
        window.content ? window.content->height : window.height,
        grab_.device,
        grab_.window->number
    };
}

void Service::drag()
{
    auto& window = *grab_.window;
    if (window.state & OK_WINDOW_STATE_MAXIMIZED)
    {
        return;
    }
    const i64 right = i64{pointer_x_} - grab_.x;
    const i64 down = i64{pointer_y_} - grab_.y;
    if (grab_.part == Part::title)
    {
        window.x = bounded(grab_.window_x + right, -i64{OK_WINDOW_MAX_EDGE}, OK_WINDOW_MAX_EDGE);
        window.y = bounded(grab_.window_y + down, -i64{OK_WINDOW_MAX_EDGE}, OK_WINDOW_MAX_EDGE);
        keep_reachable(window);
        index_group(window);
        if (right || down)
        {
            title_window_ = nullptr; // Not the first half of a double click.
        }
        return;
    }
    const auto length = [](i64 start, i64 change, bool before, bool after)
    { return static_cast<u32>(bounded(start + (after ? change : 0) - (before ? change : 0), 1, OK_WINDOW_MAX_EDGE)); };
    const u32 width = length(grab_.width, right, grab_.edges & OK_WINDOW_EDGE_LEFT, grab_.edges & OK_WINDOW_EDGE_RIGHT);
    const u32 height =
        length(grab_.height, down, grab_.edges & OK_WINDOW_EDGE_TOP, grab_.edges & OK_WINDOW_EDGE_BOTTOM);
    if (clamp(width, window.minimum_width, window.maximum_width) != window.width
        || clamp(height, window.minimum_height, window.maximum_height) != window.height)
    {
        configure(window, width, height);
        window.moving_edges = static_cast<u8>(grab_.edges & (OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_TOP));
    }
}

// Its title bar can always be taken hold of again.
void Service::keep_reachable(Window& window) const
{
    if (!screen_.width)
    {
        return;
    }
    constexpr i64 part = 48;
    const i64 width = window.content ? window.content->width : window.width;
    const i64 buttons = window.framed() ? 3 * screen_.button : 0;
    const i64 left = width > part + buttons ? part + buttons - width : 0;
    const i64 top = window.framed() ? i64{screen_.title} + screen_.border : 0;
    const i64 last = i64{screen_.width} - (part < screen_.width ? part : screen_.width);
    window.x = bounded(window.x, left < last ? left : last, last);
    window.y = bounded(window.y, top, i64{screen_.height} - 1);
}

void Service::fill_screen(Window& window)
{
    const auto& work = window.connection->desktop->work;
    const auto border = window.framed() ? screen_.border : 0;
    const auto title = window.framed() ? screen_.title : 0;
    window.x = static_cast<i32>(work.x + border);
    window.y = static_cast<i32>(work.y + border + title);
    configure(window, work.width - 2 * border, work.height - 2 * border - title);
}

// ---- Focus and order ---------------------------------------------------------

Status Service::act(Connection& connection, const ok_window_action& request)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    auto* window = own_window(connection, request.window);
    if (!window)
    {
        return Status::no_device("no such window");
    }
    const bool resizing = request.action == OK_WINDOW_ACTION_RESIZE;
    constexpr u32 across = OK_WINDOW_EDGE_LEFT | OK_WINDOW_EDGE_RIGHT;
    constexpr u32 along = OK_WINDOW_EDGE_TOP | OK_WINDOW_EDGE_BOTTOM;
    if (!request.action || request.action > OK_WINDOW_ACTION_RESIZE || !zero(request.reserved)
        || window->kind != OK_WINDOW_KIND_TOPLEVEL || (request.edges & ~(across | along))
        || (request.edges & across) == across || (request.edges & along) == along || resizing != (request.edges != 0))
    {
        return Status::invalid_argument("window action");
    }
    if (!newest_press(connection, request.serial))
    {
        return Status::permission("not the user's newest press");
    }
    if (request.action == OK_WINDOW_ACTION_ACTIVATE)
    {
        activate(*window);
        settle();
        return Status::success();
    }
    if (grab_.part != Part::content || &root_of(*grab_.window) != window || (window->state & OK_WINDOW_STATE_MAXIMIZED))
    {
        return Status::busy("the pointer does not hold the window");
    }
    begin_drag(*window, resizing ? Part::edge : Part::title, request.edges);
    scene_changed();
    return Status::success();
}

bool Service::newest_press(const Connection& connection, u32 serial) const
{
    return serial && connection.role != OK_WINDOW_ROLE_INPUT_METHOD && connection.desktop->number == shown_
           && serial == connection.desktop->input_serial && serial == connection.last_serial;
}

Status Service::reserve_clipboard(const Connection& connection, const ok_window_clipboard& request, Buffer& record)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    if (!request.length || request.length > OK_WINDOW_MAX_CLIPBOARD)
    {
        return Status::invalid_argument("clipboard size");
    }
    if (!newest_press(connection, request.serial))
    {
        return Status::permission("not the user's newest press");
    }
    return charge(*connection.desktop, (request.length + buffer_page_size - 1) / buffer_page_size, record);
}

Status Service::prepare_clipboard(
    const Connection& connection,
    ok_window_clipboard& request,
    const Buffer* record
) const
{
    // Checked again: the user may have pressed something while it was copied.
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    if (!zero(request.reserved) || request.item || !request.length != !record || !valid_type(request.type))
    {
        return Status::invalid_argument("clipboard record");
    }
    if (!newest_press(connection, request.serial))
    {
        return Status::permission("not the user's newest press");
    }
    const u32 current = connection.desktop->clipboard_item;
    request.item = next_serial(current);
    return Status::success();
}

Status Service::set_clipboard(
    Connection& connection,
    ok_window_clipboard& request,
    Buffer* record,
    Retired& retired,
    u32 expected
)
{
    if (auto status = prepare_clipboard(connection, request, record); !status)
    {
        return status;
    }
    if (expected && expected != request.item)
    {
        return Status::busy("the clipboard changed");
    }
    auto& desktop = *connection.desktop;
    if (desktop.clipboard)
    {
        drop_buffer(*desktop.clipboard, retired);
    }
    if (desktop.clipboard_item == ~u32{0})
    {
        for (auto* at = connections_; at; at = at->next)
        {
            if (at->desktop == &desktop)
            {
                at->clipboard_item = 0;
            }
        }
    }
    desktop.clipboard = record;
    desktop.clipboard_length = request.length;
    desktop.clipboard_item = request.item;
    desktop.clipboard_type = {};
    for (usize at = 0; request.type[at]; ++at)
    {
        desktop.clipboard_type[at] = request.type[at];
    }
    if (record)
    {
        record->references = 1;
    }
    connection.clipboard_item = desktop.clipboard_item;
    connection.clipboard_unread = false;
    offer_clipboard();
    return Status::success();
}

Result<Buffer*> Service::read_clipboard(Connection& connection, ok_window_clipboard& request)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    if (request.serial || !zero(request.reserved))
    {
        return Status::invalid_argument("clipboard record");
    }
    if (!focused_ || focused_->connection != &connection)
    {
        return Status::permission("only the program with the focus reads the clipboard");
    }
    const auto& desktop = *connection.desktop;
    request.item = desktop.clipboard_item;
    request.length = desktop.clipboard_length;
    for (usize at = 0; at < OK_WINDOW_TYPE_CAPACITY; ++at)
    {
        request.type[at] = desktop.clipboard_type[at];
    }
    if (desktop.clipboard)
    {
        ++desktop.clipboard->references;
    }
    return desktop.clipboard;
}

void Service::obtained_clipboard(Connection& connection, u32 item)
{
    if (connection.desktop && connection.desktop->clipboard_item == item)
    {
        connection.clipboard_item = item;
        connection.clipboard_unread = false;
    }
}

void Service::offer_clipboard()
{
    if (!focused_)
    {
        return;
    }
    auto& connection = *focused_->connection;
    if (connection.clipboard_item != connection.desktop->clipboard_item)
    {
        connection.clipboard_unread = true;
        notify(connection);
    }
}

// Insert below the first higher layer without searching through applications.
void Service::raise_root(Window& window)
{
    auto& desktop = *window.connection->desktop;

    Window* next{};
    if (candidate_ && candidate_ != &window && candidate_->connection->desktop == &desktop
        && window.layer < OK_WINDOW_LAYER_LOCK)
    {
        next = candidate_;
    }
    for (const auto& entry : desktop.layers)
    {
        auto* other = entry.window;
        if (other && other->layer > window.layer && other->layer >= OK_WINDOW_LAYER_PANEL
            && (!next || desktop.index->rank(*other) < desktop.index->rank(*next)))
        {
            next = other;
        }
    }
    Window* below = next ? next->below : desktop.top;
    if (window.layer == OK_WINDOW_LAYER_BACKGROUND)
    {
        below = nullptr;
        for (const auto& entry : desktop.layers)
        {
            auto* other = entry.window;
            if (other && other != &window && other->layer == OK_WINDOW_LAYER_BACKGROUND
                && (!below || desktop.index->rank(*other) > desktop.index->rank(*below)))
            {
                below = &group_end(*other);
            }
        }
    }
    if (below != &group_end(window) && window.below != below && desktop.number == shown_ && window.shown)
    {
        scene_changed();
    }
    restack(desktop, window, below);
}

void Service::activate(Window& toplevel)
{
    auto& desktop = *toplevel.connection->desktop;
    if (toplevel.state & OK_WINDOW_STATE_MINIMIZED)
    {
        set_state(toplevel, toplevel.state & ~OK_WINDOW_STATE_MINIMIZED);
    }
    if (toplevel.kind == OK_WINDOW_KIND_TOPLEVEL)
    {
        raise_root(toplevel);
    }
    else if (toplevel.keyboard != OK_WINDOW_KEYBOARD_ON_DEMAND)
    {
        return;
    }
    desktop.focus = &toplevel;
}

// A window's first picture. It takes the focus unless the user has turned to
// something else since the program asked for it; then it comes right behind.
void Service::appear(Window& toplevel)
{
    auto& desktop = *toplevel.connection->desktop;
    if (!(toplevel.state & OK_WINDOW_STATE_MAXIMIZED))
    {
        keep_reachable(toplevel);
    }
    if (toplevel.state & OK_WINDOW_STATE_MINIMIZED)
    {
        return;
    }
    if (!desktop.focus || toplevel.born == desktop.input_serial)
    {
        activate(toplevel);
    }
    else if (desktop.focus != &toplevel && desktop.focus->kind == OK_WINDOW_KIND_TOPLEVEL)
    {
        restack(desktop, toplevel, desktop.focus->below);
    }
}

void Service::set_state(Window& toplevel, u32 state)
{
    if (toplevel.connection->desktop->number == shown_ && toplevel.content
        && !((toplevel.state & state) & OK_WINDOW_STATE_MINIMIZED))
    {
        scene_changed();
    }
    const u32 changed = toplevel.state ^ state;
    toplevel.state = state;
    if (toplevel.content)
    {
        list_changed(*toplevel.connection->desktop);
    }
    if ((changed & OK_WINDOW_STATE_MINIMIZED) && toplevel.content)
    {
        ready_changed(*toplevel.connection->desktop, !(state & OK_WINDOW_STATE_MINIMIZED));
    }
    if (!(changed & OK_WINDOW_STATE_MAXIMIZED))
    {
        configure(toplevel, toplevel.width, toplevel.height);
        index_group(toplevel);
        return;
    }
    mark(toplevel.connection->desktop->maximized, toplevel.number, state & OK_WINDOW_STATE_MAXIMIZED);
    toplevel.moving_edges = 0;
    if (state & OK_WINDOW_STATE_MAXIMIZED)
    {
        toplevel.normal_x = toplevel.x;
        toplevel.normal_y = toplevel.y;
        toplevel.normal_width = toplevel.width;
        toplevel.normal_height = toplevel.height;
        if (screen_.width)
        {
            fill_screen(toplevel);
        }
        else
        {
            configure(toplevel, toplevel.width, toplevel.height); // SET_SCREEN brings the size.
        }
        index_group(toplevel);
        return;
    }
    toplevel.x = toplevel.normal_x;
    toplevel.y = toplevel.normal_y;
    keep_reachable(toplevel);
    configure(toplevel, toplevel.normal_width, toplevel.normal_height);
    index_group(toplevel);
}

// A press outside a menu closes it: every popup that `kept` is not part of.
void Service::dismiss_others(Desktop& desktop, const Window* kept, u32 serial)
{
    if (!desktop.popups)
    {
        return;
    }
    WindowMask survive{};
    for (; kept && kept->parent; kept = kept->parent)
    {
        mark(survive, kept->number, true);
    }
    const auto stays = [&](const Window& window)
    {
        const u32 slot = slot_of(window.number);
        return survive[slot / 32] & (1U << (slot % 32));
    };
    desktop.visit_popups(
        [&](Window& window)
        {
            if (window.passive && (!window.parent->parent || stays(*window.parent)))
            {
                mark(survive, window.number, true);
            }
            if (!stays(window))
            {
                dismiss_one(window, serial);
            }
        }
    );
}

void Service::show(Desktop* desktop)
{
    const u32 number = desktop ? desktop->number : 0;
    if (number != shown_)
    {
        // A hidden desktop learns nothing about the pointer from here on.
        auto* const inside = grab_.part == Part::content ? grab_.window : hover_;
        if (inside)
        {
            tell_pointer(*inside, false, now_);
        }
        hover_ = nullptr;
        for (auto* connection = connections_; connection; connection = connection->next)
        {
            connection->last_serial = 0;
        }
        // Keep the release recipient, but end this pointer sequence.
        for (auto& down : pressed_)
        {
            if (is_button(down.code))
            {
                down.desktop = 0;
            }
        }
        scene_changed();
        ++input_generation_;
        shown_ = number;
        desktops_changed();
        grab_ = {};
        title_window_ = nullptr;
    }
    settle();
}

void Service::settle()
{
    auto* desktop = find_desktop(shown_);
    for (auto& each : desktops_)
    {
        if (each.number && (!each.focus || !visible(*each.focus)))
        {
            each.focus = each.index->highest(0, 0, true);
        }
    }
    auto* const focus = desktop ? keyboard_focus(*desktop) : nullptr;
    if (focus != focused_)
    {
        // What was typed before still belongs to the window that loses the focus,
        // unless it was hidden, locked away or destroyed.
        end_field(field_ && field_->connection->desktop == desktop && visible(*field_));
        scene_changed();
        QueuedEvent event{};
        event.type = OK_WINDOW_EVENT_FOCUS;
        if (auto* const old = focused_)
        {
            list_changed(*old->connection->desktop);
            focused_ = nullptr;
            old->connection->clipboard_unread = false;
            send(*old, event);
            for (auto* at = old->above; at && at->parent; at = at->above)
            {
                if (!at->dismissed)
                {
                    dismiss_one(*at);
                }
            }
        }
        focused_ = focus;
        if (focus)
        {
            list_changed(*focus->connection->desktop);
            event.on = true;
            send(*focus, event);
            offer_clipboard();
        }
    }
    rehover();
}

void Service::rehover()
{
    if (compositor_ && !compositor_->scene_unread && cursor() != scene_.cursor)
    {
        scene_changed();
    }
    const bool grabbed = grab_.part == Part::content;
    if (!compositor_ || (!grabbed && (grab_.window || button_down())))
    {
        return;
    }
    const auto target = grabbed ? Hit{grab_.window, Part::content} : hit();
    auto* const hover = target.part == Part::content ? target.window : nullptr;
    if (hover != hover_)
    {
        if (hover_)
        {
            tell_pointer(*hover_, false, now_);
        }
        hover_ = hover;
        if (hover)
        {
            tell_pointer(*hover, true, now_);
        }
    }
    else if (hover)
    {
        const auto area = content_area(*hover);
        const auto x = pointer_x_ - area.x;
        const auto y = pointer_y_ - area.y;
        const bool inside = x >= 0 && y >= 0 && static_cast<u32>(x) < area.width && static_cast<u32>(y) < area.height;
        if (hover->pointer_x != x || hover->pointer_y != y || hover->pointer_inside != inside)
        {
            tell_pointer(*hover, inside, now_);
        }
    }
}

// A close has its own slot even when the input queue is full.
static void remove_ordered(Connection& connection, u32 position)
{
    if (connection.reset_after > position)
    {
        --connection.reset_after;
    }
    if (connection.closes)
    {
        for (auto* at = connection.windows; at; at = at->next)
        {
            if (at->close_after > position)
            {
                --at->close_after;
            }
        }
    }
}

// The window's record goes away.
void Service::forget(const Window& window)
{
    if (focused_ == &window)
    {
        end_field(false);
    }
    auto& connection = *window.connection;
    auto& pass = connection.pass;
    if (pass.close == &window)
    {
        pass.close = window.next;
    }
    if (pass.window == &window)
    {
        pass.window = window.next;
        pass.field = 0;
    }
    if (window.kind == OK_WINDOW_KIND_TOPLEVEL && window.close_unread)
    {
        --connection.closes;
    }
    const auto queued = pass.queued;
    u32 kept = 0;
    for (u32 i = 0; i < connection.queue_count; ++i)
    {
        const auto& event = connection.queue[(connection.queue_head + i) % OK_WINDOW_MAX_QUEUED];
        if (event.window != window.number)
        {
            connection.queue[(connection.queue_head + kept++) % OK_WINDOW_MAX_QUEUED] = event;
        }
        else
        {
            remove_ordered(connection, kept);
            pass.queued -= i < queued;
        }
    }
    connection.queue_count = kept;
    watch_queue(connection);
    // Suppress repeats until every device releases the physical code.
    for (auto& down : pressed_)
    {
        if (down.window == window.number)
        {
            down.window = down.desktop = 0;
        }
    }
    if (grab_.window == &window || grab_.origin == window.number)
    {
        grab_ = {};
    }
    hover_ = hover_ == &window ? nullptr : hover_;
    if (focused_ == &window)
    {
        focused_ = nullptr;
        connection.clipboard_unread = false;
    }
    title_window_ = title_window_ == &window ? nullptr : title_window_;
    auto& desktop = *window.connection->desktop;
    desktop.focus = desktop.focus == &window ? nullptr : desktop.focus;
}

// ---- Events ------------------------------------------------------------------

bool Service::private_input(const Connection& connection) const
{
    // The program's reset follows the last decision, even across short reads.
    return connection.role == OK_WINDOW_ROLE_INPUT_METHOD || connection.field_unread
           || ((field_ || field_pending_) && focused_->connection == &connection);
}

Result<usize> Service::read(Connection& connection, std::span<ok_window_event> out)
{
    usize count = 0;
    const auto put = [&](bool& unread, const ok_window_event& event)
    {
        if (unread && count < out.size())
        {
            out[count++] = event;
            unread = false;
        }
    };
    if (connection.ended_unread)
    {
        put(connection.ended_unread, event_of(OK_WINDOW_EVENT_DESKTOP_ENDED, 0));
        return count;
    }
    if (!connection.ended && connection.role == OK_WINDOW_ROLE_COMPOSITOR)
    {
        put(connection.scene_unread, event_of(OK_WINDOW_EVENT_SCENE, 0));
        return count ? Result<usize>{count} : Status::would_block("no event");
    }
    if (connection.ended)
    {
        return Status::no_device("the connection has ended");
    }
    if (connection.role == OK_WINDOW_ROLE_MANAGER)
    {
        auto& next = connection.pass.state;
        for (usize i = 0; i <= desktops_.size() && count < out.size(); ++i)
        {
            if (next == desktops_.size())
            {
                next = 0;
                put(connection.desktops_unread, event_of(OK_WINDOW_EVENT_DESKTOPS_CHANGED, 0));
                continue;
            }
            auto& desktop = desktops_[next++];
            auto locked = event_of(OK_WINDOW_EVENT_LOCKED, 0);
            locked.values[0] = static_cast<i32>(desktop.number);
            locked.values[1] = desktop.blanked;
            put(desktop.locked_unread, locked);
        }
        return count ? Result<usize>{count} : Status::would_block("no event");
    }
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    // Resume a bounded pass. Refilling a field cannot displace its successors.
    auto& pass = connection.pass;
    while (count < out.size())
    {
        // A place never overtakes the button that was pressed or released before it.
        if (!pass.active || (pass.motion && connection.queue_count))
        {
            pass = {connection.windows, connection.queue_count, 0, true, false, 0, connection.windows};
        }
        while (pass.state < 3 && count < out.size())
        {
            switch (pass.state++)
            {
                case 0:
                    if (connection.field_unread && connection.role == OK_WINDOW_ROLE_INPUT_METHOD)
                    {
                        auto field = event_of(OK_WINDOW_EVENT_TEXT_FIELD, 0);
                        if (field_ && connection.desktop == field_->connection->desktop)
                        {
                            field.window = field_->number;
                            field.field = generation_;
                            field.values[0] = static_cast<i32>(caret_.x);
                            field.values[1] = static_cast<i32>(caret_.y);
                            field.values[2] = static_cast<i32>(caret_.width);
                            field.values[3] = static_cast<i32>(caret_.height);
                        }
                        put(connection.field_unread, field);
                    }
                    break;
                case 1:
                    put(connection.output_unread, event_of(OK_WINDOW_EVENT_OUTPUT_CHANGED, 0));
                    break;
                case 2:
                    put(connection.list_unread, event_of(OK_WINDOW_EVENT_LIST_CHANGED, 0));
                    break;
            }
        }
        if (count == out.size())
        {
            return count;
        }
        while (auto* window = pass.window)
        {
            u8 field = 0;
            const auto emit = [&](bool& unread, const ok_window_event& event)
            {
                if (field++ >= pass.field && unread && count < out.size())
                {
                    put(unread, event);
                    pass.field = field;
                }
            };
            if (!pass.motion)
            {
                auto size = event_of(OK_WINDOW_EVENT_CONFIGURE, window->number);
                size.serial = window->serial;
                size.values[0] = static_cast<i32>(window->width);
                size.values[1] = static_cast<i32>(window->height);
                const bool positioned = (window->parent || window->kind == OK_WINDOW_KIND_CANDIDATE);
                size.values[2] = positioned ? window->x : static_cast<i32>(window->state);
                size.values[3] = positioned ? window->y : 0;
                size.token = window->token;
                emit(window->configure_unread, size);
                if (!window->configure_unread)
                {
                    window->token = 0;
                }
                for (auto* buffer : window->buffers)
                {
                    if (buffer)
                    {
                        auto released = event_of(OK_WINDOW_EVENT_BUFFER_RELEASED, window->number);
                        released.values[0] = static_cast<i32>(buffer->number);
                        emit(buffer->release_unread, released);
                    }
                    else
                    {
                        ++field;
                    }
                }
                auto frame = event_of(OK_WINDOW_EVENT_FRAME, window->number);
                frame.milliseconds = window->frame_time;
                emit(window->frame_unread, frame);
                if (window->kind != OK_WINDOW_KIND_TOPLEVEL)
                {
                    auto close = event_of(OK_WINDOW_EVENT_CLOSE, window->number);
                    close.serial = window->dismissed_serial;
                    emit(window->close_unread, close);
                }
                auto dismissed = event_of(OK_WINDOW_EVENT_DISMISSED, window->number);
                dismissed.serial = window->dismissed_serial;
                emit(window->dismissed_unread, dismissed);
            }
            else
            {
                auto event = event_of(OK_WINDOW_EVENT_POINTER, window->number);
                const u32 slot = slot_of(window->number);
                const u32 bit = 1U << (slot % 32);
                event.modifiers = connection.pointer_updated[slot / 32] & bit ? window->pointer_modifiers
                                                                              : connection.recovery_modifiers;
                event.milliseconds = window->pointer_time;
                event.values[0] = window->pointer_x;
                event.values[1] = window->pointer_y;
                event.values[2] = window->pointer_inside;
                emit(window->pointer_unread, event);
                if (bool turned = window->wheel_up || window->wheel_right; turned)
                {
                    event.type = OK_WINDOW_EVENT_WHEEL;
                    event.modifiers = connection.wheel_updated[slot / 32] & bit ? window->wheel_modifiers
                                                                                : connection.recovery_modifiers;
                    event.values[0] = window->wheel_up;
                    event.values[1] = window->wheel_right;
                    event.milliseconds = window->wheel_time;
                    event.values[2] = window->wheel_x;
                    event.values[3] = window->wheel_y;
                    emit(turned, event);
                    if (!turned)
                    {
                        window->wheel_up = window->wheel_right = 0;
                    }
                }
            }
            if (count == out.size())
            {
                return count;
            }
            pass.window = window->next;
            pass.field = 0;
        }
        if (pass.motion)
        {
            pass = {};
            if (!readable(connection))
            {
                break;
            }
            continue;
        }
        const auto before = connection.queue_count;
        while (count < out.size())
        {
            if (connection.closes)
            {
                while (pass.close && count < out.size())
                {
                    auto* at = pass.close;
                    pass.close = at->next;
                    if (at->kind == OK_WINDOW_KIND_TOPLEVEL && at->close_unread && !at->close_after)
                    {
                        put(at->close_unread, event_of(OK_WINDOW_EVENT_CLOSE, at->number));
                        --connection.closes;
                    }
                }
            }
            if (connection.role == OK_WINDOW_ROLE_PROGRAM && !connection.reset_after && connection.queue_count)
            {
                put(connection.field_unread, event_of(OK_WINDOW_EVENT_TEXT_FIELD, 0));
            }
            if (!pass.queued || count == out.size())
            {
                break;
            }
            pass.close = connection.windows;
            remove_ordered(connection, 0);
            const auto& queued = connection.queue[connection.queue_head];
            connection.queue_head = (connection.queue_head + 1) % OK_WINDOW_MAX_QUEUED;
            --connection.queue_count;
            --pass.queued;
            auto event = event_of(queued.type, queued.window);
            event.serial = queued.serial;
            event.modifiers = queued.modifiers;
            event.flags = queued.cancelled ? OK_WINDOW_RELEASE_CANCELLED : 0;
            event.milliseconds = queued.milliseconds;
            if (queued.type == OK_WINDOW_EVENT_WHEEL)
            {
                event.values[0] = queued.x;
                event.values[1] = queued.y;
                event.values[2] = static_cast<i16>(queued.serial);
                event.values[3] = static_cast<i16>(queued.serial >> 16);
                event.serial = 0;
            }
            else if (queued.type == OK_WINDOW_EVENT_FOCUS)
            {
                event.values[0] = queued.on;
            }
            else
            {
                event.values[0] = queued.code;
                event.values[1] = queued.on;
                if (queued.type == OK_WINDOW_EVENT_KEY || queued.decided)
                {
                    if (queued.on || queued.decided || connection.role == OK_WINDOW_ROLE_INPUT_METHOD)
                    {
                        event.field = static_cast<u32>(queued.x) | (u64{static_cast<u32>(queued.y)} << 32);
                    }
                    if (connection.role == OK_WINDOW_ROLE_INPUT_METHOD && queued.on)
                    {
                        offer_read_ = true;
                    }
                    if (queued.decided)
                    {
                        event.values[2] = queued.on ? OK_WINDOW_KEY_FORWARD : OK_WINDOW_KEY_CONSUME;
                        if (field_ && field_->connection == &connection && event.field == generation_
                            && event.serial == dispatch_)
                        {
                            decision_read_ = true;
                        }
                    }
                }
                else
                {
                    event.values[2] = queued.x;
                    event.values[3] = queued.y;
                }
            }
            out[count++] = event;
        }
        if (before != connection.queue_count)
        {
            watch_queue(connection);
        }
        if (count == out.size())
        {
            return count;
        }
        if (connection.queue_count)
        {
            pass = {}; // News of the windows may belong before what was queued since.
            continue;
        }
        if (connection.queue_lost)
        {
            const bool focus = focused_ && focused_->connection == &connection;
            auto event = event_of(OK_WINDOW_EVENT_SYNC_LOST, focus ? focused_->number : 0);
            event.modifiers = connection.recovery_modifiers;
            put(connection.queue_lost, event);
        }
        if (count == out.size())
        {
            return count;
        }
        if (connection.role == OK_WINDOW_ROLE_PROGRAM)
        {
            put(connection.field_unread, event_of(OK_WINDOW_EVENT_TEXT_FIELD, 0));
        }
        put(connection.clipboard_unread, event_of(OK_WINDOW_EVENT_CLIPBOARD, 0));
        pass.motion = true;
        pass.window = connection.windows;
    }
    if (!count)
    {
        return Status::would_block("no event");
    }
    return count;
}

bool Service::readable(const Connection& connection) const
{
    if (connection.ended)
    {
        return connection.ended_unread;
    }
    if (connection.field_unread || connection.desktops_unread || connection.list_unread || connection.output_unread
        || connection.queue_count || connection.queue_lost || connection.clipboard_unread || connection.scene_unread)
    {
        return true;
    }
    if (connection.role == OK_WINDOW_ROLE_MANAGER)
    {
        for (const auto& desktop : desktops_)
        {
            if (desktop.locked_unread)
            {
                return true;
            }
        }
    }
    for (const auto* window = connection.windows; window; window = window->next)
    {
        if (window->configure_unread || window->close_unread || window->dismissed_unread || window->frame_unread
            || window->pointer_unread || window->wheel_up || window->wheel_right)
        {
            return true;
        }
        for (const auto* buffer : window->buffers)
        {
            if (buffer && buffer->release_unread)
            {
                return true;
            }
        }
    }
    return false;
}

const Desktop* Service::desktop(uptr number) const
{
    return const_cast<Service*>(this)->find_desktop(number);
}

// ---- Shared parts ------------------------------------------------------------

Desktop* Service::find_desktop(uptr number)
{
    for (auto& desktop : desktops_)
    {
        if (number && desktop.number == number)
        {
            return &desktop;
        }
    }
    return nullptr;
}

Window* Service::find_window(u32 number)
{
    for (auto& desktop : desktops_)
    {
        auto* window = desktop.index ? desktop.index->slots[slot_of(number)] : nullptr;
        if (window && window->connection && window->number == number)
        {
            return window;
        }
    }
    return nullptr;
}

// The window and the popups bound to it. A popup is newer than its parent, so
// it comes before it in the list, and one pass takes the popups first.
void Service::remove_window(Window& target, Retired& retired)
{
    if (target.connection->desktop->number == shown_ && visible(target))
    {
        scene_changed();
    }
    auto& connection = *target.connection;
    auto** link = &connection.windows;
    for (bool last = false; !last;)
    {
        auto& window = **link;
        if (!within(window, target))
        {
            link = &window.next;
            continue;
        }
        last = &window == &target;
        *link = window.next;
        --connection.window_count;
        if (connection.account)
        {
            --connection.account->windows;
        }
        window.cancel_frame();
        if (window.scene_link)
        {
            *window.scene_link = window.scene_next;
            if (window.scene_next)
            {
                window.scene_next->scene_link = window.scene_link;
            }
        }
        if (window.parent && !window.dismissed)
        {
            unlink_popup(window);
        }
        if (&window == candidate_)
        {
            candidate_ = nullptr;
            action_count_ = 0;
        }
        if (!window.parent && window.kind != OK_WINDOW_KIND_CANDIDATE && visible(window))
        {
            ready_changed(*connection.desktop, false);
        }
        if (window.kind == OK_WINDOW_KIND_TOPLEVEL && window.content)
        {
            mark(connection.desktop->toplevels, window.number, false);
            list_changed(*connection.desktop);
        }
        mark(connection.desktop->maximized, window.number, false);
        if (window.kind == OK_WINDOW_KIND_LAYER)
        {
            remove_layer(window);
        }
        unstack(*connection.desktop, window);
        forget(window);
        for (auto*& buffer : window.buffers)
        {
            if (buffer)
            {
                if (buffer->held)
                {
                    release_picture(*buffer);
                }
                drop_buffer(*buffer, retired);
                buffer = nullptr;
            }
        }
        window.next = retired.windows;
        retired.windows = &window;
    }
}

void Service::remove_all(Connection& connection, Retired& retired)
{
    while (connection.windows)
    {
        remove_window(*connection.windows, retired);
    }
}

void Service::drop_buffer(Buffer& buffer, Retired& retired)
{
    if (--buffer.references)
    {
        return;
    }
    if (buffer.picture)
    {
        ordinary_pictures_ -= !buffer.service;
        pictures_[buffer.picture / 64] &= ~(u64{1} << (buffer.picture % 64));
    }
    cancel_buffer(buffer, retired);
}

void Service::cancel_buffer(Buffer& buffer, Retired& retired)
{
    const usize storage = storage_pages(buffer.pages);
    if (buffer.account)
    {
        buffer.account->pages -= storage;
        release_account(*buffer.account, retired);
    }
    if (auto* desktop = find_desktop(buffer.desktop))
    {
        if (buffer.service)
        {
            for (auto& slot : desktop->protected_pictures)
            {
                if (slot == &buffer)
                {
                    slot = nullptr;
                }
            }
        }
        else
        {
            desktop->pages -= storage;
        }
    }
    retired.pages += storage;
    if (!buffer.greeter)
    {
        retired.ordinary_pages += storage;
    }
    buffer.next = retired.buffers;
    retired.buffers = &buffer;
}

void Service::configure(Window& window, u32 width, u32 height)
{
    width = clamp(width, window.minimum_width, window.maximum_width);
    height = clamp(height, window.minimum_height, window.maximum_height);
    if (width != window.width || height != window.height)
    {
        window.moving_edges = 0; // Another size than the user dragged it to.
    }
    window.width = width;
    window.height = height;
    window.serial = next_serial(window.serial);
    window.configure_unread = true;
    notify(*window.connection);
}

void Service::notify(Connection& connection)
{
    if (!connection.wake)
    {
        connection.wake = true;
        connection.wake_next = wakes_;
        wakes_ = &connection;
    }
}
} // namespace ok::window
