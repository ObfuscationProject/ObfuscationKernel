// The window service (docs/modules/window-service.md). First its state alone:
// roles, desktops, stacking, limits, buffer ownership, events, and random
// request sequences checked against the service's invariants. Then the node:
// the module file table, real page runs and the lock, with a user copy that is
// a memcpy, and, in the race build, threads as CPUs. scope=model: no trap and
// no page table; the ObfuscationOS guest probe is the execution check.
#include "ok/core/module_loader.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/uapi/syscall.h"
#include "ok/window/node.hpp"
#include "ok/window/service.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <vector>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"
#endif

using namespace ok;
using namespace ok::window;

static std::atomic<usize> checks{};
#define CHECK(expression)                                                                                              \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(expression))                                                                            \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %d %s\n", __LINE__, #expression);                                               \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

// ---- What the kernel gives the node --------------------------------------------

namespace
{
std::atomic<usize> wakes{};
std::atomic<int> stores_until_fault{-1};
} // namespace

namespace ok
{
NativeModuleLoader& native_module_loader()
{
    static NativeModuleLoader loader;
    return loader;
}

void native_module_file_wake(ModuleFile*)
{
    ++wakes;
}

bool native_module_user_range(const ModuleCall&, uptr address, usize, bool)
{
    return address != 0;
}

Status native_module_copy_from_user(const ModuleCall&, void* to, uptr from, usize size)
{
    if (!from)
    {
        return Status::fault("null");
    }
    std::memcpy(to, reinterpret_cast<const void*>(from), size);
    return Status::success();
}

Status native_module_copy_to_user(const ModuleCall&, uptr to, const void* from, usize size)
{
    if (!to || (stores_until_fault >= 0 && stores_until_fault-- == 0))
    {
        return Status::fault("null");
    }
    std::memcpy(reinterpret_cast<void*>(to), from, size);
    return Status::success();
}
} // namespace ok

namespace
{
constinit Service constant_service; // Kernel contract: no dynamic initializer.

template <typename Record>
Record sized()
{
    Record record{};
    record.size = sizeof(record);
    return record;
}

ok_window_connect role(u32 role, u32 desktop = 0)
{
    auto record = sized<ok_window_connect>();
    record.version = OK_WINDOW_UAPI_VERSION;
    record.role = role;
    record.desktop = desktop;
    return record;
}

ok_window_create toplevel(u32 width = 640, u32 height = 480)
{
    auto record = sized<ok_window_create>();
    record.kind = OK_WINDOW_KIND_TOPLEVEL;
    record.width = width;
    record.height = height;
    return record;
}

ok_window_create popup(u32 parent)
{
    auto record = toplevel(100, 50);
    record.kind = OK_WINDOW_KIND_POPUP;
    record.parent = parent;
    record.x = -5;
    record.y = 20;
    return record;
}

ok_window_buffer picture(u32 window, u32 width = 64, u32 height = 32)
{
    auto record = sized<ok_window_buffer>();
    record.window = window;
    record.width = width;
    record.height = height;
    record.format = OK_WINDOW_FORMAT_XRGB8888;
    return record;
}

ok_window_present show(u32 window, u32 buffer)
{
    auto record = sized<ok_window_present>();
    record.window = window;
    record.buffer = buffer;
    return record;
}

// The service with records from the host's heap, so a sanitizer sees every use
// of one that was retired.
struct Model
{
    Service service{};
    usize records{};

    Model()
    {
        service.limit({1000, 400, 100});
    }

    void collect(Retired& retired)
    {
        while (auto* window = retired.windows)
        {
            retired.windows = window->next;
            delete window;
            --records;
        }
        while (auto* buffer = retired.buffers)
        {
            retired.buffers = buffer->next;
            delete buffer;
            --records;
        }
    }

    Result<u32> window(Connection& connection, ok_window_create request)
    {
        auto record = std::make_unique<Window>();
        if (auto status = service.create_window(connection, request, *record); !status)
        {
            return status;
        }
        static_cast<void>(record.release());
        ++records;
        return request.window;
    }

    Result<ok_window_buffer> buffer(Connection& connection, ok_window_buffer request)
    {
        auto record = std::make_unique<Buffer>();
        if (auto status = service.reserve_buffer(connection, request, *record); !status)
        {
            return status;
        }
        if (auto status = service.attach_buffer(connection, request, *record); !status)
        {
            service.cancel_buffer(*record);
            return status;
        }
        static_cast<void>(record.release());
        ++records;
        return request;
    }

    Status destroy_window(Connection& connection, u32 number)
    {
        Retired retired{};
        const auto status = service.destroy_window(connection, number, retired);
        collect(retired);
        return status;
    }

    Status destroy_buffer(Connection& connection, u32 number)
    {
        Retired retired{};
        const auto status = service.destroy_buffer(connection, number, retired);
        collect(retired);
        return status;
    }

    Status end(Connection& manager, u32 number)
    {
        Retired retired{};
        const auto status = service.end_desktop(manager, number, retired);
        collect(retired);
        return status;
    }

    void close(Connection& connection)
    {
        Retired retired{};
        service.close(connection, retired);
        collect(retired);
    }

    void unmap(Buffer& buffer)
    {
        Retired retired{};
        service.unmap_buffer(buffer, retired);
        collect(retired);
    }

    u32 desktop(Connection& manager, u32 uid, u32 flags = 0)
    {
        auto record = sized<ok_window_desktop>();
        record.uid = uid;
        record.flags = flags;
        CHECK(service.create_desktop(manager, record));
        return record.desktop;
    }

    // Every event the connection has, in the order a reader gets them.
    std::vector<ok_window_event> events(Connection& connection)
    {
        std::vector<ok_window_event> all;
        ok_window_event event{};
        while (true)
        {
            auto count = service.read(connection, {&event, 1});
            if (!count)
            {
                return all;
            }
            CHECK(count.value() == 1 && event.size == sizeof(event));
            all.push_back(event);
        }
    }

    // Bottom to top.
    std::vector<u32> stacking(u32 desktop) const
    {
        std::vector<u32> numbers;
        const Window* below = nullptr;
        for (auto* window = service.desktop(desktop)->bottom; window; window = window->above)
        {
            CHECK(window->below == below);
            numbers.push_back(window->number);
            below = window;
        }
        CHECK(service.desktop(desktop)->top == below && numbers.size() == service.desktop(desktop)->windows);
        return numbers;
    }
};

StatusCode code(const Status& status)
{
    return status.code();
}

void roles_and_desktops()
{
    Model model;
    auto& service = model.service;
    Connection manager, second, alice, bob, stranger;
    CHECK(service.open(manager, 0, nullptr) && service.open(second, 0, nullptr) && service.open(alice, 1000, nullptr));
    CHECK(service.open(bob, 1001, nullptr) && service.open(stranger, 1000, nullptr));

    auto request = sized<ok_window_desktop>();
    CHECK(code(service.create_desktop(manager, request)) == StatusCode::permission);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::permission);
    CHECK(code(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER, 1))) == StatusCode::invalid_argument);
    auto wrong = role(OK_WINDOW_ROLE_MANAGER);
    wrong.version = 2;
    CHECK(code(service.connect(manager, 0, wrong)) == StatusCode::invalid_argument);
    wrong = role(OK_WINDOW_ROLE_MANAGER);
    wrong.reserved[3] = 1;
    CHECK(code(service.connect(manager, 0, wrong)) == StatusCode::invalid_argument);
    CHECK(code(service.connect(manager, 0, role(9))) == StatusCode::invalid_argument);
    CHECK(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
    CHECK(code(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::busy);
    CHECK(code(service.connect(second, 0, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::busy);

    const u32 home = model.desktop(manager, 1000);
    request.flags = 2;
    CHECK(code(service.create_desktop(manager, request)) == StatusCode::invalid_argument);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_PROGRAM, home + 1))) == StatusCode::no_device);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_PROGRAM, 0))) == StatusCode::no_device);
    CHECK(code(service.connect(bob, 1001, role(OK_WINDOW_ROLE_PROGRAM, home))) == StatusCode::permission);
    CHECK(code(service.connect(second, 0, role(OK_WINDOW_ROLE_PROGRAM, home))) == StatusCode::permission);
    CHECK(code(model.window(alice, toplevel()).status()) == StatusCode::invalid_argument); // No role yet.
    CHECK(code(model.window(manager, toplevel()).status()) == StatusCode::permission);
    CHECK(service.connect(alice, 1000, role(OK_WINDOW_ROLE_PROGRAM, home)));

    // The login screen's desktop has a slot of its own.
    std::set<u32> numbers{home};
    for (u32 i = 1; i < OK_WINDOW_MAX_DESKTOPS - 1; ++i)
    {
        numbers.insert(model.desktop(manager, 2000 + i));
    }
    request.flags = 0;
    CHECK(code(service.create_desktop(manager, request)) == StatusCode::no_space);
    numbers.insert(model.desktop(manager, 0, OK_WINDOW_DESKTOP_GREETER));
    request.flags = OK_WINDOW_DESKTOP_GREETER;
    CHECK(code(service.create_desktop(manager, request)) == StatusCode::busy);
    CHECK(numbers.size() == OK_WINDOW_MAX_DESKTOPS && !numbers.contains(0));

    CHECK(service.show_desktop(manager, home) && service.shown() == home);
    CHECK(code(service.show_desktop(manager, 999)) == StatusCode::no_device && service.shown() == home);
    CHECK(code(service.show_desktop(alice, home)) == StatusCode::permission);
    CHECK(code(model.end(alice, home)) == StatusCode::permission);

    // Ending one takes its windows and tells its programs, once.
    CHECK(model.window(alice, toplevel()));
    while (service.take_wake())
    {
    }
    CHECK(model.end(manager, home) && service.shown() == 0 && model.records == 0 && !service.desktop(home));
    CHECK(service.take_wake() == &alice && !service.take_wake());
    CHECK(Service::readable(alice));
    const auto events = model.events(alice);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_DESKTOP_ENDED && events[0].window == 0);
    CHECK(!Service::readable(alice));
    CHECK(code(model.window(alice, toplevel()).status()) == StatusCode::no_device);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_PROGRAM, home))) == StatusCode::busy);
    CHECK(!numbers.contains(model.desktop(manager, 1000))); // A number is not used again at once.

    // The desktops outlive their manager.
    model.close(manager);
    CHECK(service.connect(second, 0, role(OK_WINDOW_ROLE_MANAGER)));
    CHECK(model.end(second, *numbers.rbegin()));

    // One user's connections.
    std::vector<std::unique_ptr<Connection>> many;
    Status status = Status::success();
    while (true)
    {
        auto next = std::make_unique<Connection>();
        status = service.open(*next, 1001, nullptr);
        if (!status)
        {
            break;
        }
        many.push_back(std::move(next));
    }
    CHECK(code(status) == StatusCode::no_space && many.size() == user_connection_capacity - 1);
    Connection root;
    CHECK(service.open(root, 0, nullptr) && service.open(*std::make_unique<Connection>(), 1001, nullptr).ok() == false);
}

struct Session : Model
{
    Connection manager{}, program{}, other{};
    u32 desktop_number{};

    Session()
    {
        CHECK(service.open(manager, 0, nullptr) && service.open(program, 1000, nullptr));
        CHECK(service.open(other, 1000, nullptr) && service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
        desktop_number = desktop(manager, 1000);
        CHECK(service.connect(program, 1000, role(OK_WINDOW_ROLE_PROGRAM, desktop_number)));
        CHECK(service.connect(other, 1000, role(OK_WINDOW_ROLE_PROGRAM, desktop_number)));
    }
};

void windows()
{
    Session model;
    auto& service = model.service;
    auto& program = model.program;
    for (auto wrong : {toplevel(0), toplevel(10, 0), toplevel(OK_WINDOW_MAX_EDGE + 1), toplevel(1, ~0U)})
    {
        CHECK(code(model.window(program, wrong).status()) == StatusCode::invalid_argument);
    }
    auto wrong = toplevel();
    wrong.x = 1;
    CHECK(code(model.window(program, wrong).status()) == StatusCode::invalid_argument);
    wrong = toplevel();
    wrong.kind = 3;
    CHECK(code(model.window(program, wrong).status()) == StatusCode::invalid_argument);

    const u32 first = model.window(program, toplevel()).value();
    const u32 second = model.window(model.other, toplevel()).value();
    CHECK(code(model.window(model.other, popup(first)).status()) == StatusCode::no_device); // Not its window.
    const u32 menu = model.window(program, popup(first)).value();
    const u32 submenu = model.window(program, popup(menu)).value();
    const u32 tip = model.window(program, popup(first)).value();
    CHECK((model.stacking(model.desktop_number) == std::vector<u32>{first, menu, submenu, tip, second}));

    // The first size, then only the newest.
    auto events = model.events(program);
    CHECK(events.size() == 4 && events.back().window == first && events.back().type == OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.back().values[0] == 640 && events.back().values[1] == 480 && events.back().serial == 1);
    CHECK(service.resize(first, 700, 500) && service.resize(first, 800, 600));
    events = model.events(program);
    CHECK(events.size() == 1 && events[0].values[0] == 800 && events[0].values[1] == 600 && events[0].serial == 3);
    CHECK(code(service.resize(menu, 10, 10)) == StatusCode::invalid_argument);
    CHECK(code(service.resize(first, 0, 10)) == StatusCode::invalid_argument);

    // Limits, state and text; a refused record changes nothing.
    auto set = sized<ok_window_set>();
    set.window = first;
    CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    set.fields = 16;
    CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    set.fields = OK_WINDOW_SET_TITLE | OK_WINDOW_SET_LIMITS;
    std::strcpy(set.title, "哄蒙");
    set.minimum_width = 900;
    set.maximum_width = 100;
    CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    CHECK(service.desktop(model.desktop_number)->bottom->title.size == 0);
    set.maximum_width = 0;
    set.maximum_height = 300;
    CHECK(service.set_window(program, set));
    CHECK(service.desktop(model.desktop_number)->bottom->title.view() == "哄蒙");
    events = model.events(program);
    CHECK(events.size() == 1 && events[0].values[0] == 900 && events[0].values[1] == 300);
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MINIMIZED;
    CHECK(service.set_window(program, set) && service.set_window(program, set));
    events = model.events(program);
    CHECK(events.size() == 1 && events[0].values[2] == OK_WINDOW_STATE_MINIMIZED);
    set.window = menu;
    CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    CHECK(code(service.set_window(model.other, set)) == StatusCode::no_device);
    set.window = first;
    set.fields = OK_WINDOW_SET_TITLE;
    for (const char* text :
         {"\xc0\x80",
          "\xe4\xb8",
          "\xed\xa0\x80",
          "\xf4\x90\x80\x80",
          "\xff",
          "a\nb",
          "\x7f",
          "\xc2\x85",
          "\xe0\x80\x80",
          "\xf0\x80\x80\x80",
          "\x80"})
    {
        std::memset(set.title, 0, sizeof(set.title));
        std::strcpy(set.title, text);
        CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    }
    std::memset(set.title, 'a', sizeof(set.title));
    CHECK(code(service.set_window(program, set)) == StatusCode::invalid_argument);
    set.title[sizeof(set.title) - 1] = 0;
    CHECK(service.set_window(program, set));

    // Closing is the program's decision; a popup is dismissed with its own.
    CHECK(service.ask_close(first) && service.ask_close(first));
    CHECK(code(service.ask_close(menu)) == StatusCode::invalid_argument);
    CHECK(code(service.dismiss(first)) == StatusCode::invalid_argument);
    CHECK(service.dismiss(menu) && service.dismiss(menu));
    events = model.events(program);
    CHECK(events.size() == 3 && events[0].type == OK_WINDOW_EVENT_DISMISSED && events[0].window == submenu);
    CHECK(events[1].window == menu && events[2].type == OK_WINDOW_EVENT_CLOSE && events[2].window == first);
    CHECK(code(model.window(program, popup(menu)).status()) == StatusCode::no_device);

    CHECK(code(model.destroy_window(model.other, first)) == StatusCode::no_device);
    CHECK(model.destroy_window(program, menu));
    CHECK((model.stacking(model.desktop_number) == std::vector<u32>{first, tip, second}));
    CHECK(model.destroy_window(program, first));
    CHECK((model.stacking(model.desktop_number) == std::vector<u32>{second}) && program.window_count == 0);

    // Per connection and per desktop.
    std::vector<std::unique_ptr<Connection>> programs;
    usize made = 1;
    while (made < OK_WINDOW_MAX_DESKTOP_WINDOWS)
    {
        programs.push_back(std::make_unique<Connection>());
        CHECK(service.open(*programs.back(), 1000, nullptr));
        CHECK(service.connect(*programs.back(), 1000, role(OK_WINDOW_ROLE_PROGRAM, model.desktop_number)));
        for (u32 i = 0; i < OK_WINDOW_MAX_WINDOWS && made < OK_WINDOW_MAX_DESKTOP_WINDOWS; ++i, ++made)
        {
            CHECK(model.window(*programs.back(), toplevel()));
        }
        if (made < OK_WINDOW_MAX_DESKTOP_WINDOWS)
        {
            CHECK(code(model.window(*programs.back(), toplevel()).status()) == StatusCode::no_space);
        }
    }
    CHECK(code(model.window(program, toplevel()).status()) == StatusCode::no_space);
    for (auto& connection : programs)
    {
        model.close(*connection);
    }
    CHECK(model.window(program, toplevel()));

    // The deepest chain goes with its first window.
    u32 parent = program.windows->number;
    const u32 bottom = parent;
    for (u32 i = 1; i < OK_WINDOW_MAX_WINDOWS; ++i)
    {
        parent = model.window(program, popup(parent)).value();
    }
    CHECK(model.destroy_window(program, bottom) && program.window_count == 0 && model.records == 1);
    model.close(model.other);
    CHECK(model.records == 0);
}

void buffers()
{
    Session model;
    auto& service = model.service;
    auto& program = model.program;
    const u32 window = model.window(program, toplevel()).value();
    const u32 theirs = model.window(model.other, toplevel()).value();
    static_cast<void>(model.events(program));
    for (auto wrong : {picture(window, 0), picture(window, 1, OK_WINDOW_MAX_EDGE + 1)})
    {
        CHECK(code(model.buffer(program, wrong).status()) == StatusCode::invalid_argument);
    }
    auto wrong = picture(window);
    wrong.source = 1;
    CHECK(code(model.buffer(program, wrong).status()) == StatusCode::invalid_argument);
    wrong = picture(window);
    wrong.format = 3;
    CHECK(code(model.buffer(program, wrong).status()) == StatusCode::invalid_argument);
    CHECK(code(model.buffer(program, picture(theirs)).status()) == StatusCode::no_device);

    const auto a = model.buffer(program, picture(window)).value();
    const auto b = model.buffer(program, picture(window, 33, 32)).value();
    CHECK(a.pitch == 256 && a.length == 8192 && a.offset == u64{a.buffer} << buffer_offset_shift);
    CHECK(b.pitch == 132 && b.length == 8192 && b.buffer != a.buffer && service.pages() == 4);
    CHECK(model.buffer(program, picture(window)));
    CHECK(code(model.buffer(program, picture(window)).status()) == StatusCode::no_space);
    CHECK(service.pages() == 6 && service.desktop(model.desktop_number)->pages == 6);

    // Presenting hands a buffer over; the next one brings it back.
    CHECK(service.present(program, show(window, a.buffer)));
    CHECK(code(service.present(program, show(window, a.buffer))) == StatusCode::busy);
    CHECK(code(model.destroy_buffer(program, a.buffer)) == StatusCode::busy);
    CHECK(!Service::readable(program));
    auto present = show(window, b.buffer);
    present.serial = 2;
    CHECK(code(service.present(program, present)) == StatusCode::invalid_argument); // Never sent.
    present.serial = 1;
    present.damage_count = 2;
    present.damage[0] = {0, 0, 33, 32};
    present.damage[1] = {32, 31, 2, 1};
    CHECK(code(service.present(program, present)) == StatusCode::invalid_argument);
    present.damage[1] = {~0U, 0, 2, 1};
    CHECK(code(service.present(program, present)) == StatusCode::invalid_argument);
    present.damage[1] = {32, 31, 1, 1};
    present.damage_count = OK_WINDOW_MAX_DAMAGE + 1;
    CHECK(code(service.present(program, present)) == StatusCode::invalid_argument);
    present.damage_count = 2;
    CHECK(service.present(program, present));
    auto events = model.events(program);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_BUFFER_RELEASED);
    CHECK(events[0].window == window && events[0].values[0] == static_cast<i32>(a.buffer));
    CHECK(code(service.present(model.other, show(theirs, a.buffer))) == StatusCode::no_device);
    // Presented again before its release was read: nothing stale is reported.
    CHECK(service.present(program, show(window, a.buffer)) && service.present(program, show(window, b.buffer)));
    CHECK(service.present(program, show(window, a.buffer)));
    events = model.events(program);
    CHECK(events.size() == 1 && events[0].values[0] == static_cast<i32>(b.buffer));

    // A mapping keeps the pages and their charge past the buffer and the desktop.
    CHECK(code(service.map_buffer(program, a.offset + 4096, 4096).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, b.offset, 8193).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, b.offset, 0).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, 0, 4096).status()) == StatusCode::no_device);
    CHECK(code(service.map_buffer(program, ~u64{0}, 4096).status()) == StatusCode::no_device);
    CHECK(code(service.map_buffer(model.other, b.offset, 4096).status()) == StatusCode::no_device);
    auto* mapped = service.map_buffer(program, b.offset, 8192).value();
    Service::duplicate_mapping(*mapped);
    CHECK(model.destroy_buffer(program, b.buffer) && service.pages() == 6);
    model.unmap(*mapped);
    CHECK(service.pages() == 6 && model.end(model.manager, model.desktop_number) && service.pages() == 2);
    CHECK(model.records == 1);
    model.unmap(*mapped);
    CHECK(service.pages() == 0 && model.records == 0);

    // Memory: one desktop's share, and what is kept for the login screen.
    Connection users[3], greeter;
    for (u32 i = 0; i < 3; ++i)
    {
        CHECK(service.open(users[i], 10 + i, nullptr));
        const u32 desktop = model.desktop(model.manager, 10 + i);
        CHECK(service.connect(users[i], 10 + i, role(OK_WINDOW_ROLE_PROGRAM, desktop)));
        CHECK(model.window(users[i], toplevel()));
    }
    const auto pages = [&](Connection& connection, u32 count)
    { return model.buffer(connection, picture(connection.windows->number, 1024, count)).status(); };
    CHECK(code(pages(users[0], 401)) == StatusCode::no_space && pages(users[0], 400) && pages(users[1], 400));
    CHECK(code(pages(users[2], 101)) == StatusCode::no_space && pages(users[2], 100));
    CHECK(code(pages(users[2], 1)) == StatusCode::no_space && service.pages() == 900);
    CHECK(service.open(greeter, 0, nullptr));
    const u32 login = model.desktop(model.manager, 0, OK_WINDOW_DESKTOP_GREETER);
    CHECK(service.connect(greeter, 0, role(OK_WINDOW_ROLE_PROGRAM, login)) && model.window(greeter, toplevel()));
    CHECK(pages(greeter, 100) && code(pages(greeter, 1)) == StatusCode::no_space);
    model.close(users[0]);
    CHECK(service.pages() == 600);

    // Numbers wrap inside what an mmap offset can name, past the ones in use.
    greeter.last_buffer = last_buffer_number - 1;
    model.close(users[1]);
    const u32 window_number = greeter.windows->number;
    const auto last = model.buffer(greeter, picture(window_number)).value();
    CHECK(last.buffer == last_buffer_number && last.offset < u64{1} << 44);
    CHECK(model.buffer(greeter, picture(window_number)).value().buffer == 2); // 1 is the login screen's first.
    model.close(users[2]);
    model.close(greeter);
    CHECK(service.pages() == 0 && model.records == 0);
}

// Random requests from several programs. After each one the counts, charges and
// links must agree with what the lists hold.
void random_requests(u32 seed)
{
    std::mt19937 random(seed);
    const auto below = [&](u32 bound) { return static_cast<u32>(random() % bound); };
    Model model;
    auto& service = model.service;
    Connection manager;
    CHECK(service.open(manager, 0, nullptr) && service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
    std::vector<std::unique_ptr<Connection>> programs;
    std::vector<u32> desktops;
    std::vector<Buffer*> mappings;
    const auto any_window = [&](const Connection& connection)
    {
        const auto* window = connection.windows;
        for (u32 skip = below(connection.window_count + 1); window && window->next && skip; --skip)
        {
            window = window->next;
        }
        return window ? window->number : below(3);
    };
    const auto any_buffer = [&](const Connection& connection, u32 number)
    {
        for (const auto* window = connection.windows; window; window = window->next)
        {
            const auto* buffer = window->buffers[below(OK_WINDOW_MAX_BUFFERS)];
            if (window->number == number && buffer)
            {
                return buffer->number;
            }
        }
        return below(5);
    };
    for (u32 step = 0; step < 6000; ++step)
    {
        const u32 what = below(100);
        if (what < 2 && desktops.size() < OK_WINDOW_MAX_DESKTOPS - 1)
        {
            desktops.push_back(model.desktop(manager, 1000));
        }
        else if (what == 2 && desktops.size() > 1)
        {
            const u32 at = below(static_cast<u32>(desktops.size()));
            CHECK(model.end(manager, desktops[at]));
            desktops.erase(desktops.begin() + at);
        }
        else if (what < 8 && !desktops.empty() && programs.size() < 40)
        {
            programs.push_back(std::make_unique<Connection>());
            CHECK(service.open(*programs.back(), 1000, nullptr));
            CHECK(service.connect(
                *programs.back(),
                1000,
                role(OK_WINDOW_ROLE_PROGRAM, desktops[below(static_cast<u32>(desktops.size()))])
            ));
        }
        else if (what < 11 && !programs.empty())
        {
            const u32 at = below(static_cast<u32>(programs.size()));
            model.close(*programs[at]);
            programs.erase(programs.begin() + at);
        }
        else if (what < 18 && !mappings.empty())
        {
            const u32 at = below(static_cast<u32>(mappings.size()));
            model.unmap(*mappings[at]);
            mappings.erase(mappings.begin() + at);
        }
        else if (!programs.empty())
        {
            auto& program = *programs[below(static_cast<u32>(programs.size()))];
            const u32 window = any_window(program);
            const u32 buffer = any_buffer(program, window);
            switch (below(12))
            {
                case 0:
                case 1:
                    static_cast<void>(model.window(program, toplevel(1 + below(300), 1 + below(300))));
                    break;
                case 2:
                case 3:
                    static_cast<void>(model.window(program, popup(window)));
                    break;
                case 4:
                    static_cast<void>(model.destroy_window(program, window));
                    break;
                case 5:
                case 6:
                    static_cast<void>(model.buffer(program, picture(window, 1 + below(600), 1 + below(60))));
                    break;
                case 7:
                    static_cast<void>(model.destroy_buffer(program, buffer));
                    break;
                case 8:
                case 9:
                    static_cast<void>(service.present(program, show(window, buffer)));
                    break;
                case 10:
                    if (auto mapped = service.map_buffer(program, u64{buffer} << buffer_offset_shift, 1))
                    {
                        mappings.push_back(mapped.value());
                    }
                    break;
                default:
                    static_cast<void>(below(2) ? service.dismiss(window) : service.resize(window, 5, 5));
                    static_cast<void>(service.ask_close(window));
                    static_cast<void>(model.events(program));
                    CHECK(!Service::readable(program));
            }
        }
        usize pages = 0;
        std::set<const Buffer*> live;
        for (const u32 number : desktops)
        {
            const auto& desktop = *service.desktop(number);
            u32 connections = 0;
            usize windows = 0;
            for (const auto& program : programs)
            {
                connections += program->desktop == &desktop;
                u32 count = 0;
                for (const auto* window = program->windows; window; window = window->next, ++count)
                {
                    CHECK(window->connection == program.get());
                    bool shows = !window->content;
                    for (const auto* buffer : window->buffers)
                    {
                        shows |= buffer && buffer == window->content;
                        CHECK(!buffer || (buffer->state == BufferState::content) == (buffer == window->content));
                        if (buffer)
                        {
                            live.insert(buffer);
                        }
                    }
                    CHECK(shows && (!window->dismissed || !window->content));
                }
                CHECK(count == program->window_count);
                windows += program->desktop == &desktop ? count : 0;
            }
            CHECK(connections == desktop.connections && windows == desktop.windows);
            // A popup is above its parent, and nothing foreign is between.
            const Window* root = nullptr;
            std::set<const Window*> roots, seen;
            for (const auto* window = desktop.bottom; window; window = window->above)
            {
                const auto* top = window;
                while (top->parent)
                {
                    top = top->parent;
                }
                CHECK(!window->parent || seen.contains(window->parent));
                CHECK(top == root || roots.insert(top).second);
                root = top;
                seen.insert(window);
            }
            CHECK(seen.size() == windows && desktop.pages <= 400);
        }
        live.insert(mappings.begin(), mappings.end());
        for (const auto* buffer : live)
        {
            pages += buffer->pages;
        }
        CHECK(pages == service.pages() && pages <= 900);
    }
    for (auto& program : programs)
    {
        model.close(*program);
    }
    for (auto* buffer : mappings)
    {
        model.unmap(*buffer);
    }
    CHECK(model.records == 0 && service.pages() == 0);
}

// ---- The node --------------------------------------------------------------------

struct Machine
{
    static constexpr usize page = 4096, pages = 4096;
    std::unique_ptr<std::byte[]> ram{new (std::align_val_t{page * 16}) std::byte[pages * page]};
    memory::FrameMetadataStorage<pages> metadata;
    memory::FrameAllocator frames;
    memory::SlabAllocator slab;
    fs::ModuleFileTable& table{fs::kernel_module_files};
    u16 node{};

    Machine()
    {
        const memory::MemoryRegion region{reinterpret_cast<uptr>(ram.get()), pages * page, memory::RegionType::usable};
        CHECK(code(start_service()) == StatusCode::not_initialized);
        CHECK(frames.initialize({&region, 1}, page, metadata.bytes) && slab.initialize(frames, 512, 0));
        CHECK(native_module_loader().module_memory().bind(frames, &slab, 0));
        CHECK(start_service() && code(start_service()) == StatusCode::already_exists);
        node = *table.find_node(-1, "windows");
        const auto view = table.node(node);
        CHECK(view.major == fs::window_major && view.minor == fs::window_minor && view.mode == 0666);
    }

    ~Machine()
    {
        ::operator delete[](ram.release(), std::align_val_t{page * 16});
    }

    [[nodiscard]] usize free() const
    {
        return frames.free_frames() + slab.page_account().used();
    }
};

struct Program
{
    Machine& machine;
    ModuleCall call{};
    ModuleFile* file{};

    Program(Machine& from, u32 uid)
        : machine(from)
    {
        call.euid = uid;
        auto handle = machine.table.open_node(machine.node, 2, call);
        CHECK(handle);
        file = machine.table.acquire(handle.value()).value();
        CHECK(machine.table.put(handle.value()));
    }

    void close()
    {
        CHECK(machine.table.put(file));
    }

    template <typename Record>
    i64 operator()(u32 command, Record& record)
    {
        return file->operations->ioctl(*file, call, command, reinterpret_cast<uptr>(&record));
    }

    i64 number(u32 command, uptr value)
    {
        return file->operations->ioctl(*file, call, command, value);
    }

    i64 read(ok_window_event* events, usize bytes)
    {
        u64 position = 0;
        return file->operations->read(*file, call, reinterpret_cast<uptr>(events), bytes, position);
    }

    u32 poll()
    {
        return file->operations->poll(*file, nullptr);
    }
};

void through_the_node(Machine& machine)
{
    const usize free_before = machine.free();
    Program manager(machine, 0), program(machine, 1000);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    connect.size = 8;
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == -OK_EINVAL);
    CHECK(manager.number(OK_WINDOW_IOC_CONNECT, 0) == -OK_EFAULT && manager.number(1, 0) == -OK_ENOTTY);
    connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == -OK_EPERM && manager(OK_WINDOW_IOC_CONNECT, connect) == 0);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    // An answer that cannot be stored leaves nothing behind.
    stores_until_fault = 0;
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == -OK_EFAULT);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, 1) == -OK_ENXIO);
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == 0 && program.poll() == 0);

    ok_window_event events[4]{};
    CHECK(program.read(events, sizeof(events)) == -OK_EAGAIN && program.read(events, 47) == -OK_EINVAL);
    auto window = toplevel();
    stores_until_fault = 0;
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, window) == -OK_EFAULT);
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0 && program.poll() == module_poll_in);
    CHECK(program.read(nullptr, sizeof(events)) == -OK_EFAULT);
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].window == window.window);

    // 1280 x 800: more data pages than one table page names.
    const usize before_buffer = machine.free();
    auto buffer = picture(window.window, 1280, 800);
    stores_until_fault = 0;
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == -OK_EFAULT && machine.free() == before_buffer);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0 && buffer.length == 1280 * 800 * 4);
    auto big = picture(window.window, 1280, 801);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, big) == -OK_ENOSPC); // A quarter of the memory.

    ModuleMapping mapping{};
    auto& operations = *program.file->operations;
    CHECK(
        operations.mmap(*program.file, program.call, {buffer.offset, buffer.length + 1, 3, 1}, mapping) == -OK_EINVAL
    );
    CHECK(operations.mmap(*program.file, program.call, {buffer.offset, buffer.length, 3, 1}, mapping) == 0);
    std::set<uptr> frames;
    for (u64 page = 0; page < buffer.length / Machine::page; ++page)
    {
        ModuleFault fault{};
        CHECK(operations.fault(*program.file, mapping.object, page, fault) == 0);
        const auto* bytes = reinterpret_cast<const std::byte*>(fault.frame.address);
        CHECK(bytes[0] == std::byte{} && std::memcmp(bytes, bytes + 1, Machine::page - 1) == 0);
        std::memset(reinterpret_cast<void*>(fault.frame.address), 0xa5, Machine::page);
        frames.insert(fault.frame.address);
    }
    ModuleFault past{};
    CHECK(operations.fault(*program.file, mapping.object, 1000, past) == -OK_EFAULT && frames.size() == 1000);
    operations.map_open(*program.file, mapping.object);
    auto present = show(window.window, buffer.buffer);
    CHECK(program(OK_WINDOW_IOC_PRESENT, present) == 0 && program(OK_WINDOW_IOC_PRESENT, present) == -OK_EBUSY);

    // The desktop ends under the program; its reader is woken and told.
    const usize woken = wakes;
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0 && wakes == woken + 1);
    CHECK(program.poll() == (module_poll_in | module_poll_hup));
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_DESKTOP_ENDED);
    CHECK(program.poll() == module_poll_hup && program.read(events, sizeof(events)) == -OK_ENXIO);
    CHECK(machine.free() < free_before - 1000); // Still mapped, twice.
    operations.map_close(*program.file, mapping.object);
    CHECK(machine.free() < free_before - 1000);
    operations.map_close(*program.file, mapping.object);
    program.close();
    manager.close();
    CHECK(machine.free() == free_before);

    // Memory runs out in the middle of a buffer: all of it comes back.
    Program second(machine, 0), user(machine, 7);
    connect = role(OK_WINDOW_ROLE_MANAGER);
    desktop.uid = 7;
    CHECK(second(OK_WINDOW_IOC_CONNECT, connect) == 0 && second(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    CHECK(user(OK_WINDOW_IOC_CONNECT, connect) == 0 && user(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
    memory::ChargeAccount hog;
    std::vector<memory::PhysicalFrame> taken;
    while (machine.frames.free_frames() > 600)
    {
        taken.push_back(machine.frames.allocate(hog).value());
    }
    const usize low = machine.free();
    buffer = picture(window.window, 1280, 800);
    CHECK(user(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == -OK_ENOMEM && machine.free() == low);
    for (const auto frame : taken)
    {
        CHECK(machine.frames.release(frame, hog));
    }
    CHECK(user(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
    user.close();
    second.close();
    CHECK(machine.free() == free_before);
}

#if defined(OK_HOSTED_LOCK_MODEL)
// CPUs on one desktop: each opens, draws and closes while one ends and makes
// the desktop, so records are retired while others are read.
void race(Machine& machine)
{
    const usize free_before = machine.free();
    Program manager(machine, 0);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0);
    std::atomic<u32> desktop{};
    std::atomic<bool> stop{};
    std::atomic<usize> presents{};
    test::race(
        4,
        [&](unsigned cpu)
        {
            if (cpu == 1)
            {
                for (u32 round = 0; round < 300; ++round)
                {
                    auto record = sized<ok_window_desktop>();
                    record.uid = 5;
                    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, record) == 0);
                    desktop = record.desktop;
                    const usize seen = presents;
                    while (presents < seen + 5)
                    {
                        std::this_thread::yield();
                    }
                    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, record.desktop) == 0);
                }
                stop = true;
                return;
            }
            while (!stop)
            {
                Program program(machine, 5);
                auto join = role(OK_WINDOW_ROLE_PROGRAM, desktop);
                auto window = toplevel();
                if (program(OK_WINDOW_IOC_CONNECT, join) == 0 && program(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0)
                {
                    for (u32 i = 0; i < 4; ++i)
                    {
                        auto buffer = picture(window.window, 64, 64);
                        ModuleMapping mapping{};
                        if (program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) != 0)
                        {
                            break;
                        }
                        auto& operations = *program.file->operations;
                        const bool mapped =
                            operations.mmap(*program.file, program.call, {buffer.offset, 4096, 3, 1}, mapping) == 0;
                        auto present = show(window.window, buffer.buffer);
                        presents += program(OK_WINDOW_IOC_PRESENT, present) == 0;
                        if (mapped)
                        {
                            ModuleFault fault{};
                            CHECK(operations.fault(*program.file, mapping.object, 0, fault) == 0);
                            operations.map_close(*program.file, mapping.object);
                        }
                    }
                    ok_window_event events[2]{};
                    const auto got = program.read(events, sizeof(events));
                    CHECK(got > 0 || got == -OK_EAGAIN || got == -OK_ENXIO);
                }
                program.close();
            }
        }
    );
    manager.close();
    CHECK(machine.free() == free_before && test::lock_violations() == 0);
}
#endif
} // namespace

int main()
{
    CHECK(constant_service.pages() == 0);
    static_assert(sizeof(ok_window_connect) == 32 && sizeof(ok_window_desktop) == 16 && sizeof(ok_window_create) == 48);
    static_assert(sizeof(ok_window_set) == 544 && sizeof(ok_window_buffer) == 48 && sizeof(ok_window_present) == 288);
    static_assert(sizeof(ok_window_event) == 48 && offsetof(ok_window_buffer, length) == 32);
    roles_and_desktops();
    windows();
    buffers();
    for (u32 seed = 1; seed <= 20; ++seed)
    {
        random_requests(seed);
    }
    auto machine = std::make_unique<Machine>();
    through_the_node(*machine);
#if defined(OK_HOSTED_LOCK_MODEL)
    race(*machine);
#endif
    std::printf("WINDOW_SERVICE_MODEL_PASS checks=%zu guest=0\n", checks.load());
    return 0;
}
