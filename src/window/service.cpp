#include "ok/window/service.hpp"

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
const Window& root_of(const Window& window)
{
    const auto* root = &window;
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

// Whether the connection may ask for windows at all.
Status usable(const Connection& connection)
{
    if (connection.ended)
    {
        return Status::no_device("the desktop has ended");
    }
    if (!connection.role)
    {
        return Status::invalid_argument("the connection has no role");
    }
    if (connection.role != OK_WINDOW_ROLE_PROGRAM)
    {
        return Status::permission("not a program");
    }
    return Status::success();
}

Window* own_window(const Connection& connection, uptr number)
{
    for (auto* window = connection.windows; window; window = window->next)
    {
        if (window->number == number)
        {
            return window;
        }
    }
    return nullptr;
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
        const auto& root = root_of(window);
        while (&root_of(*below) != &root)
        {
            below = below->below;
        }
    }
    window.below = below;
    window.above = below ? below->above : nullptr;
    (window.above ? window.above->below : desktop.top) = &window;
    (below ? below->above : desktop.bottom) = &window;
    ++desktop.windows;
}

void unstack(Desktop& desktop, Window& window)
{
    (window.above ? window.above->below : desktop.top) = window.below;
    (window.below ? window.below->above : desktop.bottom) = window.above;
    window.above = nullptr;
    window.below = nullptr;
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
} // namespace

// ---- Connections and desktops ------------------------------------------------

Status Service::open(Connection& connection, u32 uid, void* file)
{
    u32 open = 0;
    for (const auto* other = connections_; other; other = other->next)
    {
        open += other->owner == uid;
    }
    if (uid && open >= user_connection_capacity)
    {
        return Status::no_space("the user's connections");
    }
    connection.owner = uid;
    connection.file = file;
    connection.next = connections_;
    connections_ = &connection;
    return Status::success();
}

void Service::close(Connection& connection, Retired& retired)
{
    remove_all(connection, retired);
    if (manager_ == &connection)
    {
        manager_ = nullptr;
    }
    if (connection.desktop)
    {
        --connection.desktop->connections;
    }
    auto** link = &connections_;
    while (*link != &connection)
    {
        link = &(*link)->next;
    }
    *link = connection.next;
}

Status Service::connect(Connection& connection, u32 uid, const ok_window_connect& request)
{
    if (request.version != OK_WINDOW_UAPI_VERSION || !zero(request.reserved))
    {
        return Status::invalid_argument("window service version");
    }
    if (connection.role)
    {
        return Status::busy("the connection has a role");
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
        return Status::success();
    }
    if (request.role != OK_WINDOW_ROLE_PROGRAM)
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
    if (desktop->connections == OK_WINDOW_MAX_CONNECTIONS)
    {
        return Status::no_space("the desktop's connections");
    }
    connection.role = request.role;
    connection.desktop = desktop;
    ++desktop->connections;
    return Status::success();
}

Status Service::create_desktop(const Connection& manager, ok_window_desktop& request)
{
    if (manager_ != &manager)
    {
        return Status::permission("not the manager");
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
        if (!desktop.number)
        {
            slot = &desktop;
        }
        same += desktop.number && desktop.greeter == greeter;
    }
    // One slot is the greeter's, so its desktop always fits.
    if (same == (greeter ? 1 : OK_WINDOW_MAX_DESKTOPS - 1))
    {
        return greeter ? Status::busy("the greeter has a desktop") : Status::no_space("the desktops");
    }
    do
    {
        ++last_desktop_;
    } while (!last_desktop_ || find_desktop(last_desktop_));
    *slot = {};
    slot->number = last_desktop_;
    slot->uid = request.uid;
    slot->greeter = greeter;
    request.desktop = last_desktop_;
    return Status::success();
}

Status Service::end_desktop(const Connection& manager, uptr number, Retired& retired)
{
    if (manager_ != &manager)
    {
        return Status::permission("not the manager");
    }
    auto* desktop = find_desktop(number);
    if (!desktop)
    {
        return Status::no_device("no such desktop");
    }
    for (auto* connection = connections_; connection; connection = connection->next)
    {
        if (connection->desktop == desktop)
        {
            remove_all(*connection, retired);
            connection->desktop = nullptr;
            connection->ended = true;
            connection->ended_unread = true;
            notify(*connection);
        }
    }
    if (shown_ == desktop->number)
    {
        shown_ = 0;
    }
    *desktop = {};
    return Status::success();
}

Status Service::show_desktop(const Connection& manager, uptr number)
{
    if (manager_ != &manager)
    {
        return Status::permission("not the manager");
    }
    if (number && !find_desktop(number))
    {
        return Status::no_device("no such desktop");
    }
    shown_ = static_cast<u32>(number);
    return Status::success();
}

// ---- Windows -----------------------------------------------------------------

Status Service::create_window(Connection& connection, ok_window_create& request, Window& record)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const bool popup = request.kind == OK_WINDOW_KIND_POPUP;
    constexpr i32 far = OK_WINDOW_MAX_EDGE;
    if ((!popup && request.kind != OK_WINDOW_KIND_TOPLEVEL) || !edge(request.width) || !edge(request.height)
        || !zero(request.reserved) || (!popup && (request.parent || request.x || request.y)) || request.x < -far
        || request.x > far || request.y < -far || request.y > far)
    {
        return Status::invalid_argument("window record");
    }
    auto& desktop = *connection.desktop;
    if (popup)
    {
        record.parent = own_window(connection, request.parent);
        if (!record.parent || record.parent->dismissed)
        {
            return Status::no_device("no such parent");
        }
    }
    if (connection.window_count == OK_WINDOW_MAX_WINDOWS || desktop.windows == OK_WINDOW_MAX_DESKTOP_WINDOWS)
    {
        return Status::no_space("the windows");
    }
    do
    {
        ++last_window_;
    } while (!last_window_ || find_window(last_window_));
    record.number = last_window_;
    record.kind = request.kind;
    record.connection = &connection;
    record.x = request.x;
    record.y = request.y;
    if (!popup)
    {
        // Each new one a little further from the corner.
        record.x = record.y = static_cast<i32>(32 * (1 + desktop.windows % 8));
    }
    record.next = connection.windows;
    connection.windows = &record;
    ++connection.window_count;
    stack(desktop, record);
    configure(record, request.width, request.height);
    request.window = record.number;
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
    constexpr u32 known = OK_WINDOW_SET_TITLE | OK_WINDOW_SET_APPLICATION | OK_WINDOW_SET_LIMITS | OK_WINDOW_SET_STATE;
    if (!request.fields || (request.fields & ~known))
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
    if (state && (window->parent || (request.state & ~OK_WINDOW_STATE_MINIMIZED)))
    {
        return Status::invalid_argument("window state");
    }
    if (((request.fields & OK_WINDOW_SET_TITLE) && !valid_text(request.title))
        || ((request.fields & OK_WINDOW_SET_APPLICATION) && !valid_text(request.application)))
    {
        return Status::invalid_argument("window text");
    }
    if (request.fields & OK_WINDOW_SET_TITLE)
    {
        take_text(request.title, window->title);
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
    const bool changed = state && window->state != request.state;
    if (changed)
    {
        window->state = request.state;
    }
    if (changed || clamp(window->width, window->minimum_width, window->maximum_width) != window->width
        || clamp(window->height, window->minimum_height, window->maximum_height) != window->height)
    {
        configure(*window, window->width, window->height);
    }
    return Status::success();
}

// ---- Buffers -----------------------------------------------------------------

Status Service::reserve_buffer(Connection& connection, ok_window_buffer& request, Buffer& record)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    if (!edge(request.width) || !edge(request.height) || request.source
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
    const usize total = desktop.greeter ? limits_.total : limits_.total - limits_.reserve;
    if (!room || desktop.pages + pages > limits_.desktop || pages_ + pages > total)
    {
        return Status::no_space("the window's buffers or the desktop's memory");
    }
    record.width = request.width;
    record.height = request.height;
    record.format = request.format;
    record.pitch = request.width * 4;
    record.pages = pages;
    record.desktop = desktop.number;
    desktop.pages += pages;
    pages_ += pages;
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
        record.references = 1;
        slot = &record;
        request.buffer = record.number;
        request.pitch = record.pitch;
        request.length = u64{record.pages} * buffer_page_size;
        request.offset = u64{record.number} << buffer_offset_shift;
        return Status::success();
    }
    return Status::no_space("the window's buffers");
}

void Service::cancel_buffer(const Buffer& record)
{
    uncharge(record);
}

Status Service::destroy_buffer(Connection& connection, uptr number, Retired& retired)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const auto owned = own_buffer(connection, number);
    if (!owned.window)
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
    const auto owned = own_buffer(connection, request.buffer);
    if (!window || window->dismissed || owned.window != window)
    {
        return Status::no_device("no such window or buffer");
    }
    auto& buffer = **owned.slot;
    if (request.damage_count > OK_WINDOW_MAX_DAMAGE || !zero(request.reserved) || request.serial > window->serial)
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
    if (window->content)
    {
        window->content->state = BufferState::program;
        window->content->release_unread = true;
        notify(connection);
    }
    buffer.state = BufferState::content;
    buffer.release_unread = false;
    window->content = &buffer;
    return Status::success();
}

Result<Buffer*> Service::map_buffer(Connection& connection, u64 offset, u64 length)
{
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    const u64 number = offset >> buffer_offset_shift;
    const auto owned = number <= last_buffer_number ? own_buffer(connection, static_cast<uptr>(number)) : Owned{};
    if (!owned.window)
    {
        return Status::no_device("no such buffer");
    }
    auto& buffer = **owned.slot;
    if (offset != number << buffer_offset_shift || !length || length > u64{buffer.pages} * buffer_page_size)
    {
        return Status::invalid_argument("buffer range");
    }
    ++buffer.references;
    return &buffer;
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
    if (window->parent || !edge(width) || !edge(height))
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
    window->close_unread = true;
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
    auto& connection = *popup->connection;
    for (auto* window = connection.windows; window; window = window->next)
    {
        if (window->dismissed || !within(*window, *popup))
        {
            continue;
        }
        window->dismissed = true;
        window->dismissed_unread = true;
        if (window->content)
        {
            window->content->state = BufferState::program;
            window->content->release_unread = true;
            window->content = nullptr;
        }
        notify(connection);
    }
    return Status::success();
}

// ---- Events ------------------------------------------------------------------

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
    if (auto status = usable(connection); !status)
    {
        return status;
    }
    for (auto* window = connection.windows; window; window = window->next)
    {
        auto size = event_of(OK_WINDOW_EVENT_CONFIGURE, window->number);
        size.serial = window->serial;
        size.values[0] = static_cast<i32>(window->width);
        size.values[1] = static_cast<i32>(window->height);
        size.values[2] = static_cast<i32>(window->state);
        put(window->configure_unread, size);
        for (auto* buffer : window->buffers)
        {
            if (buffer)
            {
                auto released = event_of(OK_WINDOW_EVENT_BUFFER_RELEASED, window->number);
                released.values[0] = static_cast<i32>(buffer->number);
                put(buffer->release_unread, released);
            }
        }
        put(window->close_unread, event_of(OK_WINDOW_EVENT_CLOSE, window->number));
        put(window->dismissed_unread, event_of(OK_WINDOW_EVENT_DISMISSED, window->number));
    }
    if (!count)
    {
        return Status::would_block("no event");
    }
    return count;
}

bool Service::readable(const Connection& connection)
{
    if (connection.ended_unread)
    {
        return true;
    }
    for (const auto* window = connection.windows; window; window = window->next)
    {
        if (window->configure_unread || window->close_unread || window->dismissed_unread)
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

Connection* Service::take_wake()
{
    if (!wake_)
    {
        return nullptr;
    }
    for (auto* connection = connections_; connection; connection = connection->next)
    {
        if (connection->wake)
        {
            connection->wake = false;
            return connection;
        }
    }
    wake_ = false;
    return nullptr;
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
        for (auto* window = desktop.bottom; window; window = window->above)
        {
            if (window->number == number)
            {
                return window;
            }
        }
    }
    return nullptr;
}

// The window and the popups bound to it. A popup is newer than its parent, so
// it comes before it in the list, and one pass takes the popups first.
void Service::remove_window(Window& target, Retired& retired)
{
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
        unstack(*connection.desktop, window);
        for (auto*& buffer : window.buffers)
        {
            if (buffer)
            {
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
    uncharge(buffer);
    buffer.next = retired.buffers;
    retired.buffers = &buffer;
}

void Service::uncharge(const Buffer& buffer)
{
    pages_ -= buffer.pages;
    if (auto* desktop = find_desktop(buffer.desktop))
    {
        desktop->pages -= buffer.pages;
    }
}

void Service::configure(Window& window, u32 width, u32 height)
{
    window.width = clamp(width, window.minimum_width, window.maximum_width);
    window.height = clamp(height, window.minimum_height, window.maximum_height);
    ++window.serial;
    window.configure_unread = true;
    notify(*window.connection);
}

void Service::notify(Connection& connection)
{
    connection.wake = true;
    wake_ = true;
}
} // namespace ok::window
