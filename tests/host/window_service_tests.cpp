// The window service (docs/modules/window-service.md). First its state alone:
// roles, desktops, stacking, limits, buffer ownership, events, and random
// request sequences checked against the service's invariants. Then the node:
// the module file table, real page runs and the lock, with a user copy that is
// a memcpy, and, in the race build, threads as CPUs. scope=model: no trap and
// no page table; the ObfuscationOS guest probe is the execution check.
#include "ok/arch/clock.hpp"
#include "ok/core/entry.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/display/seat.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/rcu_state.hpp"
#include "ok/uapi/syscall.h"
#include "ok/user/module_mappings.hpp"
#include "ok/window/input.hpp"
#include "ok/window/node.hpp"
#include "ok/window/service.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include <utility>
#include <vector>
#if defined(OK_HOSTED_LOCK_MODEL)
#include "hosted_race.hpp"

#include <barrier>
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

static std::atomic<usize> fill_checkpoints{}, discard_checkpoints{};

void ok::smp::detail::rcu_checkpoint(const char* site)
{
    if (std::strcmp(site, "fill_buffer") == 0)
    {
        ++fill_checkpoints;
    }
    if (std::strcmp(site, "discard_buffer") == 0)
    {
        ++discard_checkpoints;
    }
}

namespace
{
std::atomic<usize> wakes{};
std::atomic<int> stores_until_fault{-1};
uptr read_only_record{};
ModuleFile* revoking_file{};
bool defer_zap{};
uptr replacement_page{};
u64 now_ns{};
Connection* wake_peer{};
std::function<void()> during_copy{};

// Each owner maps one page. Record which translations survive a zap.
struct Translations
{
    std::set<const void*> installed{};
    std::set<uptr> quiesced{};

    usize pages_in_use{};
    bool fail_growth{};

    void* allocate_page()
    {
        if (fail_growth)
        {
            return nullptr;
        }
        ++pages_in_use;
        return ::operator new(arch::execution::page_size);
    }

    void release_page(void* page)
    {
        --pages_in_use;
        ::operator delete(page);
    }

    uptr clear(const void* owner, uptr, usize)
    {
        installed.erase(owner);
        return reinterpret_cast<uptr>(owner);
    }

    Status insert(const void* owner, const arch::execution::PageMapping&)
    {
        installed.insert(owner);
        return {};
    }

    void quiesce(uptr root)
    {
        quiesced.insert(root);
    }

    Status reference(ModuleFile* file)
    {
        return fs::kernel_module_files.reference(file);
    }

    Status put(ModuleFile* file)
    {
        return fs::kernel_module_files.put(file);
    }
};

user::ModuleMappingTable<Translations> areas;
} // namespace

namespace ok::user::native
{
Status zap_module_file_mappings(const ModuleFile* file)
{
    if (std::exchange(defer_zap, false))
    {
        return Status::busy("translation still live");
    }
    ModuleFault fault{};
    void* object = nullptr;
    for (usize slot = 0; slot < user::module_mapping_pages * user::module_mapping_chunk && !object; ++slot)
    {
        const auto area = areas.area(slot);
        object = area && area->file == file ? area->object : nullptr;
    }
    if (!object)
    {
        return Status::success(); // Its last picture was unmapped before.
    }
    CHECK(file == revoking_file && file->operations->fault(*revoking_file, object, 0, fault) == 0);
    replacement_page = fault.frame.address;
    const auto* bytes = reinterpret_cast<const std::byte*>(replacement_page);
    CHECK(bytes[0] == std::byte{} && !std::memcmp(bytes, bytes + 1, 4095));
    auto result = areas.zap_file(file);
    CHECK(result && result.value() == 2);
    return result.status();
}
} // namespace ok::user::native

namespace ok
{
NativeModuleLoader& native_module_loader()
{
    static NativeModuleLoader loader;
    return loader;
}

Status display::settle_rescue_console(bool)
{
    return {};
}

display::Seat& display::seat()
{
    static display::Seat seat;
    return seat;
}

Result<u64> arch::monotonic_nanoseconds()
{
    return now_ns;
}

void native_module_file_wake(ModuleFile*)
{
    // The whole batch has been collected before the first callback.
    CHECK(!wake_peer || !wake_peer->wake);
    ++wakes;
}

bool native_module_user_range(const ModuleCall&, uptr address, usize, bool write)
{
    return address && (!write || address != read_only_record);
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
    if (during_copy)
    {
        auto callback = std::exchange(during_copy, {});
        callback();
    }
    if (!to || to == read_only_record || (stores_until_fault >= 0 && stores_until_fault-- == 0))
    {
        return Status::fault("null");
    }
    std::memcpy(reinterpret_cast<void*>(to), from, size);
    return Status::success();
}
} // namespace ok

namespace
{
static_assert(requires(fs::BootArchive archive) { ok_start_userland(archive); });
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
    std::vector<std::unique_ptr<WindowIndex>> indexes{};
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
        service.refund_pages(retired);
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
        Retired retired{};
        ++records;
        if (auto status = service.attach_buffer(connection, request, *record); !status)
        {
            service.cancel_buffer(*record.release(), retired);
            collect(retired);
            return status;
        }
        CHECK(service.finish_buffer(connection, *record, true, retired) && !retired.buffers);
        static_cast<void>(record.release());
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
        indexes.push_back(std::make_unique<WindowIndex>());
        CHECK(service.create_desktop(manager, record, *indexes.back()));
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

    WindowIndex spare{};
    auto request = sized<ok_window_desktop>();
    CHECK(code(service.create_desktop(manager, request, spare)) == StatusCode::permission);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::permission);
    CHECK(code(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER, 1))) == StatusCode::invalid_argument);
    auto wrong = role(OK_WINDOW_ROLE_MANAGER);
    wrong.version = 2;
    CHECK(code(service.connect(manager, 0, wrong)) == StatusCode::unsupported);
    wrong = role(OK_WINDOW_ROLE_MANAGER);
    wrong.reserved[3] = 1;
    CHECK(code(service.connect(manager, 0, wrong)) == StatusCode::invalid_argument);
    CHECK(code(service.connect(manager, 0, role(9))) == StatusCode::invalid_argument);
    CHECK(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
    CHECK(code(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::busy);
    CHECK(code(service.connect(second, 0, role(OK_WINDOW_ROLE_MANAGER))) == StatusCode::busy);

    const u32 home = model.desktop(manager, 1000);
    request.flags = 2;
    CHECK(code(service.create_desktop(manager, request, spare)) == StatusCode::invalid_argument);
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
    CHECK(code(service.create_desktop(manager, request, spare)) == StatusCode::no_space);
    numbers.insert(model.desktop(manager, 0, OK_WINDOW_DESKTOP_GREETER));
    request.flags = OK_WINDOW_DESKTOP_GREETER;
    CHECK(code(service.create_desktop(manager, request, spare)) == StatusCode::busy);
    CHECK(numbers.size() == OK_WINDOW_MAX_DESKTOPS && !numbers.contains(0));

    CHECK(service.show_desktop(manager, home) && service.shown() == home);
    CHECK(code(service.show_desktop(manager, 999)) == StatusCode::no_device && service.shown() == home);
    CHECK(code(service.show_desktop(alice, home)) == StatusCode::permission);
    CHECK(code(model.end(alice, home)) == StatusCode::permission);

    // Ending one takes its windows and tells its programs, once.
    CHECK(model.window(alice, toplevel()));
    service.take_wakes([](Connection&) {});
    CHECK(model.end(manager, home) && service.shown() == 0 && model.records == 0 && !service.desktop(home));
    usize woken = 0;
    service.take_wakes(
        [&](Connection& connection)
        {
            CHECK(&connection == &alice);
            ++woken;
        }
    );
    service.take_wakes([](Connection&) { CHECK(false); });
    CHECK(woken == 1);
    CHECK(service.readable(alice));
    const auto events = model.events(alice);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_DESKTOP_ENDED && events[0].window == 0);
    CHECK(!service.readable(alice));
    CHECK(code(model.window(alice, toplevel()).status()) == StatusCode::no_device);
    CHECK(code(service.connect(alice, 1000, role(OK_WINDOW_ROLE_PROGRAM, home))) == StatusCode::no_device);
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
        auto join = role(OK_WINDOW_ROLE_PROGRAM, desktop_number);
        CHECK(service.connect(program, 1000, join));
        CHECK(service.connect(other, 1000, join));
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
    wrong.kind = ~0U;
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
    set.fields = 32;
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
    while (made < OK_WINDOW_MAX_PROGRAM_WINDOWS)
    {
        programs.push_back(std::make_unique<Connection>());
        CHECK(service.open(*programs.back(), 1000, nullptr));
        CHECK(service.connect(*programs.back(), 1000, role(OK_WINDOW_ROLE_PROGRAM, model.desktop_number)));
        for (u32 i = 0; i < OK_WINDOW_MAX_WINDOWS && made < OK_WINDOW_MAX_PROGRAM_WINDOWS; ++i, ++made)
        {
            CHECK(model.window(*programs.back(), toplevel()));
        }
        if (made < OK_WINDOW_MAX_PROGRAM_WINDOWS)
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
    wrong.flags = 2;
    CHECK(code(model.buffer(program, wrong).status()) == StatusCode::invalid_argument);
    wrong = picture(window);
    wrong.format = 3;
    CHECK(code(model.buffer(program, wrong).status()) == StatusCode::invalid_argument);
    CHECK(code(model.buffer(program, picture(theirs)).status()) == StatusCode::no_device);

    const auto a = model.buffer(program, picture(window)).value();
    const auto b = model.buffer(program, picture(window, 33, 32)).value();
    CHECK(a.pitch == 256 && a.length == 8192 && a.offset == u64{a.buffer} << buffer_offset_shift);
    CHECK(b.pitch == 132 && b.length == 8192 && b.buffer != a.buffer && service.pages() == 6);
    CHECK(model.buffer(program, picture(window)));
    CHECK(code(model.buffer(program, picture(window)).status()) == StatusCode::no_space);
    CHECK(service.pages() == 9 && service.desktop(model.desktop_number)->pages == 9);

    // Presenting hands a buffer over; the next one brings it back.
    CHECK(service.present(program, show(window, a.buffer)));
    CHECK(code(service.present(program, show(window, a.buffer))) == StatusCode::busy);
    CHECK(code(model.destroy_buffer(program, a.buffer)) == StatusCode::busy);
    CHECK(!service.readable(program));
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
    CHECK(code(service.map_buffer(program, a.offset + 1, 4096, true).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, b.offset, 8193, true).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, b.offset, 0, true).status()) == StatusCode::invalid_argument);
    CHECK(code(service.map_buffer(program, 0, 4096, true).status()) == StatusCode::no_device);
    CHECK(code(service.map_buffer(program, ~u64{0}, 4096, true).status()) == StatusCode::no_device);
    CHECK(code(service.map_buffer(model.other, b.offset, 4096, true).status()) == StatusCode::no_device);
    auto* mapped = service.map_buffer(program, b.offset, 8192, true).value();
    Service::duplicate_mapping(*mapped);
    CHECK(model.destroy_buffer(program, b.buffer) && service.pages() == 9);
    model.unmap(*mapped);
    CHECK(service.pages() == 9 && model.end(model.manager, model.desktop_number) && service.pages() == 3);
    CHECK(model.records == 1);
    model.unmap(*mapped);
    CHECK(service.pages() == 0 && model.records == 0);

    // Memory: one desktop's share, and what is kept for the login screen.
    service.limit({1000, 1600, 100});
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
    CHECK(code(pages(users[0], 400)) == StatusCode::overflow && pages(users[0], 399) && pages(users[1], 399));
    CHECK(code(pages(users[2], 100)) == StatusCode::no_space && pages(users[2], 99));
    CHECK(code(pages(users[2], 1)) == StatusCode::no_space && service.pages() == 900);
    // Another CPU may try to spend the charge before the node frees the pages.
    Retired waiting{};
    CHECK(service.destroy_buffer(users[2], users[2].windows->buffers[0]->number, waiting));
    CHECK(waiting.buffers && code(pages(users[2], 99)) == StatusCode::no_space && service.pages() == 900);
    model.collect(waiting);
    Buffer* cancelled = new Buffer{};
    ++model.records;
    auto request = picture(users[2].windows->number, 1024, 99);
    CHECK(service.pages() == 800 && service.reserve_buffer(users[2], request, *cancelled));
    service.cancel_buffer(*cancelled, waiting);
    CHECK(code(pages(users[2], 99)) == StatusCode::no_space && service.pages() == 900);
    model.collect(waiting);
    CHECK(service.pages() == 800 && pages(users[2], 99));
    CHECK(service.open(greeter, 0, nullptr));
    const u32 login = model.desktop(model.manager, 0, OK_WINDOW_DESKTOP_GREETER);
    CHECK(service.connect(greeter, 0, role(OK_WINDOW_ROLE_PROGRAM, login)) && model.window(greeter, toplevel()));
    CHECK(pages(greeter, 99) && code(pages(greeter, 1)) == StatusCode::no_space);
    model.close(users[0]);
    CHECK(service.pages() == 600);

    // Numbers wrap inside what an mmap offset can name, past the ones in use.
    greeter.last_buffer = last_buffer_number - 1;
    model.close(users[1]);
    const u32 window_number = greeter.windows->number;
    const auto last = model.buffer(greeter, picture(window_number)).value();
    CHECK(last.buffer == last_buffer_number && last.offset <= ~u32{0} && last.offset % 4096 == 0);
    CHECK(model.buffer(greeter, picture(window_number)).value().buffer == 2); // 1 is the login screen's first.
    model.close(users[2]);
    model.close(greeter);
    CHECK(service.pages() == 0 && model.records == 0);
}

// ---- Input, focus, the frame and the lock ---------------------------------------

constexpr u32 left_button = OK_INPUT_BTN_LEFT;
constexpr u32 key_shift = 42;

Status snapshot(
    Service& service,
    const Connection& compositor,
    ok_window_scene& scene,
    std::span<ok_window_scene_window> windows
)
{
    SceneWindows storage{};
    std::vector<SceneWindows::Page> pages((windows.size() + SceneWindows::per_page - 1) / SceneWindows::per_page);
    for (usize i = 0; i < pages.size(); ++i)
    {
        storage.pages[i] = &pages[i];
    }
    scene.capacity = static_cast<u32>(windows.size());
    u64 generation{};
    auto status = service.take_scene(compositor, scene, storage, generation);
    if (status)
    {
        for (usize i = 0; i < scene.count; ++i)
        {
            windows[i] = storage[i];
        }
        service.finish_scene(compositor, scene.serial, generation, true);
    }
    return status;
}

struct Desk : Session
{
    static constexpr i32 title = 30, border = 4, grip = 8, button = 40;
    Connection compositor{};
    u32 greeter{};
    u32 now{1000};
    std::vector<u32> buffers_of{};

    Desk()
    {
        service.limit({8191, 4096, 2048});
        CHECK(service.open(compositor, 71, nullptr));
        CHECK(code(service.connect(compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR))) == StatusCode::permission);
        CHECK(
            code(service.connect(compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR, 1), true))
            == StatusCode::invalid_argument
        );
        CHECK(service.connect(compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true) && service.takes_input());
        CHECK(service.set_screen(compositor, screen(800, 600)));
        greeter = desktop(manager, 0, OK_WINDOW_DESKTOP_GREETER);
        CHECK(service.show_desktop(manager, desktop_number));
    }

    // The seat, the manager and both programs, unless a test closed them.
    void finish()
    {
        for (auto* connection : {&compositor, &program, &other, &manager})
        {
            if (connection->role)
            {
                close(*connection);
            }
        }
        CHECK(records == 0 && service.pages() == 0 && !service.focused() && !service.takes_input());
    }

    static ok_window_screen screen(u32 width, u32 height)
    {
        auto record = sized<ok_window_screen>();
        record.width = width;
        record.height = height;
        record.title = title;
        record.button = button;
        record.border = border;
        record.grip = grip;
        return record;
    }

    const Window& at(u32 number)
    {
        for (const auto* connection : {&program, &other, &compositor})
        {
            for (const auto* window = connection->windows; window; window = window->next)
            {
                if (window->number == number)
                {
                    return *window;
                }
            }
        }
        std::abort();
    }

    void draw(Connection& connection, u32 window, u32 width, u32 height, u32 serial = 0)
    {
        const auto old = at(window).content ? at(window).content->number : 0;
        auto next = buffer(connection, picture(window, width, height)).value();
        auto present = show(window, next.buffer);
        present.serial = serial;
        CHECK(service.present(connection, present));
        CHECK(!old || destroy_buffer(connection, old));
    }

    // Shown, at a place of its own.
    u32 shown(Connection& connection, i32 x, i32 y, u32 width = 200, u32 height = 100)
    {
        const u32 number = window(connection, toplevel(width, height)).value();
        draw(connection, number, width, height);
        const auto& made = at(number);
        go(made.x + 5, made.y - 5);
        press(left_button);
        go(x + 5, y - 5);
        release(left_button);
        now += 1000;
        CHECK(made.x == x && made.y == y);
        drain();
        return number;
    }

    // Ordinary pictures until nothing more fits.
    void fill(Connection& connection)
    {
        auto budget = sized<ok_window_budget>();
        for (u32 number = 0, count = 0; service.get_budget(connection, budget) && budget.available_pixels; ++count)
        {
            number = count % OK_WINDOW_MAX_BUFFERS ? number : window(connection, toplevel()).value();
            CHECK(buffer(connection, picture(number, 1024, budget.available_pixels / 1024)));
        }
    }

    void drain()
    {
        static_cast<void>(events(program));
        static_cast<void>(events(other));
    }

    void go(i32 x, i32 y)
    {
        service.move_pointer(x - service.pointer_x(), y - service.pointer_y(), now);
        CHECK(service.pointer_x() == x && service.pointer_y() == y);
    }

    // What the compositor sees; the scene's record in `scene`.
    ok_window_scene scene{};

    std::vector<ok_window_scene_window> look(usize room = OK_WINDOW_MAX_DESKTOP_WINDOWS)
    {
        std::vector<ok_window_scene_window> windows(room);
        scene = sized<ok_window_scene>();
        CHECK(snapshot(service, compositor, scene, windows));
        windows.resize(scene.count);
        return windows;
    }

    Status done(u32 serial, u32 milliseconds = 0)
    {
        auto record = sized<ok_window_frame>();
        record.serial = serial;
        record.milliseconds = milliseconds;
        return service.frame_done(compositor, record);
    }

    void press(u32 code)
    {
        service.key(code, true, now);
    }

    void release(u32 code)
    {
        service.key(code, false, now);
    }

    void click(i32 x, i32 y)
    {
        go(x, y);
        press(left_button);
        release(left_button);
        now += 1000;
    }

    // The events of one kind, without the others.
    std::vector<ok_window_event> only(Connection& connection, u32 type)
    {
        auto all = events(connection);
        std::erase_if(all, [&](const auto& event) { return event.type != type; });
        return all;
    }

    Status act(Connection& connection, u32 window, u32 action, u32 serial, u32 edges = 0)
    {
        auto record = sized<ok_window_action>();
        record.window = window;
        record.action = action;
        record.serial = serial;
        record.edges = edges;
        return service.act(connection, record);
    }
};

void keys_and_focus()
{
    Desk desk;
    auto& service = desk.service;
    const u32 first = desk.shown(desk.program, 100, 100);
    const u32 second = desk.shown(desk.other, 400, 100);
    CHECK(service.focused()->number == second);

    // Keys go to the focus, a release to where its press went.
    desk.press(key_shift);
    desk.press(30);
    desk.click(110, 110);
    CHECK(service.focused()->number == first);
    desk.release(30);
    desk.press(31);
    desk.release(key_shift);
    auto events = desk.events(desk.other);
    CHECK(events.size() == 5 && events[0].type == OK_WINDOW_EVENT_KEY && events[0].values[0] == 42);
    CHECK(events[0].modifiers == OK_WINDOW_MODIFIER_SHIFT && events[1].values[0] == 30 && events[1].values[1] == 1);
    CHECK(events[2].type == OK_WINDOW_EVENT_FOCUS && events[2].values[0] == 0);
    CHECK(events[3].values[0] == 30 && events[3].values[1] == 0 && events[3].serial == events[1].serial);
    CHECK(events[4].values[0] == 42 && events[4].modifiers == 0);
    events = desk.events(desk.program);
    CHECK(events.size() == 5 && events[0].type == OK_WINDOW_EVENT_FOCUS && events[0].values[0] == 1);
    CHECK(events[1].type == OK_WINDOW_EVENT_BUTTON && events[1].values[2] == 10 && events[1].values[3] == 10);
    CHECK(events[1].values[1] == 1 && events[2].values[1] == 0 && events[3].values[0] == 31);
    CHECK(events[4].type == OK_WINDOW_EVENT_POINTER && events[4].values[2] == 1);
    desk.release(31);

    // The locks stay on; a second press of a held key and a stray release are nothing.
    desk.press(58);
    desk.press(58);
    desk.release(58);
    desk.release(99);
    desk.press(30);
    desk.release(30);
    desk.press(58);
    desk.release(58);
    events = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(events.size() == 7 && events[3].modifiers == OK_WINDOW_MODIFIER_CAPS_LOCK && events[5].modifiers == 0);

    // A full queue: what is there stays, then SYNC_LOST, then new keys again.
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    desk.press(29);
    events = desk.events(desk.program);
    CHECK(events.size() == OK_WINDOW_MAX_QUEUED + 1 && events.back().type == OK_WINDOW_EVENT_SYNC_LOST);
    CHECK(events.back().window == first && events.back().modifiers == 0 && !desk.program.last_serial);
    desk.press(29); // A repeat of the lost press.
    CHECK(!service.readable(desk.program));
    desk.release(29);
    CHECK(desk.events(desk.program).empty());
    desk.press(29);
    desk.release(29);
    CHECK(desk.events(desk.program).size() == 2);

    // Too many keys at once: the last ones do nothing, and nothing stays down.
    for (u32 key = 0; key < pressed_capacity + 8; ++key)
    {
        desk.press(200 + key);
    }
    for (u32 key = 0; key < pressed_capacity + 8; ++key)
    {
        desk.release(200 + key);
    }
    CHECK(desk.events(desk.program).size() == 2 * pressed_capacity);

    // A new window takes the focus, unless the user pressed something meanwhile.
    const u32 third = desk.window(desk.other, toplevel(50, 50)).value();
    desk.draw(desk.other, third, 50, 50);
    CHECK(service.focused()->number == third);
    const u32 slow = desk.window(desk.program, toplevel(50, 50)).value();
    desk.press(30);
    desk.release(30);
    desk.draw(desk.program, slow, 50, 50);
    CHECK(service.focused()->number == third);
    CHECK((desk.stacking(desk.desktop_number) == std::vector<u32>{second, first, slow, third}));

    // Only the receiver of the newest press may come to the front with it.
    desk.drain();
    desk.press(30);
    const u32 serial = desk.events(desk.other).back().serial;
    CHECK(code(desk.act(desk.program, first, OK_WINDOW_ACTION_ACTIVATE, serial)) == StatusCode::permission);
    CHECK(code(desk.act(desk.other, second, OK_WINDOW_ACTION_ACTIVATE, serial - 1)) == StatusCode::permission);
    CHECK(code(desk.act(desk.other, second, OK_WINDOW_ACTION_ACTIVATE, 0)) == StatusCode::permission);
    CHECK(code(desk.act(desk.other, first, OK_WINDOW_ACTION_ACTIVATE, serial)) == StatusCode::no_device);
    CHECK(code(desk.act(desk.other, second, 9, serial)) == StatusCode::invalid_argument);
    CHECK(code(desk.act(desk.other, second, OK_WINDOW_ACTION_ACTIVATE, serial, 1)) == StatusCode::invalid_argument);
    CHECK(desk.act(desk.other, second, OK_WINDOW_ACTION_ACTIVATE, serial) && service.focused()->number == second);
    CHECK((desk.stacking(desk.desktop_number) == std::vector<u32>{first, slow, third, second}));
    desk.release(30);

    // The focus falls to the next one on top when its window goes or is minimized.
    CHECK(desk.destroy_window(desk.other, second) && service.focused()->number == third);
    auto set = sized<ok_window_set>();
    set.window = third;
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MINIMIZED;
    CHECK(service.set_window(desk.other, set) && service.focused()->number == slow);
    set.state = 0;
    CHECK(service.set_window(desk.other, set) && service.focused()->number == slow);
    CHECK(desk.stacking(desk.desktop_number).back() == slow);
    set.state = OK_WINDOW_STATE_MINIMIZED;
    CHECK(service.set_window(desk.other, set));
    desk.close(desk.program);
    desk.program.role = 0;
    CHECK(!service.focused() && desk.records == 2);
    set.state = 0;
    CHECK(service.set_window(desk.other, set) && service.focused()->number == third);
    desk.finish();
}

void retired_and_minimized()
{
    Desk desk;
    auto& service = desk.service;
    const auto first = desk.shown(desk.program, 100, 100);
    const auto second = desk.window(desk.program, toplevel()).value();
    auto set = sized<ok_window_set>();
    set.window = second;
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MINIMIZED;
    CHECK(service.set_window(desk.program, set));
    desk.draw(desk.program, second, 120, 60);
    CHECK(desk.at(second).state == OK_WINDOW_STATE_MINIMIZED && service.focused()->number == first);
    CHECK(desk.look().size() == 1);
    desk.drain();
    desk.press(30);
    desk.release(30);
    set.state = 0;
    CHECK(service.set_window(desk.program, set));
    desk.click(70, 70);
    CHECK(service.focused()->number == second);
    desk.press(31);
    desk.release(31);
    desk.press(key_shift);
    CHECK(desk.destroy_window(desk.program, second));
    const auto keys = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(keys.size() == 2 && keys[0].values[0] == 30 && keys[0].values[1] && !keys[1].values[1]);
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    CHECK(desk.events(desk.program).back().type == OK_WINDOW_EVENT_SYNC_LOST);
    desk.press(key_shift);
    desk.press(32);
    const auto after = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(after.size() == 1 && !after[0].modifiers && after[0].values[0] == 32);
    desk.release(key_shift);
    desk.release(32);
    CHECK(service.readable(desk.program) && desk.destroy_window(desk.program, first));
    CHECK(!service.readable(desk.program) && desk.events(desk.program).empty());
    desk.finish();
}

void grabs_and_buttons()
{
    Desk desk;
    auto& service = desk.service;
    for (const u32 width : {24U, 48U, 88U})
    {
        // The incomplete cell at the left of the title is draggable.
        const u32 window = desk.shown(desk.program, 100, 100, width, 80);
        CHECK(desk.at(window).state == 0 && !desk.at(window).close_unread);
        CHECK(desk.destroy_window(desk.program, window));
    }
    const auto window = desk.shown(desk.program, 100, 100);
    desk.go(110, 110);
    desk.press(left_button);
    const auto serial = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).at(0).serial;
    static_cast<void>(desk.look());
    CHECK(!service.readable(desk.compositor));
    CHECK(desk.act(desk.program, window, OK_WINDOW_ACTION_RESIZE, serial, OK_WINDOW_EDGE_RIGHT));
    CHECK(service.readable(desk.compositor) && desk.look().size() == 1);
    CHECK(desk.scene.cursor == OK_WINDOW_CURSOR_HORIZONTAL);
    desk.release(left_button);
    desk.drain();

    // A dropped press neither owns the pointer nor authorizes a request.
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    desk.press(left_button);
    CHECK(!desk.program.last_serial);
    CHECK(!desk.act(desk.program, window, OK_WINDOW_ACTION_MOVE, desk.program.desktop->input_serial));
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
    desk.go(400, 400);
    desk.drain();
    desk.go(410, 410);
    desk.release(left_button);
    CHECK(desk.events(desk.program).empty());
    // Nor does one that comes while the loss is still unread.
    desk.go(110, 110);
    for (u32 i = 0; i <= OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    desk.press(left_button);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
    desk.release(left_button);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).empty());
    desk.finish();
}

void lost_grabs()
{
    Desk desk;
    auto& service = desk.service;
    const auto survivor = desk.shown(desk.program, 400, 100);

    struct FramePress
    {
        i32 x, y;
        u32 first;
    };

    for (const auto& [x, y, first] :
         {FramePress{110, 90, left_button}, {98, 120, left_button}, {110, 90, OK_INPUT_BTN_RIGHT}})
    {
        const auto removed = desk.shown(desk.other, 100, 100);
        const auto next = first == left_button ? OK_INPUT_BTN_RIGHT : left_button;
        desk.go(x, y);
        desk.press(first);
        desk.press(OK_INPUT_BTN_MIDDLE);
        CHECK(desk.only(desk.other, OK_WINDOW_EVENT_BUTTON).empty());
        CHECK(desk.destroy_window(desk.other, removed));
        desk.go(410, 110);
        CHECK(!desk.only(desk.program, OK_WINDOW_EVENT_POINTER).empty());
        desk.press(first); // Still physically held.
        desk.press(next);
        desk.release(first);
        desk.release(OK_INPUT_BTN_MIDDLE);
        desk.release(next);
        const auto buttons = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON);
        CHECK(buttons.size() == 2 && buttons[0].window == survivor && buttons[0].values[0] == static_cast<i32>(next));
        CHECK(buttons[0].values[1] && !buttons[1].values[1] && desk.events(desk.other).empty());
    }
    desk.click(410, 90);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).empty());

    // Losing one device leaves the other device's grab and Shift intact.
    desk.go(410, 110);
    desk.drain();
    for (u32 device : {0U, 1U})
    {
        service.key(key_shift, true, 1, device);
        service.key(left_button, true, 1, device);
    }
    CHECK(desk.events(desk.program).size() == 2);
    service.input_lost(1, 2);
    CHECK(desk.events(desk.program).empty());
    desk.go(10, 10);
    CHECK(desk.events(desk.program).at(0).modifiers == OK_WINDOW_MODIFIER_SHIFT);
    service.input_lost(0, 3);
    const auto up = desk.events(desk.program);
    CHECK(up.size() == 3 && up[0].type == OK_WINDOW_EVENT_KEY && up[1].type == OK_WINDOW_EVENT_BUTTON);
    CHECK(!up[0].modifiers && !up[0].values[1] && !up[1].values[1] && up[1].milliseconds == 3);
    CHECK(up[0].flags == OK_WINDOW_RELEASE_CANCELLED && up[1].flags == OK_WINDOW_RELEASE_CANCELLED);
    CHECK(up[2].type == OK_WINDOW_EVENT_POINTER && !up[2].values[2]);
    desk.go(590, 90);
    desk.press(left_button);
    service.input_lost(0, 4);
    CHECK(!desk.at(survivor).close_unread && desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).empty());

    // A frame action ends with the device that began it, whatever another one holds.
    for (u32 other : {left_button, u32{OK_INPUT_BTN_RIGHT}})
    {
        desk.go(590, 90);
        service.key(left_button, true, 5, 0);
        service.key(other, true, 5, 1);
        service.input_lost(0, 6);
        service.key(other, false, 7, 1);
        CHECK(!desk.at(survivor).close_unread);
        desk.go(410, 90);
        service.key(left_button, true, 1000, 0);
        service.key(other, true, 1000, 1);
        const auto before = desk.at(survivor).x;
        service.input_lost(0, 1001);
        desk.go(450, 90);
        CHECK(desk.at(survivor).x == before);
        service.key(other, false, 1002, 1);
        // The device that did not begin it changes nothing.
        desk.go(410, 90);
        service.key(left_button, true, 3000, 0);
        service.key(other, true, 3000, 1);
        service.input_lost(1, 3001);
        desk.go(420, 90);
        CHECK(desk.at(survivor).x == before + 10);
        desk.go(410, 90);
        service.key(left_button, false, 3002, 0);
        CHECK(desk.at(survivor).x == before);
    }
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).empty());
    desk.finish();
}

void pointer_and_frame()
{
    Desk desk;
    auto& service = desk.service;
    const u32 below = desk.shown(desk.program, 100, 100);
    const u32 above = desk.shown(desk.other, 150, 120);

    // Only the uppermost window sees the pointer; leaving is told once.
    desk.go(160, 130);
    desk.go(161, 132);
    auto events = desk.events(desk.other);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_POINTER && events[0].values[0] == 11);
    CHECK(events[0].values[1] == 12 && events[0].values[2] == 1 && desk.events(desk.program).empty());
    desk.go(110, 150);
    CHECK(desk.events(desk.other)[0].values[2] == 0 && desk.events(desk.program)[0].values[2] == 1);
    service.wheel(2, 0, desk.now);
    service.wheel(-1, 3, desk.now);
    events = desk.events(desk.program);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_WHEEL && events[0].values[0] == 1);
    CHECK(events[0].values[1] == 3 && events[0].values[2] == 10 && events[0].values[3] == 50);

    service.wheel(1, 0, 101);
    service.move_pointer(2, 3, 102);
    events = desk.events(desk.program);
    CHECK(events.size() == 2 && events[0].milliseconds == 102 && events[1].milliseconds == 101);
    CHECK(events[1].values[2] == 10 && events[1].values[3] == 50);
    service.move_pointer(-2, -3, 103);
    service.wheel(1, 0, 104);
    events = desk.events(desk.program);
    CHECK(events.size() == 2 && events[0].milliseconds == 103 && events[1].milliseconds == 104);

    // While a button is held the pointer stays with its window, even outside.
    desk.press(left_button);
    desk.press(OK_INPUT_BTN_RIGHT);
    desk.go(790, 590);
    desk.release(left_button);
    events = desk.events(desk.program);
    CHECK(events.back().type == OK_WINDOW_EVENT_POINTER && events.back().values[0] == 690 && !events.back().values[2]);
    CHECK(events[events.size() - 2].values[1] == 0 && events[events.size() - 2].values[2] == 690);
    CHECK(service.focused()->number == below);
    desk.go(300, 210);                          // Over the other one, but the right button is still down.
    CHECK(desk.events(desk.other).size() == 1); // It lost the focus.
    desk.release(OK_INPUT_BTN_RIGHT);
    CHECK(desk.events(desk.other)[0].values[2] == 1);

    // The title moves it, and stays on the screen.
    desk.drain();
    desk.go(120, 90);
    desk.press(left_button);
    desk.go(0, 0);
    CHECK(desk.at(below).y == Desk::title + Desk::border && desk.at(below).x == -20);
    desk.go(799, 599);
    CHECK(desk.at(below).y == 599 && desk.at(below).x == 800 - 48);
    desk.go(220, 290);
    desk.release(left_button);
    CHECK(desk.at(below).x == 200 && desk.at(below).y == 300);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).empty());

    // An edge and a corner resize; the far edges stay while pictures of any size arrive.
    desk.go(200 - 6, 350);
    desk.press(left_button);
    desk.go(200 - 6 - 50, 380);
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.size() == 1 && events[0].values[0] == 250 && events[0].values[1] == 100);
    desk.draw(desk.program, below, 240, 100, events[0].serial);
    CHECK(desk.at(below).x == 160);
    desk.go(200 - 6 + 500, 350);
    desk.release(left_button);
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.size() == 1 && events[0].values[0] == 1);
    desk.draw(desk.program, below, 100, 100, events[0].serial);
    CHECK(desk.at(below).x == 300);
    desk.draw(desk.program, below, 120, 100); // Its own wish: to the right again.
    CHECK(desk.at(below).x == 300);
    auto set = sized<ok_window_set>();
    set.window = below;
    set.fields = OK_WINDOW_SET_LIMITS;
    set.minimum_width = 110;
    set.maximum_height = 150;
    CHECK(service.set_window(desk.program, set));
    static_cast<void>(desk.events(desk.program));
    desk.go(300 + 120 + 3, 400 - 3); // Beside the corner: both edges.
    desk.press(left_button);
    desk.go(300, 580);
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.size() == 1 && events[0].values[0] == 110 && events[0].values[1] == 150);
    desk.release(left_button);
    desk.draw(desk.program, below, 120, 100, events[0].serial);

    // The buttons act on release, and only where they were pressed.
    const auto on = [&](i32 index)
    { return desk.at(below).x + static_cast<i32>(desk.at(below).content->width) - 1 - index * Desk::button - 5; };
    desk.go(on(0), 290);
    desk.press(left_button);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLOSE).empty());
    desk.go(on(0), 350);
    desk.release(left_button);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLOSE).empty());
    desk.click(on(0), 290);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLOSE).size() == 1);
    desk.click(on(1), 290);
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.size() == 1 && events[0].values[2] == OK_WINDOW_STATE_MAXIMIZED);
    CHECK(events[0].values[0] == 792 && events[0].values[1] == 150); // Its own limit holds.
    CHECK(desk.at(below).x == 4 && desk.at(below).y == 34);
    set.maximum_height = 0;
    CHECK(service.set_window(desk.program, set) && service.set_screen(desk.compositor, Desk::screen(640, 480)));
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.back().values[0] == 632 && events.back().values[1] == 442);
    desk.draw(desk.program, below, 632, 442, events.back().serial);
    desk.go(1, 240); // Its border: neither resized nor what is behind.
    desk.press(left_button);
    desk.go(100, 240);
    desk.release(left_button);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE).empty() && desk.at(below).x == 4);
    // A double click on the title brings the old place and size back.
    desk.now += 1000;
    desk.go(100, 10);
    desk.press(left_button);
    desk.release(left_button);
    desk.now += double_click_milliseconds;
    desk.press(left_button);
    desk.release(left_button);
    events = desk.only(desk.program, OK_WINDOW_EVENT_CONFIGURE);
    CHECK(events.size() == 1 && events[0].values[2] == 0 && events[0].values[0] == 110 && desk.at(below).x == 300);
    desk.draw(desk.program, below, 120, 100);
    desk.click(on(2), 290);
    CHECK(desk.at(below).state == OK_WINDOW_STATE_MINIMIZED && service.focused()->number == above);

    // A press outside a menu closes it, before the press is told.
    desk.drain();
    const u32 menu = desk.window(desk.other, popup(above)).value();
    desk.draw(desk.other, menu, 100, 50);
    const u32 submenu = desk.window(desk.other, popup(menu)).value();
    desk.draw(desk.other, submenu, 100, 50);
    desk.drain();
    CHECK(service.focused()->number == above);
    desk.click(150 - 10 + 5, 120 + 40 + 10); // In the submenu.
    CHECK(desk.only(desk.other, OK_WINDOW_EVENT_DISMISSED).empty());
    desk.go(300, 200);
    desk.press(left_button);
    events = desk.events(desk.other);
    std::erase_if(events, [](const auto& event) { return event.type == OK_WINDOW_EVENT_BUFFER_RELEASED; });
    CHECK(events.size() >= 3 && events[0].type == OK_WINDOW_EVENT_DISMISSED && events[1].window == menu);
    CHECK(events[2].type == OK_WINDOW_EVENT_BUTTON && events[2].serial == events[0].serial);

    // The program lets its window follow the pointer; the release still reaches it.
    const u32 serial = events[2].serial;
    CHECK(desk.destroy_window(desk.other, menu));
    CHECK(code(desk.act(desk.other, above, OK_WINDOW_ACTION_RESIZE, serial, 3)) == StatusCode::invalid_argument);
    CHECK(desk.act(desk.other, above, OK_WINDOW_ACTION_MOVE, serial));
    desk.go(310, 220);
    CHECK(desk.at(above).x == 160 && desk.at(above).y == 140);
    desk.release(left_button);
    CHECK(desk.only(desk.other, OK_WINDOW_EVENT_BUTTON).size() == 1);
    CHECK(code(desk.act(desk.other, above, OK_WINDOW_ACTION_MOVE, serial)) == StatusCode::busy);

    // The held window goes away: the next press starts afresh.
    desk.press(left_button);
    CHECK(desk.destroy_window(desk.other, above));
    desk.go(10, 470);
    desk.press(OK_INPUT_BTN_RIGHT);
    desk.release(OK_INPUT_BTN_RIGHT);
    desk.release(left_button);
    CHECK(!service.focused() && desk.only(desk.other, OK_WINDOW_EVENT_BUTTON).empty());

    for (auto wrong : {Desk::screen(0, 600), Desk::screen(800, 38), Desk::screen(8, 600)})
    {
        CHECK(code(service.set_screen(desk.compositor, wrong)) == StatusCode::invalid_argument);
    }
    CHECK(code(service.set_screen(desk.program, Desk::screen(800, 600))) == StatusCode::permission);
    desk.finish();
}

void lock_and_seat()
{
    Desk desk;
    auto& service = desk.service;
    Connection login;
    CHECK(service.open(login, 0, nullptr) && service.connect(login, 0, role(OK_WINDOW_ROLE_PROGRAM, desk.greeter)));
    const u32 mine = desk.shown(desk.program, 100, 100);
    const auto form = desk.window(login, toplevel(300, 200)).value();
    const auto picture_of_it = desk.buffer(login, picture(form, 300, 200)).value();
    CHECK(service.present(login, show(form, picture_of_it.buffer)) && service.focused()->number == mine);
    static_cast<void>(desk.events(login));

    // What was held when the desktop is locked is released there and nowhere else.
    desk.go(110, 110);
    desk.press(left_button);
    desk.press(29);
    const u32 last_press = desk.program.last_serial;
    desk.drain();
    service.wheel(1, 0, desk.now);
    CHECK(code(service.lock_desktop(desk.program, desk.desktop_number, 0)) == StatusCode::permission);
    CHECK(code(service.lock_desktop(desk.manager, desk.greeter, 0)) == StatusCode::invalid_argument);
    CHECK(code(service.lock_desktop(desk.manager, 999, 0)) == StatusCode::no_device);
    CHECK(service.lock_desktop(desk.manager, desk.desktop_number, 0) && service.shown() == desk.greeter);
    CHECK(service.focused()->number == form);
    CHECK(code(service.show_desktop(desk.manager, desk.desktop_number)) == StatusCode::busy);
    desk.go(200, 150);
    desk.press(key_shift);
    desk.release(29);
    desk.release(left_button);
    desk.press(30);
    desk.release(30);
    desk.click(210, 160);
    auto events = desk.events(desk.program);
    CHECK(events.size() == 5 && events[0].type == OK_WINDOW_EVENT_FOCUS && events[1].values[0] == 29);
    CHECK(!events[0].serial && !events[1].modifiers && !events[2].modifiers);
    CHECK(events[3].modifiers == OK_WINDOW_MODIFIER_CONTROL);
    CHECK(events[4].type == OK_WINDOW_EVENT_WHEEL && events[4].modifiers == OK_WINDOW_MODIFIER_CONTROL);
    CHECK(events[2].type == OK_WINDOW_EVENT_BUTTON && events[2].values[1] == 0 && events[2].values[2] == 10);
    CHECK(events[3].type == OK_WINDOW_EVENT_POINTER && !events[3].values[2] && events[3].values[0] == 10);
    events = desk.only(login, OK_WINDOW_EVENT_KEY);
    CHECK(events.size() == 3 && events[1].values[0] == 30 && events[1].modifiers == OK_WINDOW_MODIFIER_SHIFT);
    desk.release(key_shift);

    CHECK(code(service.unlock_desktop(desk.program, desk.desktop_number)) == StatusCode::permission);
    CHECK(service.unlock_desktop(desk.manager, desk.desktop_number) && service.shown() == desk.greeter);
    CHECK(service.show_desktop(desk.manager, desk.desktop_number) && service.focused()->number == mine);
    CHECK(!desk.only(desk.program, OK_WINDOW_EVENT_FOCUS).at(0).serial);
    desk.press(31);
    CHECK(desk.program.last_serial == last_press + 1);
    desk.release(31);
    desk.drain();
    for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2; ++i)
    {
        desk.press(30);
        desk.release(30);
    }
    CHECK(service.show_desktop(desk.manager, desk.greeter));
    desk.press(key_shift);
    const auto lost = desk.only(desk.program, OK_WINDOW_EVENT_SYNC_LOST);
    CHECK(lost.size() == 1 && !lost[0].modifiers && !lost[0].window);
    desk.release(key_shift);
    CHECK(service.show_desktop(desk.manager, desk.desktop_number));
    CHECK(desk.end(desk.manager, desk.greeter));
    CHECK(code(service.lock_desktop(desk.manager, desk.desktop_number, 0)) == StatusCode::no_device);

    // The seat goes: everything is released and later input is for nobody.
    desk.drain();
    desk.press(left_button);
    desk.press(30);
    service.seat_lost();
    CHECK(!service.takes_input() && service.focused()->number == mine);
    events = desk.only(desk.program, OK_WINDOW_EVENT_KEY);
    CHECK(events.size() == 2 && events[1].values[1] == 0 && events[1].serial == events[0].serial);
    desk.press(31);
    service.move_pointer(5, 5, desk.now);
    service.place_pointer(5, 5, desk.now);
    service.wheel(1, 1, desk.now);
    CHECK(desk.events(desk.program).empty());
    CHECK(code(service.set_screen(desk.compositor, Desk::screen(800, 600))) == StatusCode::no_device);
    ok_window_event event{};
    CHECK(desk.compositor.ended && code(service.read(desk.compositor, {&event, 1}).status()) == StatusCode::no_device);
    Connection next;
    CHECK(service.open(next, 71, nullptr) && service.connect(next, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
    desk.press(31);
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 1);
    desk.close(next);
    CHECK(!service.takes_input() && desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 1);
    desk.close(login);
    desk.finish();
}

void scenes()
{
    Desk desk;
    auto& service = desk.service;
    CHECK(desk.events(desk.compositor).size() == 1 && !service.readable(desk.compositor));
    const u32 low = desk.shown(desk.program, 100, 100);
    const u32 high = desk.shown(desk.other, 120, 120, 160, 40);
    auto events = desk.events(desk.compositor);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_SCENE && events[0].window == 0);
    auto windows = desk.look();
    CHECK(desk.scene.desktop == desk.desktop_number && desk.scene.count == 2 && desk.scene.pointer_x == 125);
    CHECK(windows[0].window == low && windows[0].x == 100 && windows[0].y == 100 && windows[0].width == 200);
    CHECK(windows[0].height == 100 && windows[0].pitch == 800 && windows[0].length == 20 * 4096 && !windows[0].flags);
    CHECK(windows[1].window == high && windows[1].flags == OK_WINDOW_SCENE_FOCUSED && windows[1].x == 120);
    CHECK(windows[0].damage_count == 1 && windows[0].damage[0].width == 200 && windows[0].damage[0].height == 100);
    CHECK(windows[0].picture != windows[1].picture && windows[0].offset % 4096 == 0);
    const u32 first = desk.scene.serial;

    // Not everybody's to ask, and nothing is taken without room for all of it.
    auto refused = sized<ok_window_scene>();
    std::vector<ok_window_scene_window> room(2);
    CHECK(code(snapshot(service, desk.program, refused, room)) == StatusCode::permission);
    CHECK(code(snapshot(service, desk.compositor, refused, {room.data(), 1})) == StatusCode::no_space);
    refused.reserved[1] = 1;
    CHECK(code(snapshot(service, desk.compositor, refused, room)) == StatusCode::invalid_argument);
    CHECK(code(desk.done(first + 1)) == StatusCode::invalid_argument);
    CHECK(code(desk.done(0)) == StatusCode::invalid_argument);
    auto frame = sized<ok_window_frame>();
    frame.serial = first;
    CHECK(code(service.frame_done(desk.program, frame)) == StatusCode::permission);

    // One FRAME per completed request, even on duplicate completion.
    CHECK(desk.events(desk.program).empty() && desk.done(first, 77));
    events = desk.events(desk.program);
    CHECK(events.size() == 1 && events[0].type == OK_WINDOW_EVENT_FRAME && events[0].window == low);
    CHECK(events[0].milliseconds == 77 && desk.only(desk.other, OK_WINDOW_EVENT_FRAME).size() == 1);
    CHECK(desk.done(first, 78) && desk.events(desk.program).empty());

    // Damage gathers until it is read; too much of it is all of the picture.
    std::array<ok_window_buffer, 2> own{
        desk.buffer(desk.program, picture(low, 200, 100)).value(),
        desk.buffer(desk.program, picture(low, 200, 100)).value()
    };
    const u32 shown_first = desk.at(low).content->number;
    auto present = show(low, own[0].buffer);
    present.damage_count = 2;
    present.damage[0] = {1, 2, 3, 4};
    present.damage[1] = {5, 6, 7, 8};
    CHECK(service.present(desk.program, present) && service.readable(desk.compositor));
    CHECK(desk.only(desk.program, OK_WINDOW_EVENT_BUFFER_RELEASED).size() == 1); // In no scene any more.
    CHECK(desk.destroy_buffer(desk.program, shown_first));
    present.buffer = own[1].buffer;
    present.damage_count = 1;
    present.damage[0] = {9, 9, 1, 1};
    CHECK(service.present(desk.program, present));
    windows = desk.look();
    CHECK(windows[0].damage_count == 3 && windows[0].damage[0].x == 1 && windows[0].damage[2].x == 9);
    CHECK(windows[1].damage_count == 0 && !service.readable(desk.compositor));
    CHECK(desk.look()[0].damage_count == 0);
    static_cast<void>(desk.events(desk.program));

    // The scene keeps its pictures: a replaced one comes back with FRAME_DONE,
    // and the frame that came too late for it is not told yet.
    windows = desk.look();
    present.buffer = own[0].buffer;
    present.damage_count = OK_WINDOW_MAX_DAMAGE;
    for (auto& area : present.damage)
    {
        area = {0, 0, 1, 1};
    }
    CHECK(service.present(desk.program, present) && desk.events(desk.program).empty());
    present.buffer = own[1].buffer;
    CHECK(code(service.present(desk.program, present)) == StatusCode::busy);
    CHECK(code(desk.destroy_buffer(desk.program, own[1].buffer)) == StatusCode::busy);
    CHECK(desk.done(desk.scene.serial));
    events = desk.events(desk.program);
    CHECK(events.size() == 2 && events[0].type == OK_WINDOW_EVENT_BUFFER_RELEASED);
    CHECK(events[0].values[0] == static_cast<i32>(own[1].buffer) && events[1].type == OK_WINDOW_EVENT_FRAME);
    CHECK(service.present(desk.program, present)); // 16 more: all of it.
    windows = desk.look();
    CHECK(windows[0].damage_count == 1 && windows[0].damage[0].width == 200);
    CHECK(desk.done(desk.scene.serial) && desk.only(desk.program, OK_WINDOW_EVENT_FRAME).size() == 1);

    // Its pictures can be mapped, only to read, and only while it shows them.
    windows = desk.look();
    CHECK(code(service.map_buffer(desk.compositor, windows[0].offset, 4096, true).status()) == StatusCode::denied);
    CHECK(
        code(service.map_buffer(desk.compositor, windows[0].offset, windows[0].length + 1, false).status())
        == StatusCode::invalid_argument
    );
    auto* mapped = service.map_buffer(desk.compositor, windows[0].offset, windows[0].length, false).value();
    CHECK(mapped == desk.at(low).content);
    CHECK(
        code(service.map_buffer(desk.compositor, u64{999} << buffer_offset_shift, 4096, false).status())
        == StatusCode::no_device
    );
    present.buffer = own[0].buffer;
    CHECK(service.present(desk.program, present));
    auto* late = service.map_buffer(desk.compositor, windows[0].offset, 4096, false).value(); // Still in it.
    CHECK(late == mapped && desk.done(desk.scene.serial));
    CHECK(code(service.map_buffer(desk.compositor, windows[0].offset, 4096, false).status()) == StatusCode::no_device);

    // A number is not used again while the old picture is mapped.
    CHECK(desk.destroy_buffer(desk.program, own[1].buffer));
    std::set<u32> numbers{windows[0].picture, desk.at(low).content->picture, desk.at(high).content->picture};
    for (u32 i = 0; i < 70000; ++i)
    {
        const auto made = desk.buffer(desk.program, picture(low, 1, 1)).value();
        const auto& window = desk.at(low);
        const auto* found = *std::ranges::find_if(
            window.buffers,
            [&](const auto* each) { return each && each->number == made.buffer; }
        );
        CHECK(!numbers.contains(found->picture) && desk.destroy_buffer(desk.program, made.buffer));
    }
    desk.unmap(*mapped);
    desk.unmap(*late);

    // Titles are read apart, by the compositor only.
    auto title = sized<ok_window_title>();
    title.window = high;
    windows = desk.look();
    CHECK(windows[1].title == 0 && !service.readable(desk.compositor));
    auto set = sized<ok_window_set>();
    set.window = high;
    set.fields = OK_WINDOW_SET_TITLE | OK_WINDOW_SET_CURSOR;
    set.cursor = OK_WINDOW_CURSOR_TEXT;
    std::strcpy(set.title, "Notes");
    CHECK(service.set_window(desk.other, set) && service.readable(desk.compositor));
    windows = desk.look();
    CHECK(service.read_title(desk.compositor, title) && title.serial == windows[1].title && title.serial);
    CHECK(std::string_view(title.title) == "Notes");
    CHECK(code(service.read_title(desk.program, title)) == StatusCode::permission);
    title.window = 999;
    CHECK(code(service.read_title(desk.compositor, title)) == StatusCode::no_device);
    set.cursor = OK_WINDOW_CURSOR_HIDDEN + 1;
    CHECK(code(service.set_window(desk.other, set)) == StatusCode::invalid_argument);

    // The pointer's shape: the window's own, or what a frame's edge does.
    const auto shape_at = [&](i32 x, i32 y)
    {
        desk.go(x, y);
        static_cast<void>(desk.look());
        CHECK(desk.scene.pointer_x == x && desk.scene.pointer_y == y);
        return desk.scene.cursor;
    };
    CHECK(shape_at(160, 130) == OK_WINDOW_CURSOR_TEXT && shape_at(110, 190) == OK_WINDOW_CURSOR_ARROW);
    CHECK(shape_at(700, 500) == OK_WINDOW_CURSOR_ARROW && shape_at(180, 100) == OK_WINDOW_CURSOR_ARROW);
    CHECK(shape_at(98, 150) == OK_WINDOW_CURSOR_HORIZONTAL && shape_at(302, 150) == OK_WINDOW_CURSOR_HORIZONTAL);
    CHECK(shape_at(200, 202) == OK_WINDOW_CURSOR_VERTICAL && shape_at(302, 202) == OK_WINDOW_CURSOR_DIAGONAL);
    CHECK(shape_at(98, 202) == OK_WINDOW_CURSOR_ANTIDIAGONAL && shape_at(98, 68) == OK_WINDOW_CURSOR_DIAGONAL);
    desk.go(302, 150);
    desk.press(left_button);
    CHECK(shape_at(500, 400) == OK_WINDOW_CURSOR_HORIZONTAL); // While it is dragged.
    desk.release(left_button);

    // Superseding an unfinished frame must not report its hidden members.
    CHECK(desk.done(desk.scene.serial));
    desk.draw(desk.other, high, 160, 40);
    static_cast<void>(desk.look());
    desk.drain();
    set.fields = OK_WINDOW_SET_STATE;
    set.state = OK_WINDOW_STATE_MINIMIZED;
    set.cursor = 0;
    CHECK(service.set_window(desk.other, set));
    CHECK(desk.look().size() == 1);
    CHECK(desk.done(desk.scene.serial) && desk.only(desk.other, OK_WINDOW_EVENT_FRAME).empty());
    set.state = 0;
    CHECK(service.set_window(desk.other, set) && desk.look().size() == 2);

    // Another compositor finds every window; a frame nobody saw comes with it.
    CHECK(desk.done(desk.scene.serial) && desk.only(desk.other, OK_WINDOW_EVENT_FRAME).size() == 1);
    desk.draw(desk.other, high, 161, 40);
    static_cast<void>(desk.look());
    desk.drain();
    service.seat_lost();
    CHECK(code(snapshot(service, desk.compositor, refused, room)) == StatusCode::no_device);
    desk.close(desk.compositor);
    desk.compositor = {};
    CHECK(service.open(desk.compositor, 71, nullptr));
    CHECK(service.connect(desk.compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
    CHECK(service.readable(desk.compositor) && desk.look().size() == 2 && desk.done(desk.scene.serial));
    CHECK(desk.only(desk.other, OK_WINDOW_EVENT_FRAME).size() == 1);
    desk.finish();
}

// LOCKED comes when the locked desktop's last picture has left the screen.
void lock_and_frame()
{
    Desk desk;
    auto& service = desk.service;
    const auto locked = [&]
    {
        const bool readable = service.readable(desk.manager);
        const auto events = desk.events(desk.manager);
        CHECK(readable == !events.empty() && events.size() <= 1);
        CHECK(events.empty() || events[0].type == OK_WINDOW_EVENT_LOCKED);
        CHECK(events.empty() || events[0].values[0] == static_cast<i32>(desk.desktop_number));
        return events.empty() ? -1 : events[0].values[1];
    };
    const auto lock = [&](u64 now = 0) { CHECK(service.lock_desktop(desk.manager, desk.desktop_number, now)); };
    const auto open = [&]
    {
        CHECK(service.unlock_desktop(desk.manager, desk.desktop_number));
        CHECK(service.show_desktop(desk.manager, desk.desktop_number));
    };
    constexpr u64 second = 1'000'000'000;
    static_cast<void>(desk.shown(desk.program, 100, 100));
    const auto windows = desk.look();
    CHECK(windows.size() == 1 && !service.cover(5 * second));

    // A frame whose scene was read before does not count.
    lock();
    CHECK(locked() == -1 && service.readable(desk.compositor));
    CHECK(code(service.map_buffer(desk.compositor, windows[0].offset, 4096, false).status()) == StatusCode::no_device);
    CHECK(desk.done(desk.scene.serial) && locked() == -1);
    CHECK(desk.look().empty() && desk.scene.desktop == desk.greeter && locked() == -1);
    CHECK(desk.done(desk.scene.serial) && locked() == 0 && !service.cover(100 * second));

    // None comes: the screen goes black after a second, and what the
    // compositor presents does not count before it has read a scene.
    open();
    static_cast<void>(desk.look());
    lock(10 * second);
    lock(10 * second + second / 2);
    CHECK(!service.cover(11 * second - 1) && locked() == -1);
    const auto decision = service.cover(11 * second);
    CHECK(decision && locked() == -1);
    service.confirm_cover(decision, true);
    CHECK(locked() == 1 && service.covered() && !service.cover(12 * second));
    CHECK(desk.done(desk.scene.serial) && service.covered() && locked() == -1);
    static_cast<void>(desk.look());
    CHECK(!service.covered());

    // It read the scene and then hung: black once, later frames count.
    open();
    lock(20 * second);
    static_cast<void>(desk.look());
    CHECK(!service.cover(20 * second) && !service.readable(desk.compositor));
    const auto timeout = service.cover(21 * second);
    CHECK(timeout && locked() == -1 && desk.done(desk.scene.serial) && locked() == -1);
    service.confirm_cover(timeout, true);
    CHECK(locked() == 1 && service.covered() && service.readable(desk.compositor));
    CHECK(desk.done(desk.scene.serial) && service.readable(desk.compositor));

    // A stale flush cannot acknowledge a different LOCK.
    open();
    lock(25 * second);
    CHECK(!service.cover(25 * second));
    const auto stale = service.cover(26 * second);
    CHECK(stale);
    open();
    lock();
    service.confirm_cover(stale, true);
    CHECK(locked() == -1);
    service.confirm_cover(service.cover(27 * second), true);
    CHECK(locked() == 1);

    // A genuine full present can replace black on the same serial.
    open();
    desk.draw(desk.program, windows[0].window, 200, 100);
    desk.drain();
    SceneWindows::Page page{};
    SceneWindows storage{};
    storage.pages[0] = &page;
    auto scene = sized<ok_window_scene>();
    scene.capacity = 1;
    u64 generation{};
    CHECK(
        service.take_scene(desk.compositor, scene, storage, generation)
        && !service.begin_present(0, scene.serial).value()
    );
    service.finish_scene(desk.compositor, scene.serial, generation, true);
    CHECK(service.begin_present(0, scene.serial).value());
    service.presented(0, scene.serial);
    CHECK(desk.done(scene.serial) && desk.only(desk.program, OK_WINDOW_EVENT_FRAME).size() == 1);

    // A lock while one waits: both wait for the newer frame.
    open();
    lock();
    static_cast<void>(desk.look());
    lock();
    CHECK(desk.done(desk.scene.serial) && locked() == -1);
    static_cast<void>(desk.look());
    CHECK(service.begin_present(0, desk.scene.serial).value());
    service.presented(0, desk.scene.serial);
    CHECK(desk.done(desk.scene.serial) && locked() == 0);

    // Unlocked before anything came: nothing comes.
    open();
    lock();
    open();
    static_cast<void>(desk.look());
    CHECK(desk.done(desk.scene.serial) && locked() == -1);

    // A flush begun before LOCK cannot confirm the new scene.
    const auto old = desk.scene.serial;
    CHECK(service.begin_present(0, old).value());
    lock();
    static_cast<void>(desk.look());
    service.presented(0, old);
    CHECK(desk.done(desk.scene.serial) && locked() == -1);
    CHECK(service.begin_present(0, desk.scene.serial).value());
    service.presented(0, desk.scene.serial);
    CHECK(desk.done(desk.scene.serial) && locked() == 0);
    open();

    // The compositor goes, or there is none: nothing holds the screen.
    lock();
    CHECK(locked() == -1);
    service.seat_lost();
    CHECK(locked() == 0);
    open();
    lock();
    CHECK(locked() == 0 && !service.cover(50 * second));
    desk.finish();
}

void cover_transitions()
{
    Desk desk;
    auto& service = desk.service;
    const auto lock = [&](u32 number) { CHECK(service.lock_desktop(desk.manager, number, 0)); };
    const auto unlock = [&] { CHECK(service.unlock_desktop(desk.manager, desk.desktop_number)); };
    const auto locked = [&](u32 number)
    {
        const auto events = desk.events(desk.manager);
        CHECK(events.size() == 1 && events[0].values[0] == static_cast<i32>(number) && events[0].values[1]);
    };
    // A scene taken during a blank cannot uncover it, even when the last
    // store finishes after confirmation of that same decision.
    lock(desk.desktop_number);
    const auto decision = service.cover(cover_nanoseconds);
    auto scene = sized<ok_window_scene>();
    u64 generation{};
    CHECK(decision && service.take_scene(desk.compositor, scene, {}, generation));
    service.finish_scene(desk.compositor, scene.serial, generation, true);
    CHECK(!service.begin_present(0, scene.serial).value() && service.readable(desk.compositor));
    CHECK(service.take_scene(desk.compositor, scene, {}, generation));
    service.confirm_cover(decision, true);
    locked(desk.desktop_number);
    static_cast<void>(desk.events(desk.compositor));
    service.finish_scene(desk.compositor, scene.serial, generation, true);
    CHECK(service.covered() && service.readable(desk.compositor));
    unlock();

    // The newer copy faults. Finishing the older one cannot lift the cover.
    CHECK(service.take_scene(desk.compositor, scene, {}, generation));
    const auto first = scene.serial;
    CHECK(service.take_scene(desk.compositor, scene, {}, generation));
    service.finish_scene(desk.compositor, first, generation, true);
    CHECK(code(desk.done(scene.serial)) == StatusCode::would_block && service.covered());
    service.finish_scene(desk.compositor, scene.serial, generation, false);
    static_cast<void>(desk.events(desk.compositor));
    service.finish_scene(desk.compositor, first, generation, true);
    CHECK(service.covered() && service.readable(desk.compositor));
    static_cast<void>(desk.look());
    CHECK(service.begin_present(0, desk.scene.serial).value());

    // A second lease retires a different display. The first lock does not
    // acquire an extra dependency, and neither lock covers the next lease.
    lock(desk.desktop_number);
    CHECK(service.cover(cover_nanoseconds));
    service.seat_lost(1);
    CHECK(!service.cover(cover_nanoseconds) && service.begin_present(1, 0).value() && !service.readable(desk.manager));
    const auto other = desk.desktop(desk.manager, 1002, 0);
    lock(other);
    CHECK(service.cover(cover_nanoseconds));
    service.seat_lost(3);
    CHECK(!service.cover(cover_nanoseconds) && !service.readable(desk.manager));
    service.retirement_blanked(1);
    locked(desk.desktop_number);
    unlock();
    lock(desk.desktop_number);
    CHECK(!service.readable(desk.manager) && !service.cover(cover_nanoseconds));
    unlock();
    service.retirement_blanked(2);
    locked(other);
    CHECK(!service.readable(desk.manager));

    // Closing with no exposed image covers immediately. A late completion
    // from that connection cannot uncover its replacement's screen.
    Connection old{}, next{};
    const auto connect = [&](Connection& connection)
    {
        CHECK(service.open(connection, 71, nullptr));
        CHECK(service.connect(connection, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
    };
    connect(old);
    CHECK(service.take_scene(old, scene, {}, generation));
    desk.close(old);
    CHECK(service.covered() && !service.cover(cover_nanoseconds));
    connect(next);
    static_cast<void>(desk.events(next));
    service.finish_scene(old, scene.serial, generation, true);
    CHECK(service.covered() && service.readable(next));
    service.seat_lost();
    CHECK(!service.covered());
    desk.close(next);
    desk.finish();
}

ok_window_clipboard item(u32 length, u32 serial, std::string_view type = "text/plain")
{
    auto record = sized<ok_window_clipboard>();
    record.length = length;
    record.serial = serial;
    std::copy(type.begin(), type.end(), record.type);
    return record;
}

void clipboard()
{
    Desk desk;
    auto& service = desk.service;
    const u32 mine = desk.shown(desk.program, 100, 100);
    const u32 theirs = desk.shown(desk.other, 400, 100);
    const auto set = [&](Connection& connection, ok_window_clipboard record)
    {
        std::unique_ptr<Buffer> pages;
        if (record.length)
        {
            pages = std::make_unique<Buffer>();
            if (auto status = service.reserve_clipboard(connection, record, *pages); !status)
            {
                return status;
            }
        }
        Retired retired{};
        const auto status = service.set_clipboard(connection, record, pages.get(), retired);
        desk.records += pages != nullptr;
        if (!status && pages)
        {
            service.cancel_buffer(*pages.release(), retired);
        }
        else
        {
            static_cast<void>(pages.release());
        }
        desk.collect(retired);
        return status;
    };
    const auto told = [&](Connection& connection) { return desk.only(connection, OK_WINDOW_EVENT_CLIPBOARD).size(); };
    const auto get = [&](Connection& connection)
    {
        auto record = sized<ok_window_clipboard>();
        const auto pages = service.read_clipboard(connection, record);
        CHECK(pages && (record.length != 0) == (pages.value() != nullptr));
        service.obtained_clipboard(connection, record.item);
        return std::pair{record, pages.value()};
    };

    // Only the receiver of the newest press sets it.
    desk.press(30);
    const u32 serial = desk.events(desk.other).back().serial;
    const usize before = service.pages();
    CHECK(code(set(desk.program, item(5, serial))) == StatusCode::permission);
    CHECK(code(set(desk.other, item(5, serial - 1))) == StatusCode::permission);
    CHECK(code(set(desk.other, item(5, 0))) == StatusCode::permission);
    CHECK(code(set(desk.other, item(0, 0))) == StatusCode::permission);
    CHECK(code(set(desk.other, item(OK_WINDOW_MAX_CLIPBOARD + 1, serial))) == StatusCode::invalid_argument);
    CHECK(code(set(desk.manager, item(5, serial))) == StatusCode::permission);
    CHECK(code(set(desk.other, item(5, serial, ""))) == StatusCode::invalid_argument);
    for (const char* wrong :
         {"text plain", " text/plain", "text/plain ", "text/plain; ", "; charset=utf-8", "a/b;\tc=d"})
    {
        CHECK(code(set(desk.other, item(5, serial, wrong))) == StatusCode::invalid_argument);
    }
    CHECK(
        code(set(desk.other, item(5, serial, std::string(OK_WINDOW_TYPE_CAPACITY, 'a'))))
        == StatusCode::invalid_argument
    );
    CHECK(service.pages() == before && get(desk.other).first.item == 0);
    auto stale = item(0, serial);
    CHECK(service.prepare_clipboard(desk.other, stale, nullptr) && stale.item == 1);
    CHECK(set(desk.other, item(5000, serial, "text/html; charset=utf-8")) && service.pages() == before + 3);
    Retired retired{};
    auto clear = item(0, serial);
    CHECK(code(service.set_clipboard(desk.other, clear, nullptr, retired, stale.item)) == StatusCode::busy);
    CHECK(!retired.buffers && service.pages() == before + 3);

    // Only the program with the focus reads it, or hears of it.
    CHECK(told(desk.other) == 0 && told(desk.program) == 0);
    auto record = sized<ok_window_clipboard>();
    CHECK(code(service.read_clipboard(desk.program, record).status()) == StatusCode::permission);
    record.serial = 1;
    CHECK(code(service.read_clipboard(desk.other, record).status()) == StatusCode::invalid_argument);
    desk.release(30);
    desk.click(110, 110);
    CHECK(service.focused()->number == mine && service.readable(desk.program));
    CHECK(told(desk.program) == 1 && told(desk.program) == 0);
    auto [first, pages] = get(desk.program);
    CHECK(
        first.length == 5000 && first.item == 1 && std::string_view(first.type) == "text/html; charset=utf-8" && pages
    );

    // A reader keeps its item while another replaces it, and past the desktop.
    desk.press(30);
    const u32 next = desk.events(desk.program).back().serial;
    CHECK(set(desk.program, item(1, next)) && service.pages() == before + 5);
    service.obtained_clipboard(desk.program, first.item);
    CHECK(desk.program.clipboard_item == 2);
    desk.unmap(*pages);
    CHECK(service.pages() == before + 2);
    CHECK(code(set(desk.program, item(401 * 4096, next))) == StatusCode::invalid_argument);
    desk.release(30);
    desk.click(410, 110);
    CHECK(service.focused()->number == theirs && told(desk.other) == 1);
    // It outlives its program; cleared, it is empty but newer.
    desk.close(desk.program);
    desk.program.role = 0;
    auto [second, kept] = get(desk.other);
    CHECK(second.length == 1 && second.item == 2);
    desk.press(30);
    CHECK(set(desk.other, item(0, desk.events(desk.other).back().serial)));
    CHECK(get(desk.other).first.item == 3 && !get(desk.other).second);
    desk.release(30);
    desk.press(30);
    CHECK(set(desk.other, item(4096, desk.events(desk.other).back().serial)));

    // Nothing of it crosses to the login screen, and the lock closes it.
    CHECK(service.lock_desktop(desk.manager, desk.desktop_number, 0));
    CHECK(
        code(service.read_clipboard(desk.other, record = sized<ok_window_clipboard>()).status())
        == StatusCode::permission
    );
    static_cast<void>(desk.look());
    CHECK(desk.done(desk.scene.serial));
    CHECK(desk.end(desk.manager, desk.desktop_number) && service.pages() == 2);
    desk.unmap(*kept);
    CHECK(code(set(desk.other, item(1, 1))) == StatusCode::no_device);
    desk.finish();
}

// From device records to the pointer.
void decoding()
{
    Desk desk;
    auto& service = desk.service;
    InputDecoder decoder;
    std::array<display::InputAxis, 2> axes{};
    const auto feed = [&](u16 type, u16 code, i32 value)
    {
        ok_input_event event{};
        event.timestamp_ns = 5'000'000;
        event.type = type;
        event.code = code;
        event.value = value;
        decoder.feed(service, event, axes, 0);
    };
    const u32 window = desk.shown(desk.program, 100, 100);
    desk.go(110, 110);
    desk.drain();
    feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_X, 3);
    feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_Y, 4);
    CHECK(service.pointer_x() == 110);
    feed(OK_INPUT_TYPE_KEY, OK_INPUT_BTN_LEFT, 1); // The movement comes first.
    feed(OK_INPUT_TYPE_KEY, 30, OK_INPUT_KEY_REPEATED);
    feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_WHEEL, -1);
    feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
    const auto events = desk.events(desk.program);
    CHECK(events.size() == 3 && events[0].type == OK_WINDOW_EVENT_BUTTON && events[0].values[2] == 13);
    CHECK(events[0].milliseconds == 5 && events[2].type == OK_WINDOW_EVENT_WHEEL && events[2].values[0] == -1);
    feed(OK_INPUT_TYPE_KEY, OK_INPUT_BTN_LEFT, 0);

    desk.drain();
    // Two devices hold the same code. Only the last release ends the grab or modifier.
    InputDecoder second;
    for (const u16 code : {key_shift, left_button})
    {
        feed(OK_INPUT_TYPE_KEY, code, 1);
        second.feed(service, {5'000'000, OK_INPUT_TYPE_KEY, code, 1}, axes, 1);
        feed(OK_INPUT_TYPE_KEY, code, 0);
        feed(OK_INPUT_TYPE_KEY, code, 0);
    }
    auto both = desk.events(desk.program);
    CHECK(both.size() == 2 && both[0].values[1] && both[1].values[1]);
    desk.go(500, 500);
    feed(OK_INPUT_TYPE_KEY, 30, 1);
    feed(OK_INPUT_TYPE_KEY, 30, 0);
    both = desk.events(desk.program);
    CHECK(both.size() == 3 && both[0].modifiers == OK_WINDOW_MODIFIER_SHIFT && both[2].values[0] == 400);
    for (const u16 code : {key_shift, left_button})
    {
        second.feed(service, {6'000'000, OK_INPUT_TYPE_KEY, code, 0}, axes, 1);
    }
    both = desk.events(desk.program);
    CHECK(
        both.size() == 3 && both[2].type == OK_WINDOW_EVENT_POINTER && !both[0].modifiers && !both[0].values[1]
        && !both[1].values[1]
    );
    desk.go(113, 114);

    feed(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_X, 32767); // No range: ignored.
    feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
    CHECK(service.pointer_x() == 113 && desk.at(window).content);
    axes[0].maximum = axes[1].maximum = 32767;
    for (const auto& [x, y, across, down] : {std::array{0, 0, 0, 0}, {32767, 32767, 799, 599}, {-5, 99999, 0, 599}})
    {
        feed(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_X, x);
        feed(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_Y, y);
        feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
        CHECK(service.pointer_x() == across && service.pointer_y() == down);
    }
    feed(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_X, 16384); // Only what changed.
    feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
    CHECK(service.pointer_x() == 400 && service.pointer_y() == 599);
    desk.finish();
}

// Orders that went wrong once, with random details. The model below reaches
// most of them too, but rarely on purpose.
void known_orders(u32 seed)
{
    std::mt19937 random(seed);
    {
        Desk desk;
        auto& state = desk.service;
        const auto display = random() % 2;
        static_cast<void>(desk.look());
        const auto old = desk.scene.serial;
        CHECK(state.begin_present(display, old).value());
        state.presented(display, old);
        CHECK(state.lock_desktop(desk.manager, desk.desktop_number, 0));
        CHECK(code(desk.end(desk.manager, desk.desktop_number)) == StatusCode::busy);
        if (seed % 2)
        {
            const auto decision = state.cover(cover_nanoseconds);
            CHECK(decision);
            state.confirm_cover(decision, true);
        }
        else
        {
            state.seat_lost(1U << display);
            CHECK(code(desk.end(desk.manager, desk.desktop_number)) == StatusCode::busy);
            state.retirement_blanked(1U << display);
        }
        CHECK(desk.only(desk.manager, OK_WINDOW_EVENT_LOCKED).size() == 1);
        CHECK(desk.end(desk.manager, desk.desktop_number));
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 100, 100));
        static_cast<void>(desk.look());
        const auto old = desk.scene.serial;
        const auto display = random() % 2;
        CHECK(state.begin_present(display, old).value());
        state.presented(display, old);
        CHECK(state.lock_desktop(desk.manager, desk.desktop_number, 0));
        static_cast<void>(desk.look());
        const auto current = desk.scene.serial;
        CHECK(state.begin_present(display, current).value());
        state.presented(display, current);
        for (const auto stale : {old, 0U})
        {
            CHECK(code(state.begin_present(display, stale).status()) == StatusCode::would_block);
        }
        CHECK(desk.done(current) && desk.only(desk.manager, OK_WINDOW_EVENT_LOCKED).size() == 1);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto first = desk.shown(desk.program, 100, 100);
        const auto slow = desk.window(desk.other, toplevel(80, 40)).value();
        const auto key = 30 + random() % 4;
        desk.press(key);
        desk.release(key);
        CHECK(state.show_desktop(desk.manager, desk.greeter));
        desk.draw(desk.other, slow, 80, 40);
        CHECK(state.show_desktop(desk.manager, desk.desktop_number));
        CHECK(state.focused()->number == first && desk.stacking(desk.desktop_number).back() == first);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto first = desk.shown(desk.program, 100, 100);
        for (u32 i = 0; i < OK_WINDOW_MAX_QUEUED / 2 - 1; ++i)
        {
            desk.press(30);
            desk.release(30);
        }
        desk.press(31);
        const auto second = desk.window(desk.other, toplevel(80, 40)).value();
        desk.draw(desk.other, second, 80, 40);
        CHECK(state.focused()->number == second && desk.program.queue_count == OK_WINDOW_MAX_QUEUED);
        const bool close = seed % 2;
        desk.go(close ? 290 : 165, 90);
        desk.press(left_button);
        CHECK(desk.program.queue_lost);
        if (!close)
        {
            desk.go(130 + random() % 50, 90);
        }
        desk.release(left_button);
        desk.release(31);
        CHECK(!desk.at(first).close_unread && desk.at(first).x == 100);
        CHECK(desk.only(desk.program, OK_WINDOW_EVENT_SYNC_LOST).size() == 1);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto first = desk.shown(desk.program, 100, 100);
        desk.go(120, 110);
        desk.press(left_button);
        const auto serial = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).at(0).serial;
        CHECK(state.show_desktop(desk.manager, desk.greeter));
        CHECK(state.show_desktop(desk.manager, desk.desktop_number));
        desk.drain();
        desk.go(130 + random() % 60, 120);
        CHECK(desk.only(desk.program, OK_WINDOW_EVENT_POINTER).size() == 1);
        desk.press(OK_INPUT_BTN_RIGHT);
        desk.release(OK_INPUT_BTN_RIGHT);
        desk.release(left_button);
        const auto buttons = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON);
        CHECK(buttons.size() == 3 && buttons[0].window == first && buttons[0].values[1]);
        CHECK(buttons.back().serial == serial && !buttons.back().values[1]);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 100, 100);
        const auto menu = desk.window(desk.program, popup(top)).value();
        desk.draw(desk.program, menu, 100, 50);
        desk.go(110, 130);
        desk.press(left_button);
        const auto press = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).at(0);
        CHECK(press.window == menu && desk.act(desk.program, top, OK_WINDOW_ACTION_MOVE, press.serial));
        CHECK(desk.destroy_window(desk.program, menu));
        desk.go(150 + random() % 50, 140);
        CHECK(state.focused()->number == top && desk.at(top).x == 100);
        desk.release(left_button);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 100, 100);
        desk.click(110, 110);
        const auto menu = desk.window(desk.program, popup(top)).value();
        desk.draw(desk.program, menu, 100, 50);
        const auto width = 60 + random() % 40;
        const auto next = desk.window(desk.other, toplevel(width, 40)).value();
        desk.draw(desk.other, next, width, 40);
        CHECK(state.focused()->number == next);
        const auto dismissed = desk.only(desk.program, OK_WINDOW_EVENT_DISMISSED);
        CHECK(dismissed.size() == 1 && dismissed[0].window == menu && !dismissed[0].serial);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 100, 100));
        desk.go(120, 120);
        InputDecoder decoder;
        const auto feed = [&](u16 type, u16 code, i32 value) { decoder.feed(state, {0, type, code, value}, {}, 0); };
        feed(OK_INPUT_TYPE_KEY, left_button, 1);
        feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_WHEEL, 1 + random() % 4);
        CHECK(state.show_desktop(desk.manager, desk.greeter));
        CHECK(state.show_desktop(desk.manager, desk.desktop_number));
        desk.drain();
        feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_X, 10);
        feed(OK_INPUT_TYPE_KEY, left_button, 0);
        feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
        const auto events = desk.events(desk.program);
        CHECK(state.pointer_x() == 120 && events.size() == 1 && events[0].type == OK_WINDOW_EVENT_BUTTON);
        feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_X, 10);
        feed(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
        CHECK(state.pointer_x() == 130);
        // An absolute device reports only the axis that changed.
        InputDecoder tablet;
        std::array<display::InputAxis, 2> axes{};
        axes[0].maximum = axes[1].maximum = 65535;
        const auto place = [&](u16 type, u16 code, i32 value) { tablet.feed(state, {0, type, code, value}, axes, 1); };
        place(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_X, 65535);
        place(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_Y, 65535);
        place(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
        place(OK_INPUT_TYPE_ABS, OK_INPUT_ABS_Y, 0);
        CHECK(state.show_desktop(desk.manager, desk.greeter));
        place(OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0);
        CHECK(state.pointer_x() == 799 && state.pointer_y() == 0);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 100, 100);
        desk.go(98, 150);
        desk.press(left_button);
        const auto delta = static_cast<i32>(10 + random() % 30);
        desk.go(98 - delta, 150);
        if (seed % 2)
        {
            desk.release(left_button);
        }
        desk.draw(desk.program, top, 200 + delta, 100, desk.at(top).serial);
        if (!(seed % 2))
        {
            desk.release(left_button);
        }
        CHECK(desk.at(top).x == 100 - delta);
        auto limits = sized<ok_window_set>();
        limits.fields = OK_WINDOW_SET_LIMITS;
        limits.window = top;
        limits.minimum_width = 250;
        CHECK(state.set_window(desk.program, limits));
        desk.draw(desk.program, top, 250, 100, desk.at(top).serial);
        CHECK(desk.at(top).x == 100 - delta);
        // Minimizing asks for the same size again: the answer is still due.
        desk.go(98 - delta, 150);
        desk.press(left_button);
        desk.go(88 - delta, 150);
        desk.release(left_button);
        auto hide = sized<ok_window_set>();
        hide.fields = OK_WINDOW_SET_STATE;
        hide.window = top;
        for (const u32 minimized : {OK_WINDOW_STATE_MINIMIZED, 0U})
        {
            hide.state = minimized;
            CHECK(state.set_window(desk.program, hide));
        }
        desk.draw(desk.program, top, 260, 100, desk.at(top).serial);
        CHECK(desk.at(top).x == 90 - delta);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 100, 100, 400);
        desk.go(325, 90);
        desk.press(left_button);
        desk.go(25, 90);
        desk.release(left_button);
        CHECK(desk.at(top).x == -200);
        auto limits = sized<ok_window_set>();
        limits.window = top;
        limits.fields = OK_WINDOW_SET_LIMITS;
        limits.maximum_width = 90 + random() % 20;
        CHECK(state.set_window(desk.program, limits));
        desk.draw(desk.program, top, limits.maximum_width, 100, desk.at(top).serial);
        CHECK(desk.at(top).x == 0);
        desk.go(5, 90);
        desk.press(left_button);
        desk.go(25, 90);
        desk.release(left_button);
        CHECK(desk.at(top).x == 20);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 50, 100, 740, 100));
        desk.go(750, 125);
        if (seed % 2)
        {
            desk.press(left_button);
        }
        desk.drain();
        const auto width = 600 + random() % 80;
        CHECK(state.set_screen(desk.compositor, Desk::screen(width, 600)));
        const auto moved = desk.only(desk.program, OK_WINDOW_EVENT_POINTER);
        CHECK(moved.size() == 1 && moved[0].values[0] == static_cast<i32>(width) - 51);
        CHECK(moved[0].values[2] && state.set_screen(desk.compositor, Desk::screen(width, 600)));
        CHECK(desk.only(desk.program, OK_WINDOW_EVENT_POINTER).empty());
        desk.release(left_button);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 100, 100));
        static_cast<void>(desk.shown(desk.other, 400, 100));
        desk.press(30);
        const auto serial = desk.only(desk.other, OK_WINDOW_EVENT_KEY).at(0).serial;
        auto request = item(1, serial);
        auto pages = std::make_unique<Buffer>();
        Retired retired{};
        CHECK(state.reserve_clipboard(desk.other, request, *pages));
        CHECK(state.set_clipboard(desk.other, request, pages.release(), retired));
        ++desk.records;
        desk.release(30);
        desk.click(110 + random() % 50, 110);
        desk.click(410, 110);
        CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLIPBOARD).empty());
        // Reading the notification is not reading the item: the focus may go in between.
        for (unsigned i = 0; i < 2; ++i)
        {
            desk.click(110, 110);
            CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLIPBOARD).size() == 1);
            desk.click(410, 110);
            auto late = sized<ok_window_clipboard>();
            CHECK(code(state.read_clipboard(desk.program, late).status()) == StatusCode::permission);
        }
        desk.click(110, 110);
        auto got = sized<ok_window_clipboard>();
        auto* copying = state.read_clipboard(desk.program, got).value();
        CHECK(desk.program.clipboard_unread && desk.program.clipboard_item != got.item);
        desk.unmap(*copying); // Failed copyout.
        desk.click(410, 110);
        desk.click(110, 110);
        CHECK(desk.program.clipboard_unread);
        desk.unmap(*state.read_clipboard(desk.program, got).value());
        state.obtained_clipboard(desk.program, got.item);
        CHECK(desk.only(desk.program, OK_WINDOW_EVENT_CLIPBOARD).empty());
        desk.click(410, 110);
        desk.click(110, 110);
        CHECK(got.item == request.item && desk.only(desk.program, OK_WINDOW_EVENT_CLIPBOARD).empty());
        CHECK(desk.end(desk.manager, desk.desktop_number));
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto first = desk.shown(desk.program, 100, 100);
        const auto second = desk.shown(desk.program, 400, 100);
        desk.go(410, 120);
        desk.drain();
        desk.press(30);
        state.wheel(1, 0, desk.now);
        CHECK(state.ask_close(first));
        bool key = false, wheel = false, close = false;
        for (unsigned i = 0; i < 10; ++i)
        {
            CHECK(state.resize(second, 180 + random() % 30, 100));
            desk.go(420 + i, 120);
            ok_window_event event{};
            CHECK(state.read(desk.program, {&event, 1}).value() == 1);
            key |= event.type == OK_WINDOW_EVENT_KEY;
            wheel |= event.type == OK_WINDOW_EVENT_WHEEL;
            close |= event.type == OK_WINDOW_EVENT_CLOSE && event.window == first;
        }
        CHECK(key && wheel && close);
        desk.release(30);
        desk.drain();
        // The reader stops between the queue and the pointer; a click comes, then a movement.
        desk.press(30);
        desk.go(430, 120);
        ok_window_event event{};
        CHECK(state.read(desk.program, {&event, 1}).value() == 1 && event.type == OK_WINDOW_EVENT_KEY);
        desk.press(left_button);
        desk.go(440, 120);
        desk.release(left_button);
        desk.go(450, 120);
        const auto after = desk.events(desk.program);
        CHECK(after.size() == 3 && after[0].type == OK_WINDOW_EVENT_BUTTON && after[1].values[2] == 40);
        CHECK(after[2].type == OK_WINDOW_EVENT_POINTER && after[2].values[0] == 50);
        desk.release(30);
        // Or between the pointers of two windows.
        desk.drain();
        desk.go(120, 120);
        CHECK(state.read(desk.program, {&event, 1}).value() == 1 && event.window == second && !event.values[2]);
        desk.press(left_button);
        desk.release(left_button);
        desk.go(130, 120);
        const auto order = desk.events(desk.program);
        CHECK(order.size() == 5 && order[2].type == OK_WINDOW_EVENT_BUTTON && order[2].values[2] == 20);
        CHECK(order[4].type == OK_WINDOW_EVENT_POINTER && order[4].values[0] == 30);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        // The shares of a shell and of a greeter are two pages each.
        state.limit({16, 16, 2});
        Connection login{};
        CHECK(state.open(login, 0, nullptr) && state.connect(login, 0, role(OK_WINDOW_ROLE_PROGRAM, desk.greeter)));
        const auto form = desk.window(login, toplevel()).value();
        const auto top = desk.window(desk.program, toplevel()).value();
        const auto ordinary = [&]
        { CHECK(desk.buffer(desk.program, picture(top, 32, 96)) && desk.buffer(desk.program, picture(top, 32, 96))); };
        if (seed % 2)
        {
            ordinary();
        }
        auto screen = desk.buffer(login, picture(form, 32, 96)).value();
        auto* view = state.map_buffer(login, screen.offset, screen.length, false).value();
        CHECK(desk.end(desk.manager, desk.greeter));
        if (!(seed % 2))
        {
            ordinary();
        }
        CHECK(state.pages() == 12);
        Retired retired{};
        state.unmap_buffer(*view, retired);
        CHECK(state.pages() == 12);
        desk.collect(retired);
        CHECK(state.pages() == 8);
        desk.close(login);
        desk.finish();
    }
    {
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 100, 100);
        static_cast<void>(desk.look());
        CHECK(desk.done(desk.scene.serial));
        const auto key = 30 + random() % 5;
        desk.press(key);
        desk.release(key);
        CHECK(!state.readable(desk.compositor) && desk.only(desk.program, OK_WINDOW_EVENT_KEY).size() == 2);
        auto hide = sized<ok_window_set>();
        hide.fields = OK_WINDOW_SET_STATE;
        hide.window = top;
        hide.state = OK_WINDOW_STATE_MINIMIZED;
        CHECK(state.set_window(desk.program, hide) && state.readable(desk.compositor));
        CHECK(desk.look().empty());
        desk.draw(desk.program, top, 180, 100);
        CHECK(!state.readable(desk.compositor));
        hide.state = 0;
        CHECK(state.set_window(desk.program, hide) && state.readable(desk.compositor));
        desk.finish();
    }
    {
        // Each way a press can end over the same control. Only the user's own release is a click.
        for (u32 way = 0; way < 4; ++way)
        {
            Desk desk;
            auto& state = desk.service;
            static_cast<void>(desk.shown(desk.program, 100, 100));
            desk.go(110 + random() % 50, 120);
            desk.drain();
            desk.press(30);
            desk.press(left_button);
            const auto serial = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).at(0).serial;
            if (way == 1)
            {
                state.input_lost(0, desk.now);
            }
            else if (way == 2)
            {
                desk.close(desk.compositor);
                desk.compositor = {};
            }
            else if (way == 3)
            {
                CHECK(state.show_desktop(desk.manager, desk.greeter));
                CHECK(random() % 2 || state.show_desktop(desk.manager, desk.desktop_number));
            }
            desk.release(left_button);
            desk.release(30);
            for (const auto& up : desk.events(desk.program))
            {
                const bool button = up.type == OK_WINDOW_EVENT_BUTTON;
                const bool cancelled = way == 1 || way == 2 || (way == 3 && button);
                CHECK(up.flags == (cancelled && (button || up.type == OK_WINDOW_EVENT_KEY) ? 1U : 0U));
                CHECK(!button || (!up.values[1] && up.serial == serial));
            }
            desk.finish();
        }
    }
    {
        // Another compositor, a mouse at rest: the program under it knows.
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 100, 100));
        desk.go(110, 120);
        desk.close(desk.compositor);
        desk.compositor = {};
        desk.drain();
        CHECK(state.open(desk.compositor, 71, nullptr));
        CHECK(state.connect(desk.compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
        const auto told = desk.only(desk.program, OK_WINDOW_EVENT_POINTER);
        CHECK(told.size() == 1 && told[0].values[0] == 10 && told[0].values[1] == 20 && told[0].values[2] == 1);
        desk.finish();
    }
    {
        // A window takes a chain of menus with it, each to its own place.
        Desk desk;
        auto& state = desk.service;
        const auto top = desk.shown(desk.program, 200, 100);
        std::vector<u32> chain{top};
        for (u32 i = 0; i < 6; ++i)
        {
            auto next = popup(chain.back());
            next.x = static_cast<i32>(random() % 60);
            next.y = static_cast<i32>(random() % 60);
            chain.push_back(desk.window(desk.program, next).value());
            desk.draw(desk.program, chain.back(), 100, 50);
        }
        // A press in the last one closes none of them.
        const auto last = desk.look().back();
        desk.go(last.x + 1, last.y + 1);
        desk.press(left_button);
        const auto button = desk.only(desk.program, OK_WINDOW_EVENT_BUTTON).at(0);
        CHECK(desk.act(desk.program, top, OK_WINDOW_ACTION_MOVE, button.serial));
        const auto by = static_cast<i32>(random() % 80);
        desk.go(last.x + 1 + by, last.y + 1 + by / 2);
        CHECK(desk.at(top).x == 200 + by && desk.at(top).y == 100 + by / 2);
        const auto moved = desk.look();
        CHECK(moved.size() == chain.size());
        for (const auto& shown : moved)
        {
            const auto* over = desk.at(shown.window).above;
            const auto* hit = state.desktop(desk.desktop_number)->index->highest(shown.x, shown.y, false);
            CHECK(hit && (hit == &desk.at(shown.window) || over));
            CHECK(desk.at(shown.window).shown_x == shown.x && desk.at(shown.window).shown_y == shown.y);
        }
        desk.release(left_button);
        desk.finish();
    }
    {
        // Closed in any order, a connection leaves the list of wakes; the others stay, each once.
        Desk desk;
        auto& state = desk.service;
        static_cast<void>(desk.shown(desk.program, 100, 100));
        std::vector<std::unique_ptr<Connection>> clients;
        std::set<const Connection*> due;
        state.take_wakes([](Connection&) {});
        for (u32 i = 0; i < 12; ++i)
        {
            auto& client = *clients.emplace_back(std::make_unique<Connection>());
            CHECK(state.open(client, 1000, nullptr));
            CHECK(state.connect(client, 1000, role(OK_WINDOW_ROLE_PROGRAM, desk.desktop_number)));
            if (random() % 2)
            {
                CHECK(desk.window(client, toplevel()) && desk.window(client, toplevel()));
                due.insert(&client);
            }
        }
        std::shuffle(clients.begin(), clients.end(), random);
        while (clients.size() > 6)
        {
            due.erase(clients.back().get());
            desk.close(*clients.back());
            clients.pop_back();
        }
        usize told = 0;
        state.take_wakes(
            [&](Connection& connection)
            {
                ++told;
                CHECK(due.erase(&connection) == 1);
            }
        );
        CHECK(due.empty());
        desk.press(30);
        state.take_wakes([&](Connection& connection) { CHECK(&connection == &desk.program && ++told); });
        desk.release(30);
        for (auto& client : clients)
        {
            desk.close(*client);
        }
        desk.finish();
    }
    {
        // The lock ends without a manager. The next one polls before it connects.
        Desk desk;
        auto& state = desk.service;
        CHECK(state.lock_desktop(desk.manager, desk.desktop_number, 0));
        desk.close(desk.manager);
        desk.manager = {};
        static_cast<void>(desk.look());
        CHECK(desk.done(desk.scene.serial) && state.open(desk.manager, 0, nullptr) && !state.readable(desk.manager));
        state.take_wakes([](Connection&) {});
        CHECK(state.connect(desk.manager, 0, role(OK_WINDOW_ROLE_MANAGER)) && state.readable(desk.manager));
        bool woken = false;
        state.take_wakes([&](Connection& connection) { woken |= &connection == &desk.manager; });
        CHECK(woken && desk.only(desk.manager, OK_WINDOW_EVENT_LOCKED).size() == 1);
        desk.finish();
    }
    {
        // Whatever a connection asks after its end, the answer is the same.
        Desk desk;
        auto& state = desk.service;
        const auto window = desk.shown(desk.program, 100, 100);
        const bool seat = seed % 2;
        auto& gone = seat ? desk.compositor : desk.program;
        if (seat)
        {
            state.seat_lost();
        }
        else
        {
            CHECK(desk.end(desk.manager, desk.desktop_number) && desk.events(gone).size() == 1);
        }
        Retired retired{};
        WindowIndex index{};
        Window record{};
        Buffer pages{};
        auto desktop = sized<ok_window_desktop>();
        auto create = toplevel();
        auto set = sized<ok_window_set>();
        auto image = picture(window);
        auto clip = item(1, 1);
        auto title = sized<ok_window_title>();
        auto view = sized<ok_window_scene>();
        u64 generation{};
        ok_window_event event{};
        for (const auto& answer :
             {state.connect(gone, 0, role(1 + random() % 4)),
              state.create_desktop(gone, desktop, index),
              state.end_desktop(gone, desk.greeter, retired),
              state.show_desktop(gone, desk.greeter),
              state.lock_desktop(gone, desk.greeter, 0),
              state.unlock_desktop(gone, desk.greeter),
              state.create_window(gone, create, record),
              state.destroy_window(gone, window, retired),
              state.set_window(gone, set),
              state.reserve_buffer(gone, image, pages),
              state.attach_buffer(gone, image, pages),
              state.destroy_buffer(gone, 1, retired),
              state.present(gone, show(window, 1)),
              state.map_buffer(gone, 1U << buffer_offset_shift, 1, false).status(),
              desk.act(gone, window, OK_WINDOW_ACTION_ACTIVATE, 1),
              state.reserve_clipboard(gone, clip, pages),
              state.prepare_clipboard(gone, clip, &pages),
              state.read_clipboard(gone, clip).status(),
              state.set_screen(gone, Desk::screen(800, 600)),
              state.take_scene(gone, view, {}, generation),
              state.frame_done(gone, sized<ok_window_frame>()),
              state.read_title(gone, title),
              state.read(gone, {&event, 1}).status()})
        {
            CHECK(code(answer) == StatusCode::no_device);
        }
        desk.finish();
    }
}

// Random requests from several programs, with input from several devices, a
// compositor on two displays and a manager that comes and goes. After each step
// the counts, charges and links must agree with what the lists hold.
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
    Connection compositor;
    CHECK(service.open(compositor, 71, nullptr));
    CHECK(service.connect(compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
    service.limit({20000, 400, 1000});
    auto screen = Desk::screen(400, 300);
    CHECK(service.set_screen(compositor, screen));
    static_cast<void>(model.desktop(manager, 0, OK_WINDOW_DESKTOP_GREETER));

    // What each program was told: the keys and buttons down, and the focus.
    struct Told
    {
        std::set<std::pair<u32, i32>> down{};
        u32 focus{};
        u32 cancellations{}; // As counted below when it had read everything.
    };

    // The scene as the test derives it, and as the compositor last read it.
    struct View
    {
        u32 desktop{};
        i32 x{}, y{};
        std::vector<std::array<i64, 7>> windows{};
        bool operator==(const View&) const = default;
    };

    const auto view = [&]
    {
        View now{service.shown(), service.pointer_x(), service.pointer_y(), {}};
        const auto* desktop = service.desktop(service.shown());
        for (const auto* window = desktop ? desktop->bottom : nullptr; window; window = window->above)
        {
            i64 x = 0, y = 0;
            bool hidden = false;
            for (const auto* at = window; at; at = at->parent)
            {
                x += at->x;
                y += at->y;
                hidden |= !at->content || (at->state & OK_WINDOW_STATE_MINIMIZED);
            }
            if (!hidden)
            {
                now.windows.push_back(
                    {window->number,
                     x,
                     y,
                     window->content->picture,
                     window->state,
                     window->title_serial,
                     service.focused() == window}
                );
            }
        }
        return now;
    };
    View seen{};
    std::vector<ok_window_scene_window> scene(OK_WINDOW_MAX_DESKTOP_WINDOWS);
    u32 scene_serial = 0;
    // Desktops whose LOCKED is due and how many scenes were read before the
    // lock, and whether one was read since.
    std::map<i32, u32> locking;
    bool looked = false;
    u32 scenes = 0;
    // What each display shows: the ordinal of a scene, or black.
    constexpr u32 black = ~0U;
    std::array<u32, 2> screens{black, black};
    u32 retiring = 0;       // Displays that a lost lease has not blanked yet.
    bool blackened = false; // The newest scene met the cover on some display.
    u64 clock = 1;
    // LOCKED says that nobody sees the desktop, on any display.
    const auto read_locks = [&](bool due = false)
    {
        if (!manager.role)
        {
            return;
        }
        for (const auto& event : model.events(manager))
        {
            CHECK(event.type == OK_WINDOW_EVENT_LOCKED);
            const auto lock = locking.find(event.values[0]);
            CHECK(lock != locking.end());
            for (const u32 shows : screens)
            {
                CHECK(shows == black || shows > lock->second);
            }
            locking.erase(lock);
        }
        CHECK(!due || locking.empty());
    };
    std::array<InputDecoder, 3> decoders{};
    std::set<std::pair<u32, u32>> held; // Device and button, of the pointer's present sequence.
    u32 sequence_on = 0;
    // A desktop switch ends the sequence, whatever is still down.
    const auto follow_switch = [&]
    {
        if (std::exchange(sequence_on, service.shown()) != service.shown())
        {
            held.clear();
        }
    };
    u32 cancellations = 0; // How often releases came from elsewhere than the user.
    const auto reconnect = [&]
    {
        compositor = {};
        CHECK(service.open(compositor, 71, nullptr));
        CHECK(service.connect(compositor, 71, role(OK_WINDOW_ROLE_COMPOSITOR), true));
        seen = {~0U, 0, 0, {}};
        scene_serial = 0;
        decoders = {};
        held.clear();
        ++cancellations;
    };
    const auto compose = [&](u32 what)
    {
        clock += below(300) * 1'000'000;
        if (what < 6)
        {
            auto record = sized<ok_window_scene>();
            CHECK(snapshot(service, compositor, record, scene));
            seen = view();
            CHECK(record.serial != scene_serial && record.count == seen.windows.size());
            scene_serial = record.serial;
            looked = true;
            blackened = false;
            ++scenes;
            std::set<u32> pictures;
            for (u32 i = 0; i < record.count; ++i)
            {
                const auto& window = scene[i];
                CHECK(window.size == sizeof(window));
                CHECK(window.window == seen.windows[i][0] && window.x == seen.windows[i][1]);
                CHECK(window.y == seen.windows[i][2] && window.picture == seen.windows[i][3]);
                CHECK(pictures.insert(window.picture).second && window.damage_count <= OK_WINDOW_MAX_DAMAGE);
                for (u32 at = 0; at < window.damage_count; ++at)
                {
                    const auto& area = window.damage[at];
                    CHECK(area.x + area.width <= window.width && area.y + area.height <= window.height);
                }
                if (below(8) == 0)
                {
                    mappings.push_back(service.map_buffer(compositor, window.offset, window.length, false).value());
                }
            }
        }
        else if (what < 11 && scene_serial)
        {
            auto record = sized<ok_window_frame>();
            record.serial = scene_serial;
            CHECK(service.frame_done(compositor, record));
            bool all = looked && !blackened && !retiring && !service.covered();
            for (const u32 shows : screens)
            {
                all &= shows == black || shows == scenes;
            }
            read_locks(all);
        }
        else if (what == 11)
        {
            if (const auto decision = service.cover(clock))
            {
                service.confirm_cover(decision, true);
                for (u32 display = 0; display < screens.size(); ++display)
                {
                    screens[display] = retiring >> display & 1 ? screens[display] : black;
                }
                CHECK(service.covered());
                read_locks(!retiring);
                looked = false;
            }
        }
        else if (what == 12 && below(5) == 0)
        {
            if (below(2))
            {
                // The seat blanks what it can at once and the rest later.
                for (u32 display = 0; display < screens.size(); ++display)
                {
                    const bool slow = (retiring >> display & 1) || (screens[display] != black && below(2));
                    retiring |= slow ? 1U << display : 0;
                    screens[display] = slow ? screens[display] : black;
                }
                service.seat_lost(retiring, true);
                CHECK(
                    code(service.read_title(compositor, *std::make_unique<ok_window_title>())) == StatusCode::no_device
                );
            }
            model.close(compositor);
            read_locks();
            reconnect();
        }
        else if (what == 13 && retiring)
        {
            const u32 done = 1 + below(3);
            for (u32 display = 0; display < screens.size(); ++display)
            {
                screens[display] = retiring & done & (1U << display) ? black : screens[display];
            }
            retiring &= ~done;
            service.retirement_blanked(done);
            read_locks();
        }
        else if (what < 20)
        {
            const u32 display = below(2);
            const u32 serial = below(4) ? scene_serial : scene_serial - 1;
            if (!(retiring >> display & 1))
            {
                const auto begun = service.begin_present(display, serial);
                if (begun && begun.value())
                {
                    // Only the newest scene, and one composed after every lock.
                    CHECK(looked && serial == scene_serial);
                    screens[display] = scenes;
                    if (below(8)) // Otherwise the flush failed: nobody knows what is on it.
                    {
                        service.presented(display, serial);
                    }
                    else
                    {
                        blackened = true;
                    }
                }
                else if (begun)
                {
                    screens[display] = black;
                    blackened = true;
                }
                else
                {
                    CHECK(code(begun.status()) == StatusCode::would_block);
                }
            }
        }
        read_locks();
    };
    std::map<const Connection*, Told> told;
    // Reads up to `wanted` events, in answers of one to three.
    const auto hear = [&](Connection& connection, usize wanted)
    {
        auto& now = told[&connection];
        // A destroyed recipient cannot receive a release or focus loss.
        const auto gone = [&](u32 number)
        {
            for (auto* window = connection.windows; window; window = window->next)
            {
                if (number == window->number)
                {
                    return false;
                }
            }
            return true;
        };
        std::erase_if(now.down, [&](const auto& key) { return gone(key.first); });
        if (gone(now.focus))
        {
            now.focus = 0;
        }
        std::array<ok_window_event, 3> events{};
        while (wanted)
        {
            const auto count = service.read(connection, {events.data(), 1 + below(events.size())});
            if (!count)
            {
                now.cancellations = cancellations;
                return;
            }
            CHECK(count.value());
            wanted -= count.value() < wanted ? count.value() : wanted;
            for (const auto& event : std::span{events.data(), count.value()})
            {
                const bool pressing = event.type == OK_WINDOW_EVENT_KEY || event.type == OK_WINDOW_EVENT_BUTTON;
                CHECK(!event.flags || (pressing && !event.values[1] && now.cancellations != cancellations));
                if (event.type == OK_WINDOW_EVENT_SYNC_LOST)
                {
                    now.down.clear();
                    now.focus = event.window;
                }
                else if (event.type == OK_WINDOW_EVENT_FOCUS)
                {
                    now.focus = event.values[0] ? event.window : now.focus == event.window ? 0 : now.focus;
                }
                else if (event.type == OK_WINDOW_EVENT_CLIPBOARD)
                {
                    CHECK(service.focused() && service.focused()->connection == &connection);
                }
                else if (pressing)
                {
                    const auto key = std::pair{event.window, event.values[0]};
                    CHECK(event.values[1] ? now.down.insert(key).second : now.down.erase(key) == 1);
                }
            }
        }
    };
    const auto listen = [&](Connection& connection)
    {
        hear(connection, ~usize{0});
        const auto& now = told[&connection];
        CHECK(!service.readable(connection));
        const auto* focus = service.focused();
        CHECK(
            (focus && focus->connection == &connection)
            == (now.focus && connection.windows && focus && focus->number == now.focus)
        );
    };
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
    // The window a point is on, from the lists alone, against the index.
    const auto check_index = [&](const Desktop& desktop)
    {
        for (u32 tries = 2; tries; --tries)
        {
            const i32 at_x = static_cast<i32>(below(500)), at_y = static_cast<i32>(below(400));
            const Window* expected = nullptr;
            for (const auto* window = desktop.bottom; window; window = window->above)
            {
                i64 x = 0, y = 0;
                bool hidden = false;
                for (const auto* at = window; at; at = at->parent)
                {
                    x += at->x;
                    y += at->y;
                    hidden |= !at->content || at->dismissed || (at->state & OK_WINDOW_STATE_MINIMIZED);
                }
                if (hidden)
                {
                    continue;
                }
                CHECK(window->shown && window->shown_x == x && window->shown_y == y);
                const i64 grip = window->parent                              ? 0
                                 : window->state & OK_WINDOW_STATE_MAXIMIZED ? Desk::border
                                                                             : Desk::grip;
                const i64 title = window->parent ? 0 : Desk::title;
                if (at_x >= x - grip && at_x < x + window->content->width + grip && at_y >= y - grip - title
                    && at_y < y + window->content->height + grip)
                {
                    expected = window;
                }
            }
            CHECK(desktop.index->highest(at_x, at_y, false) == expected);
        }
    };

    // Between the reservation of a window and the delivery of its number.
    struct Creation
    {
        Connection* connection{};
        ok_window_create request{};
        std::unique_ptr<Window> record{};
    };

    std::vector<Creation> creations;
    const auto finish_creation = [&](u32 at)
    {
        auto [connection, request, record] = std::move(creations[at]);
        creations.erase(creations.begin() + at);
        const bool publish = below(3);
        CHECK(connection->ended || code(model.destroy_window(*connection, request.window)) == StatusCode::no_device);
        if (service.finish_window(*connection, request, *record, publish))
        {
            CHECK(publish && !connection->ended && connection->windows == record.get());
            CHECK(!request.parent || (record->parent && !record->parent->dismissed));
            static_cast<void>(record.release());
            ++model.records;
        }
        else
        {
            CHECK(!publish || connection->ended || request.parent);
        }
    };
    const auto creations_of = [&](const auto& matches)
    { return static_cast<u32>(std::count_if(creations.begin(), creations.end(), matches)); };
    // With no button held exactly the picture under the pointer knows of it, and
    // a window that is not maximized can be reached by its title.
    const auto check_places = [&]
    {
        follow_switch();
        const auto* shown = service.desktop(service.shown());
        const i32 x = service.pointer_x(), y = service.pointer_y();
        const auto* under = shown ? shown->index->highest(x, y, false) : nullptr;
        if (under
            && (x < under->shown_x || y < under->shown_y
                || x >= under->shown_x + static_cast<i32>(under->content->width)
                || y >= under->shown_y + static_cast<i32>(under->content->height)))
        {
            under = nullptr; // On its frame.
        }
        for (const auto& program : programs)
        {
            for (const auto* window = program->windows; window; window = window->next)
            {
                if (held.empty())
                {
                    CHECK(window->pointer_inside == (window == under));
                    CHECK(
                        window != under
                        || (window->pointer_x == x - window->shown_x && window->pointer_y == y - window->shown_y)
                    );
                }
                if (!window->parent && window->content && !(window->state & OK_WINDOW_STATE_MAXIMIZED))
                {
                    const i32 width = static_cast<i32>(window->content->width);
                    const i32 grabbed = 48 + 3 * Desk::button; // Of its title, with the buttons at the right end.
                    CHECK(window->x >= (width > grabbed ? grabbed - width : 0));
                    CHECK(window->x <= static_cast<i32>(screen.width) - 48);
                    CHECK(window->y >= Desk::title + Desk::border && window->y < static_cast<i32>(screen.height));
                }
            }
        }
    };
    std::set<const Connection*> quiet; // Nothing to read when their wakes were taken.
    const auto everybody = [&](const auto& each)
    {
        each(manager);
        each(compositor);
        for (const auto& program : programs)
        {
            each(*program);
        }
    };
    for (u32 step = 0; step < 6000; ++step)
    {
        quiet.clear();
        service.take_wakes([](Connection&) {});
        everybody([&](const Connection& connection)
                  { service.readable(connection) ? void() : void(quiet.insert(&connection)); });
        for (u32 inputs = below(4); inputs; --inputs)
        {
            follow_switch();
            // Each device reports in parts, between requests and the others' reports.
            const u32 device = below(decoders.size());
            constexpr u32 codes[]{30, 31, key_shift, 58, OK_INPUT_BTN_LEFT, OK_INPUT_BTN_LEFT, OK_INPUT_BTN_RIGHT};
            constexpr std::array<display::InputAxis, 2> axes{{{0, 1000}, {0, 1000}}};
            const auto feed = [&](u32 type, u32 code, i32 value)
            {
                ok_input_event event{};
                event.type = type;
                event.code = code;
                event.value = value;
                event.timestamp_ns = u64{step} * 50'000'000;
                decoders[device].feed(service, event, axes, device);
            };
            const auto places = [&]
            {
                std::vector<std::array<i64, 7>> all;
                return held.empty() ? view().windows : all;
            };
            switch (below(12))
            {
                case 0:
                case 1:
                case 2:
                    feed(OK_INPUT_TYPE_REL, below(2), static_cast<i32>(below(200)) - 100);
                    break;
                case 3:
                    feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_WHEEL, static_cast<i32>(below(3)) - 1);
                    break;
                case 4:
                    feed(OK_INPUT_TYPE_ABS, below(2), static_cast<i32>(below(1000)));
                    break;
                case 5:
                case 6:
                case 7:
                {
                    // Without a button the pointer moves nothing but itself.
                    const auto before = places();
                    feed(OK_INPUT_TYPE_SYN, 0, 0);
                    CHECK(places() == before);
                    break;
                }
                case 8:
                    if (below(20) == 0)
                    {
                        decoders[device] = {};
                        ++cancellations;
                        service.input_lost(device, step * 50);
                        std::erase_if(held, [&](const auto& button) { return button.first == device; });
                        break;
                    }
                    [[fallthrough]];
                case 9:
                    if (const auto* focus = service.focused(); focus && held.empty() && below(6) == 0)
                    {
                        // Take it by the title, perhaps without ever letting go.
                        const i32 room = static_cast<i32>(focus->content->width) - 3 * Desk::button;
                        const i32 at =
                            focus->shown_x + (room > 1 ? static_cast<i32>(below(static_cast<u32>(room))) : 0);
                        feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_X, at - service.pointer_x());
                        feed(OK_INPUT_TYPE_REL, OK_INPUT_REL_Y, focus->shown_y - 2 - service.pointer_y());
                        feed(OK_INPUT_TYPE_KEY, OK_INPUT_BTN_LEFT, OK_INPUT_KEY_PRESSED);
                        held.insert({device, OK_INPUT_BTN_LEFT});
                        feed(OK_INPUT_TYPE_REL, below(2), static_cast<i32>(below(800)) - 400);
                        feed(OK_INPUT_TYPE_SYN, 0, 0);
                        break;
                    }
                    [[fallthrough]];
                default:
                {
                    const u32 code = codes[below(std::size(codes))];
                    const bool pressed = below(2);
                    feed(OK_INPUT_TYPE_KEY, code, pressed ? OK_INPUT_KEY_PRESSED : OK_INPUT_KEY_RELEASED);
                    if (code == OK_INPUT_BTN_LEFT || code == OK_INPUT_BTN_RIGHT)
                    {
                        pressed ? void(held.insert({device, code})) : void(held.erase({device, code}));
                    }
                }
            }
        }
        if (below(200) == 0)
        {
            screen = Desk::screen(200 + below(400), 200 + below(300));
            CHECK(service.set_screen(compositor, screen));
        }
        if (below(100) == 0 && !desktops.empty())
        {
            const u32 number = desktops[below(static_cast<u32>(desktops.size()))];
            CHECK(service.lock_desktop(manager, number, clock));
            locking[static_cast<i32>(number)] = scenes;
            looked = false;
            ++cancellations;
            if (below(4) == 0)
            {
                CHECK(service.unlock_desktop(manager, number));
                locking.erase(static_cast<i32>(number));
            }
        }
        compose(below(40));
        if (below(300) == 0)
        {
            // The desktops and their locks do not depend on the manager's process.
            model.close(manager);
            manager = {};
            for (u32 meanwhile = below(20); meanwhile; --meanwhile)
            {
                compose(below(20));
            }
            CHECK(service.open(manager, 0, nullptr));
            CHECK(service.connect(manager, 0, role(OK_WINDOW_ROLE_MANAGER)));
            CHECK(manager.wake == service.readable(manager));
            read_locks();
        }
        while (!creations.empty() && below(4) == 0)
        {
            finish_creation(below(static_cast<u32>(creations.size())));
        }
        if (below(20) == 0)
        {
            for (const u32 number : desktops)
            {
                if (service.desktop(number)->locked && !locking.contains(static_cast<i32>(number)))
                {
                    CHECK(service.unlock_desktop(manager, number));
                }
            }
        }
        if (below(20) == 0 && !desktops.empty())
        {
            const u32 number = desktops[below(static_cast<u32>(desktops.size()))];
            ++cancellations;
            CHECK(service.show_desktop(manager, number).ok() == !service.desktop(number)->locked);
        }
        const u32 what = below(100);
        if (what < 2 && desktops.size() < OK_WINDOW_MAX_DESKTOPS - 1)
        {
            desktops.push_back(model.desktop(manager, 1000));
        }
        else if (what == 2 && desktops.size() > 1)
        {
            const u32 at = below(static_cast<u32>(desktops.size()));
            ++cancellations;
            const auto ended = model.end(manager, desktops[at]);
            if (locking.contains(static_cast<i32>(desktops[at])))
            {
                CHECK(code(ended) == StatusCode::busy);
            }
            else
            {
                CHECK(ended);
                desktops.erase(desktops.begin() + at);
            }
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
            // A request holds the file, so it ends before the connection.
            for (u32 i = static_cast<u32>(creations.size()); i--;)
            {
                if (creations[i].connection == programs[at].get())
                {
                    finish_creation(i);
                }
            }
            told.erase(programs[at].get());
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
            // Often the one that has the user's attention: it may drag, copy and paste.
            auto& program = service.focused() && below(3) == 0 ? *service.focused()->connection
                                                               : *programs[below(static_cast<u32>(programs.size()))];
            const u32 window = any_window(program);
            const u32 buffer = any_buffer(program, window);
            if (program.ended)
            {
                for (const auto& answer :
                     {model.window(program, toplevel()).status(),
                      model.destroy_window(program, window),
                      model.buffer(program, picture(window)).status(),
                      service.present(program, show(window, buffer)),
                      service.connect(program, 1000, role(OK_WINDOW_ROLE_PROGRAM, service.shown()))})
                {
                    CHECK(code(answer) == StatusCode::no_device);
                }
            }
            switch (below(18))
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
                    if (auto mapped = service.map_buffer(program, u64{buffer} << buffer_offset_shift, 1, true))
                    {
                        mappings.push_back(mapped.value());
                    }
                    break;
                case 11:
                {
                    auto set = sized<ok_window_set>();
                    set.window = window;
                    set.fields = OK_WINDOW_SET_STATE;
                    set.state = below(4);
                    static_cast<void>(service.set_window(program, set));
                    break;
                }
                case 12:
                {
                    auto request = item(below(4) * 3000, program.last_serial);
                    auto record = std::make_unique<Buffer>();
                    if (request.length && !service.reserve_clipboard(program, request, *record))
                    {
                        break;
                    }
                    Retired retired{};
                    CHECK(
                        service.set_clipboard(program, request, request.length ? record.get() : nullptr, retired)
                        || !request.length
                    );
                    if (request.length)
                    {
                        static_cast<void>(record.release());
                        ++model.records;
                    }
                    model.collect(retired);
                    break;
                }
                case 13:
                {
                    auto request = sized<ok_window_clipboard>();
                    if (auto read = service.read_clipboard(program, request); read && read.value())
                    {
                        mappings.push_back(read.value());
                    }
                    break;
                }
                case 14:
                {
                    auto action = sized<ok_window_action>();
                    action.window = window;
                    action.action = 1 + below(3);
                    action.serial = program.last_serial;
                    action.edges = action.action == OK_WINDOW_ACTION_RESIZE ? 1U << below(4) : 0;
                    static_cast<void>(service.act(program, action));
                    break;
                }
                case 15:
                {
                    auto& creation = creations.emplace_back(&program, below(2) ? toplevel() : popup(window));
                    creation.record = std::make_unique<Window>();
                    if (!service.reserve_window(program, creation.request, *creation.record))
                    {
                        creations.pop_back();
                    }
                    break;
                }
                case 16:
                    hear(program, 1 + below(3)); // A small read now and then.
                    break;
                default:
                    static_cast<void>(below(2) ? service.dismiss(window) : service.resize(window, 5, 5));
                    static_cast<void>(service.ask_close(window));
                    listen(program);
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
                        CHECK(!buffer || buffer->state != BufferState::screen || buffer->held);
                        CHECK(!buffer || !buffer->release_unread || buffer->state == BufferState::program);
                        if (buffer)
                        {
                            live.insert(buffer);
                        }
                    }
                    CHECK(shows && (!window->dismissed || !window->content));
                }
                CHECK(
                    count + creations_of([&](const Creation& creation) { return creation.connection == program.get(); })
                    == program->window_count
                );
                windows += program->desktop == &desktop ? count : 0;
            }
            if (desktop.clipboard)
            {
                live.insert(desktop.clipboard);
            }
            const u32 unborn =
                creations_of([&](const Creation& creation) { return creation.connection->desktop == &desktop; });
            CHECK(connections == desktop.connections && windows + unborn == desktop.windows);
            CHECK(!desktop.focus || (!desktop.focus->parent && desktop.focus->content));
            CHECK(service.shown() != number || service.focused() == desktop.focus);
            // A popup is above its parent, and nothing foreign is between.
            const Window* root = nullptr;
            std::set<const Window*> roots, seen;
            for (const auto* window = desktop.bottom; window; window = window->above)
            {
                CHECK(desktop.index->rank(*window) == seen.size());
                CHECK(desktop.index->slots[window->number % OK_WINDOW_MAX_DESKTOP_WINDOWS] == window);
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
            check_index(desktop);
        }
        live.insert(mappings.begin(), mappings.end());
        std::set<u32> numbers;
        for (const auto* buffer : live)
        {
            CHECK(!buffer->picture || numbers.insert(buffer->picture).second);
        }
        // Nothing changes on the screen without the compositor being told.
        CHECK(service.readable(compositor) || view() == seen);
        for (const auto* buffer : live)
        {
            pages += buffer->pages + buffer_tables(buffer->pages);
        }
        CHECK(pages == service.pages() && pages <= 19000);
        check_places();
        // Whoever has something new to read is woken.
        everybody([&](const Connection& connection)
                  { CHECK(connection.wake || !quiet.contains(&connection) || !service.readable(connection)); });
    }
    while (!creations.empty())
    {
        finish_creation(0);
    }
    // Everything goes up with the compositor, and every program knows.
    model.close(compositor);
    ++cancellations;
    service.retirement_blanked(3);
    if (const auto decision = service.cover(clock))
    {
        service.confirm_cover(decision, true);
    }
    screens = {black, black};
    read_locks(true);
    for (auto& program : programs)
    {
        if (!program->ended)
        {
            listen(*program);
            CHECK(told[program.get()].down.empty());
        }
        model.close(*program);
    }
    for (auto* buffer : mappings)
    {
        model.unmap(*buffer);
    }
    for (const u32 number : desktops)
    {
        CHECK(model.end(manager, number));
    }
    CHECK(model.records == 0 && service.pages() == 0);
}

// ---- The node --------------------------------------------------------------------

struct Machine
{
    static constexpr usize page = 4096, pages = 16384;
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
        CHECK(frames.initialize({&region, 1}, page, metadata.bytes) && slab.initialize(frames, 1024, 0));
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

    Program(Machine& from, u32 uid, u32 pid = 1)
        : machine(from)
    {
        call.pid = pid;
        call.euid = uid;
        auto opening = call;
        if (reserved_open(pid, uid))
        {
            opening.flags |= module_call_window_service;
        }
        auto handle = machine.table.open_node(machine.node, 2, opening);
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

    i64 read(void* events, usize bytes)
    {
        u64 position = 0;
        return file->operations->read(*file, call, reinterpret_cast<uptr>(events), bytes, position);
    }

    u32 poll()
    {
        return file->operations->poll(*file, &call);
    }
};

void through_the_node(Machine& machine)
{
    const usize free_before = machine.free();
    Program manager(machine, 0), program(machine, 1000);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    for (auto draft : {1U, 2U})
    {
        for (auto role_id : {OK_WINDOW_ROLE_PROGRAM, OK_WINDOW_ROLE_COMPOSITOR})
        {
            auto old = role(role_id);
            old.version = draft;
            CHECK(program(OK_WINDOW_IOC_CONNECT, old) == -OK_EOPNOTSUPP);
        }
    }
    // The drafts had shorter records. This version has one size for each.
    const auto shorter = [&](u32 request, auto record)
    {
        for (u32 size = 0; size < sizeof(record); size += 4)
        {
            record.size = size;
            CHECK(manager(request, record) == -OK_EINVAL);
        }
    };
    shorter(OK_WINDOW_IOC_CONNECT, role(OK_WINDOW_ROLE_MANAGER));
    shorter(OK_WINDOW_IOC_CREATE_WINDOW, toplevel());
    shorter(OK_WINDOW_IOC_SET_SCREEN, Desk::screen(800, 600));
    shorter(OK_WINDOW_IOC_FRAME_DONE, sized<ok_window_frame>());
    shorter(OK_WINDOW_IOC_GET_BUDGET, sized<ok_window_budget>());
    shorter(OK_WINDOW_IOC_GET_OUTPUT, sized<ok_window_output>());
    shorter(OK_WINDOW_IOC_GET_TOPLEVEL, sized<ok_window_toplevel>());
    CHECK(manager.number(OK_WINDOW_IOC_CONNECT, 0) == -OK_EFAULT && manager.number(1, 0) == -OK_ENOTTY);
    connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == -OK_EPERM && manager(OK_WINDOW_IOC_CONNECT, connect) == 0);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    // An answer that cannot be stored leaves nothing behind.
    during_copy = [&]
    {
        auto list = sized<ok_window_desktops>();
        CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, list) && !list.count);
        CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, 1) == -OK_ENXIO);
        stores_until_fault = 0;
    };
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == -OK_EFAULT && !manager.poll());
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, 1) == -OK_ENXIO);
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == 0 && program.poll() == 0);

    struct Extended
    {
        ok_window_desktops list;
        u8 tail[128];
    } extended{};

    extended.list.size = sizeof(extended);
    extended.tail[127] = 1;
    CHECK(manager(OK_WINDOW_IOC_GET_DESKTOPS, extended) == -OK_EINVAL);
    extended.tail[127] = 0;
    CHECK(!manager(OK_WINDOW_IOC_GET_DESKTOPS, extended) && extended.list.size == sizeof(extended));
    CHECK(extended.list.count == 1 && extended.list.entries[0].size == sizeof(ok_window_desktop_info));
    shorter(OK_WINDOW_IOC_GET_DESKTOPS, sized<ok_window_desktops>());

    ok_window_event events[4]{};
    CHECK(program.read(events, sizeof(events)) == -OK_EAGAIN && program.read(events, 55) == -OK_EINVAL);
    auto window = toplevel();
    std::mt19937 orders(13);
    for (unsigned i = 0; i < 12; ++i)
    {
        during_copy = [&]
        {
            CHECK(!program.poll() && program.read(events, sizeof(events)) == -OK_EAGAIN);
            const auto& client = *static_cast<Connection*>(program.file->private_data);
            CHECK(!client.windows && client.window_count == 1);
            CHECK(program.number(OK_WINDOW_IOC_DESTROY_WINDOW, i + 1) == -OK_ENXIO);
            stores_until_fault = 0;
        };
        window.width = 50 + orders() % 100;
        CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, window) == -OK_EFAULT);
        CHECK(!during_copy && !program.poll());
    }
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0 && program.poll() == module_poll_in);
    CHECK(program.read(nullptr, sizeof(events)) == -OK_EFAULT);
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].window == window.window);

    // 1280 x 800: more data pages than one table page names.
    const usize before_buffer = machine.free();
    auto buffer = picture(window.window, 1280, 800);
    auto& connection = *static_cast<Connection*>(program.file->private_data);
    during_copy = [&]
    {
        auto guessed = show(window.window, 1);
        CHECK(program(OK_WINDOW_IOC_PRESENT, guessed) == -OK_ENXIO);
        ModuleMapping premature{};
        CHECK(program.file->operations->mmap(*program.file, program.call, {4096, 4096, 3, 1}, premature) == -OK_ENXIO);
        CHECK(program.number(OK_WINDOW_IOC_DESTROY_BUFFER, 1) == -OK_ENXIO);
        stores_until_fault = 0;
    };
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == -OK_EFAULT && machine.free() == before_buffer);
    CHECK(!during_copy && !connection.account->pages && !connection.desktop->pages && !connection.windows->buffers[0]);

    // Losing the window during copy drops only its reference.
    auto parent = toplevel();
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, parent) == 0);
    auto menu = popup(parent.window);
    during_copy = [&] { CHECK(program.number(OK_WINDOW_IOC_DESTROY_WINDOW, parent.window) == 0); };
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, menu) == -OK_ENXIO && !program.poll());
    auto closing = toplevel();
    CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, closing) == 0);
    auto lost = picture(closing.window);
    during_copy = [&] { CHECK(program.number(OK_WINDOW_IOC_DESTROY_WINDOW, closing.window) == 0); };
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, lost) == -OK_ENXIO && !connection.account->pages);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0 && buffer.length == 1280 * 800 * 4);
    auto big = picture(window.window, 1280, 840);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, big) == -OK_EOVERFLOW);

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

    // A single wake batch includes both readers before either is called.
    Program peer(machine, 1000);
    CHECK(peer(OK_WINDOW_IOC_CONNECT, connect) == 0);
    wake_peer = static_cast<Connection*>(program.file->private_data);
    const usize woken = wakes;
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0 && wakes == woken + 2);
    wake_peer = nullptr;
    peer.close();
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
    CHECK(second.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    second.close();
    CHECK(machine.free() == free_before);
}

void greeter_reserve(Machine& machine)
{
    static_assert(Machine::page * Machine::pages == 64 * 1024 * 1024);
    const auto filled = fill_checkpoints.load(), discarded = discard_checkpoints.load();
    usize pages = 0;
    const auto before = machine.free();
    Program manager(machine, 0);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0);
    std::vector<std::unique_ptr<Program>> clients;
    const auto usage = [] { return native_module_loader().module_memory().usage(memory::kernel_memory_slot).pages; };
    for (u32 i = 0; i < 4; ++i)
    {
        auto desktop = sized<ok_window_desktop>();
        desktop.uid = 1000 + i;
        desktop.flags = i == 3 ? OK_WINDOW_DESKTOP_GREETER : 0;
        CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
        clients.push_back(std::make_unique<Program>(machine, desktop.uid, 10 + i));
        auto& client = *clients.back();
        connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
        auto window = toplevel();
        CHECK(client(OK_WINDOW_IOC_CONNECT, connect) == 0 && client(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
        // Two pictures charge 2,044 data pages and four tables.
        auto buffer = picture(window.window, 1024, 1022);
        CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
        pages += buffer.height;
        if (i == 2)
        {
            CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == -OK_ENOSPC);
            --buffer.height;
        }
        CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
        CHECK(buffer.length == u64{buffer.height} * Machine::page);
        pages += buffer.height;
        CHECK(fill_checkpoints.load() - filled >= pages);
        CHECK(usage() == (i + 1) * 2048 + (i < 2));
        ModuleMapping mapping{};
        auto& operations = *client.file->operations;
        CHECK(operations.mmap(*client.file, client.call, {buffer.offset, buffer.length, 3, 1}, mapping) == 0);
        CHECK(!mapping.service_picture && !mapping.read_only);
        operations.map_close(*client.file, mapping.object);
    }
    for (auto& client : clients)
    {
        auto* desktop = static_cast<Connection*>(client->file->private_data)->desktop;
        CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop->number) == 0);
        client->close();
    }
    manager.close();
    CHECK(usage() == 1 && machine.free() == before);
    CHECK(discard_checkpoints.load() - discarded >= pages);
}

class FakeKeyboard final : public display::InputDevice
{
public:
    std::vector<display::InputRecord> pending{};
    bool lost{};

    [[nodiscard]] u32 capabilities() const override
    {
        return (1U << OK_INPUT_TYPE_KEY) | (1U << OK_INPUT_TYPE_REL);
    }

    usize poll(std::span<display::InputSample> events) override
    {
        if (std::exchange(lost, false))
        {
            pending.clear();
            report_loss();
            return 0;
        }
        const usize count = std::min(events.size(), pending.size());
        for (usize i = 0; i < count; ++i)
        {
            events[i] = {pending[i], display::InputOrigin::poll};
        }
        pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(count));
        return count;
    }

    void type(u16 code, i32 value)
    {
        pending.push_back({OK_INPUT_TYPE_KEY, code, value});
        pending.push_back({OK_INPUT_TYPE_SYN, OK_INPUT_SYN_REPORT, 0});
    }
};

FakeKeyboard keyboard, second_keyboard;

class FakeScreen final : public display::ScanoutDevice
{
public:
    std::array<u32, 8> pixels{};
    usize flushes{};
    Program* waiting{};
    bool fail{};
    bool busy{};
    usize stops{};
    std::array<u32, 8> host{};

    [[nodiscard]] display::ScanoutMode mode() const override
    {
        return {4, 2, 16, 0, false};
    }

    u32* framebuffer() override
    {
        return pixels.data();
    }

    Status activate() override
    {
        CHECK(host == (std::array<u32, 8>{}) && pixels == host);
        return {};
    }

    Status flush(u32, u32, u32 width, u32 height) override
    {
        ++flushes;
        CHECK(!waiting || !waiting->poll());
        CHECK(width == 4 && height == 2);
        if (fail)
        {
            return Status::io_error("display stalled");
        }
        host = pixels;
        return {};
    }

    Status deactivate() override
    {
        ++stops;
        CHECK(host == (std::array<u32, 8>{}));
        return busy ? Status::io_error("deactivation stalled") : Status::success();
    }
};

FakeScreen fake_screen, second_screen;

// The seat's input goes to the windows while a compositor is connected, and to
// /dev/input when none is.
void through_the_seat(Machine& machine)
{
    auto& seat = display::seat();
    const u32 index = seat.add_input(keyboard, "keyboard").value();
    CHECK(seat.add_input(second_keyboard, "second keyboard").value() == 1);
    const auto alive = [](display::SeatPid) { return true; };
    CHECK(seat.acquire(7, alive) && seat.recent_holder() == 7);
    Program manager(machine, 0), program(machine, 1000), compositor(machine, 71, 7), intruder(machine, 0, 8);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    auto window = toplevel();
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0 && manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == 0 && program(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
    auto buffer = picture(window.window);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
    auto present = show(window.window, buffer.buffer);
    CHECK(program(OK_WINDOW_IOC_PRESENT, present) == 0);
    ok_window_event events[8]{};
    CHECK(program.read(events, sizeof(events)) == 2 * sizeof(events[0]) && program.poll() == 0);

    // Unplug after the driver has handed off Shift up and its SYN.
    std::array<ok_input_event, 4> raw{};
    keyboard.type(key_shift, 1);
    CHECK(!seat.service(1));
    CHECK(seat.input_readable(7, index) && seat.read_input(7, index, 1, raw).value() == 2 && program.poll() == 0);
    CHECK(raw[0].code == key_shift && raw[0].value == 1);
    keyboard.type(key_shift, 0);
    CHECK(!seat.service(2));
    const auto before_loss = seat.input_info(index).value();
    CHECK(before_loss.queued == 2 && !before_loss.dropped);
    keyboard.lost = true;
    CHECK(!seat.service(3));
    const auto after_loss = seat.input_info(index).value();
    CHECK(!after_loss.queued && after_loss.dropped == before_loss.queued);
    CHECK(code(seat.read_input(7, index, 4, raw).status()) == StatusCode::would_block);
    CHECK(!seat.input_dropped(1));

    // Before CONNECT, Shift surrounds A across two queues. Device 0 wins a tie.
    second_keyboard.type(key_shift, 1);
    CHECK(!seat.service(100'000));
    keyboard.type(30, 1);
    keyboard.type(30, 0);
    CHECK(!seat.service(200'000));
    second_keyboard.type(key_shift, 0);
    keyboard.type(32, 1);
    keyboard.type(32, 0);
    CHECK(!seat.service(300'000) && seat.input_readable(7, index));
    connect = role(OK_WINDOW_ROLE_COMPOSITOR);
    CHECK(intruder(OK_WINDOW_IOC_CONNECT, connect) == -OK_EPERM && compositor(OK_WINDOW_IOC_CONNECT, connect) == 0);
    auto screen = Desk::screen(800, 600);
    CHECK(compositor(OK_WINDOW_IOC_SET_SCREEN, screen) == 0 && program(OK_WINDOW_IOC_SET_SCREEN, screen) == -OK_EPERM);
    CHECK(!seat.input_readable(7, index));
    const usize before_merge = wakes;
    CHECK(code(seat.read_input(7, index, 400'000, raw).status()) == StatusCode::would_block);
    CHECK(wakes == before_merge + 1); // One program wake across all three spans.
    CHECK(program.read(events, sizeof(events)) == 6 * sizeof(events[0]));
    CHECK(events[0].values[0] == key_shift && events[1].values[0] == 30 && events[2].values[0] == 30);
    CHECK(events[1].modifiers == OK_WINDOW_MODIFIER_SHIFT && events[3].values[0] == 32);
    CHECK(events[4].modifiers == OK_WINDOW_MODIFIER_SHIFT && events[5].values[0] == key_shift && !events[5].modifiers);

    // Keyboard 0's simultaneous press precedes keyboard 1's loss.
    second_keyboard.type(key_shift, 1);
    CHECK(!seat.service(410'000));
    keyboard.type(key_shift, 1);
    second_keyboard.lost = true;
    CHECK(!seat.service(420'000));
    CHECK(!seat.input_dropped(1));
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1]);
    keyboard.type(key_shift, 0);
    CHECK(!seat.service(430'000));
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && !events[0].values[1]);

    // A lost keyboard leaves neither rescue modifiers nor unfinished motion.
    auto pointer = sized<ok_window_scene>();
    ok_window_scene_window visible{};
    pointer.capacity = 1;
    pointer.windows = reinterpret_cast<uptr>(&visible);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, pointer) == 0);
    const auto x = pointer.pointer_x;
    second_keyboard.type(display::chord_left_ctrl, 1);
    second_keyboard.type(display::chord_left_alt, 1);
    second_keyboard.pending.push_back({OK_INPUT_TYPE_REL, OK_INPUT_REL_X, 15});
    CHECK(!seat.service(500'000));
    second_keyboard.lost = true;
    CHECK(!seat.service(600'000));
    CHECK(program.read(events, sizeof(events)) == 4 * sizeof(events[0]));
    CHECK(!events[2].values[1] && !events[3].values[1] && !events[3].modifiers);
    second_keyboard.type(display::chord_key, 1);
    second_keyboard.type(display::chord_key, 0);
    CHECK(!seat.service(700'000) && seat.holds(7));
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, pointer) == 0 && pointer.pointer_x == x);
    auto input_frame = sized<ok_window_frame>();
    input_frame.serial = pointer.serial;
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, input_frame) == 0);
    CHECK(program.read(events, sizeof(events)) == 3 * sizeof(events[0]));
    keyboard.type(31, 1);
    keyboard.type(31, 0);
    const usize woken = wakes;
    CHECK(code(seat.read_input(7, index, 2'000'000, raw).status()) == StatusCode::would_block);
    CHECK(!seat.input_readable(7, index));
    static_cast<void>(seat.service(2'000'000));
    CHECK(wakes > woken && !seat.input_readable(7, index) && program.poll() == module_poll_in);
    CHECK(code(seat.read_input(7, index, 2, raw).status()) == StatusCode::would_block);
    CHECK(program.read(events, sizeof(events)) == 2 * sizeof(events[0]) && events[0].values[0] == 31);
    CHECK(events[0].milliseconds == 2 && events[1].values[1] == 0);
    auto action = sized<ok_window_action>();
    action.window = window.window;
    action.action = OK_WINDOW_ACTION_ACTIVATE;
    action.serial = events[0].serial;
    CHECK(program(OK_WINDOW_IOC_ACT, action) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_LOCK, desktop.desktop) == -OK_ENXIO); // No login screen.
    CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, desktop.desktop) == 0);

    // The clipboard over a page's end; a bad address changes nothing.
    std::vector<char> text(5000), back(6000);
    for (usize at = 0; at < text.size(); ++at)
    {
        text[at] = static_cast<char>(at * 7);
    }
    const usize before = machine.free();
    auto copied = item(5000, events[0].serial);
    CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, copied) == -OK_EFAULT && machine.free() == before);
    copied.data = reinterpret_cast<uptr>(text.data());
    copied.serial = events[0].serial + 1;
    CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, copied) == -OK_EPERM && machine.free() == before);
    copied.serial = events[0].serial;
    CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, copied) == 0 && copied.item == 1);
    {
        Program reader(machine, 1000, 37);
        auto join = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
        auto target = toplevel();
        CHECK(!reader(OK_WINDOW_IOC_CONNECT, join) && !reader(OK_WINDOW_IOC_CREATE_WINDOW, target));
        auto pixels = picture(target.window);
        CHECK(!reader(OK_WINDOW_IOC_CREATE_BUFFER, pixels));
        auto draw = show(target.window, pixels.buffer);
        CHECK(!reader(OK_WINDOW_IOC_PRESENT, draw));
        const auto& recipient = *static_cast<Connection*>(reader.file->private_data);
        auto get = sized<ok_window_clipboard>();
        get.data = reinterpret_cast<uptr>(back.data());
        get.length = 5;
        for (int store : {0, 1})
        {
            stores_until_fault = store; // Data first, then the reply.
            CHECK(reader(OK_WINDOW_IOC_GET_CLIPBOARD, get) == -OK_EFAULT);
            CHECK(recipient.clipboard_unread && !recipient.clipboard_item);
        }
        CHECK(
            !reader(OK_WINDOW_IOC_GET_CLIPBOARD, get) && recipient.clipboard_item == 1 && !recipient.clipboard_unread
        );
        reader.close();
    }
    const usize with_item = machine.free();
    for (const u32 length : {0U, 7U})
    {
        auto replacement = item(length, events[0].serial);
        replacement.data = reinterpret_cast<uptr>(text.data());
        read_only_record = reinterpret_cast<uptr>(&replacement);
        CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, replacement) == -OK_EFAULT);
        read_only_record = 0;
        stores_until_fault = 0; // The output becomes inaccessible after validation.
        CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, replacement) == -OK_EFAULT && machine.free() == with_item);
    }
    auto pasted = sized<ok_window_clipboard>();
    CHECK(manager(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == -OK_EPERM);
    CHECK(program(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == 0 && pasted.length == 5000 && pasted.item == 1);
    // The answer with room added is the second request.
    std::vector<std::byte> twice(pasted.length);
    pasted.data = reinterpret_cast<uptr>(twice.data());
    CHECK(program(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == 0 && pasted.item == 1);
    CHECK(!std::memcmp(twice.data(), text.data(), text.size()));
    pasted = sized<ok_window_clipboard>();
    pasted.length = 5;
    CHECK(program(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == -OK_EFAULT);
    pasted.data = reinterpret_cast<uptr>(back.data());
    CHECK(program(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == 0 && pasted.length == 5000 && back[4] == text[4] && !back[5]);
    pasted = sized<ok_window_clipboard>();
    pasted.length = 6000;
    pasted.data = reinterpret_cast<uptr>(back.data());
    CHECK(program(OK_WINDOW_IOC_GET_CLIPBOARD, pasted) == 0 && std::equal(text.begin(), text.end(), back.begin()));
    CHECK(!back[5000] && std::string_view(pasted.type) == "text/plain");
    copied = item(0, events[0].serial);
    CHECK(program(OK_WINDOW_IOC_SET_CLIPBOARD, copied) == 0 && copied.item == 2 && machine.free() == before);

    // Cross the old 32-bit limit even with one live picture at a time.
    for (u32 i = 0; i < 16; ++i)
    {
        auto next = picture(window.window);
        CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, next) == 0);
        present.buffer = next.buffer;
        CHECK(program(OK_WINDOW_IOC_PRESENT, present) == 0);
        CHECK(program.number(OK_WINDOW_IOC_DESTROY_BUFFER, buffer.buffer) == 0);
        buffer = next;
    }
    CHECK(compositor.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_SCENE);
    CHECK(compositor.poll() == 0);
    std::vector<ok_window_scene_window> windows(300);
    const auto address = reinterpret_cast<uptr>(windows.data());
    auto scene = sized<ok_window_scene>();
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_ENOSPC && machine.free() == before);
    scene.capacity = 300;
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT);
    scene.windows = address;
    CHECK(manager(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EPERM && machine.free() == before);
    read_only_record = reinterpret_cast<uptr>(&scene);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT && !windows[0].window);
    read_only_record = 0;
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && machine.free() == before);
    CHECK(windows[0].damage_count && scene.serial == pointer.serial + 1);
    CHECK(scene.count == 1 && windows[0].window == window.window && windows[1].window == 0);
    auto& operations = *compositor.file->operations;
    ModuleMapping mapping{};
    const auto& seen = windows[0];
    CHECK(operations.mmap(*compositor.file, compositor.call, {seen.offset, seen.length, 3, 1}, mapping) == -OK_EACCES);
    CHECK(seen.picture >= 16 && seen.offset <= ~u32{0} && seen.offset % 4096 == 0);
    const auto narrow = static_cast<u32>(seen.offset / 4096) << 12;
    CHECK(operations.mmap(*compositor.file, compositor.call, {narrow, seen.length, 1, 1}, mapping) == 0);
    ModuleFault fault{};
    CHECK(mapping.read_only && operations.fault(*compositor.file, mapping.object, 0, fault) == 0);
    ModuleMapping own{};
    CHECK(operations.mmap(*program.file, program.call, {buffer.offset, buffer.length, 3, 1}, own) == 0);
    CHECK(own.object != mapping.object && !own.read_only);
    constexpr uptr base = 0x100000;
    auto& translations = areas.backend();
    const auto add = [&](Program& owner, const ModuleMapping& map)
    {
        CHECK(translations.reference(owner.file));
        CHECK(areas.add(&owner, base, 1, owner.file, map.object, 0, arch::execution::page_read, map.read_only));
    };
    add(compositor, mapping);
    add(program, own);
    int child{};
    CHECK(areas.drain([&](auto& pending, usize& cursor) { return areas.copy(&compositor, &child, pending, cursor); }));
    const auto touch = [&](const void* owner)
    {
        auto ticket = areas.prepare(owner, base);
        CHECK(ticket);
        CHECK(operations.fault(*ticket->file, ticket->object, ticket->page, fault) == 0);
        CHECK(areas.commit(*ticket, {0, fault.frame.address, 0, 0, 0}) == user::ModuleCommit::installed);
        CHECK(areas.finish(*ticket));
    };
    touch(&compositor);
    touch(&child);
    touch(&program);
    auto title = sized<ok_window_title>();
    title.window = window.window;
    CHECK(compositor(OK_WINDOW_IOC_GET_TITLE, title) == 0 && !title.title[0]);
    CHECK(program(OK_WINDOW_IOC_GET_TITLE, title) == -OK_EPERM);
    auto frame = sized<ok_window_frame>();
    frame.serial = scene.serial + 1;
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == -OK_EINVAL);
    frame.serial = scene.serial;
    static_cast<void>(program.read(events, sizeof(events)));
    auto replacement = picture(window.window);
    CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, replacement) == 0);
    present.buffer = replacement.buffer;
    CHECK(program(OK_WINDOW_IOC_PRESENT, present) == 0);
    read_only_record = reinterpret_cast<uptr>(&scene);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT);
    read_only_record = 0;
    CHECK(!program.poll() && compositor.poll() == module_poll_in);
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0);
    CHECK(program.read(events, sizeof(events)) == 2 * sizeof(events[0]));
    CHECK(events[0].type == OK_WINDOW_EVENT_BUFFER_RELEASED && events[1].type == OK_WINDOW_EVENT_FRAME);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && seen.damage_count);

    // Loss cancels the close grab before the driver's later release.
    const auto close_x = seen.x + static_cast<i32>(seen.width) - 1;
    keyboard.pending.push_back({OK_INPUT_TYPE_REL, OK_INPUT_REL_X, close_x - scene.pointer_x});
    keyboard.pending.push_back({OK_INPUT_TYPE_REL, OK_INPUT_REL_Y, seen.y - 1 - scene.pointer_y});
    keyboard.type(left_button, 1);
    CHECK(!seat.service(3'000'000));
    keyboard.lost = true;
    CHECK(!seat.service(4'000'000));
    keyboard.type(left_button, 0);
    CHECK(!seat.service(5'000'000) && !program.poll());
    keyboard.type(left_button, 1);
    keyboard.type(left_button, 0);
    CHECK(!seat.service(6'000'000));
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_CLOSE);

    // A compositor that hangs while its desktop is locked: the kernel blanks the
    // screen, and shows nothing that was composed before.
    constexpr u64 second = 1'000'000'000;
    desktop.uid = 0;
    desktop.flags = OK_WINDOW_DESKTOP_GREETER;
    const u32 user = desktop.desktop;
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0 && seat.add_scanout(fake_screen, "screen"));
    // No active scanout: the watchdog completes without reporting a blank.
    now_ns = 0;
    CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0 && !seat.service(second));
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && !events[0].values[1]);
    CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, user) == 0 && manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, user) == 0);
    stores_until_fault = 0; // The first array page.
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT && compositor.poll() == module_poll_in);
    stores_until_fault = 1; // The header after a complete array.
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT && compositor.poll() == module_poll_in);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    static_cast<void>(program.read(events, sizeof(events)));
    auto* const pixels = seat.reserve_buffer(7, 0, 4, 2, OK_DISPLAY_FORMAT_XRGB8888, 0).value();
    CHECK(seat.commit_buffer(*pixels, {}));
    std::array<u32, 8> picture_of_desktop;
    picture_of_desktop.fill(0x123456);
    const auto flip = [&](u64 now, u32 flags = 0)
    {
        return seat.present(
            7,
            0,
            pixels->handle,
            flags,
            now,
            [&](const display::BufferStorage&, usize)
            { return reinterpret_cast<const std::byte*>(picture_of_desktop.data()); },
            scene.serial
        );
    };
    fake_screen.host.fill(0x123456);
    fake_screen.pixels = fake_screen.host;
    fake_screen.fail = true;
    CHECK(!flip(second) && !seat.active(0));
    fake_screen.fail = false;
    CHECK(flip(second) && fake_screen.pixels == picture_of_desktop);
    CHECK(seat.add_scanout(second_screen, "second"));
    auto* const other = seat.reserve_buffer(7, 1, 4, 2, OK_DISPLAY_FORMAT_XRGB8888, 0).value();
    CHECK(seat.commit_buffer(*other, {}));
    CHECK(seat.present(
        7,
        1,
        other->handle,
        0,
        second,
        [&](const display::BufferStorage&, usize)
        { return reinterpret_cast<const std::byte*>(picture_of_desktop.data()); },
        scene.serial
    ));
    now_ns = 2 * second;
    CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0 && manager.poll() == 0);
    CHECK(
        seat.service(3 * second - 1) == 0 && code(flip(3 * second - 1).status()) == StatusCode::would_block
        && fake_screen.pixels == picture_of_desktop
    );
    const usize flushes = fake_screen.flushes;
    fake_screen.waiting = second_screen.waiting = &manager;
    second_screen.fail = true;
    CHECK(seat.service(3 * second) == 0 && fake_screen.pixels == (std::array<u32, 8>{}));
    CHECK(!manager.poll() && second_screen.host == picture_of_desktop);
    fake_screen.fail = true;
    second_screen.fail = false;
    CHECK(seat.service(3 * second + 1) == 0 && second_screen.host == fake_screen.host);
    fake_screen.fail = false;
    fake_screen.waiting = second_screen.waiting = nullptr;
    CHECK(fake_screen.flushes == flushes + 1 && manager.poll() == module_poll_in);
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_LOCKED);
    CHECK(events[0].values[0] == static_cast<i32>(user) && events[0].values[1] == 1 && manager.poll() == 0);
    read_only_record = reinterpret_cast<uptr>(&scene);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT && compositor.poll() == module_poll_in);
    read_only_record = 0;
    stores_until_fault = 0; // No windows on the greeter: fail the final header.
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_EFAULT && compositor.poll() == module_poll_in);
    const auto black = flip(4 * second, OK_DISPLAY_PRESENT_EVENT);
    CHECK(black && fake_screen.pixels == (std::array<u32, 8>{}));
    ok_display_event vblank{};
    CHECK(seat.read_display_events(7, 0, black.value().deadline_ns, {&vblank, 1}).value() == 1);
    CHECK(vblank.type == OK_DISPLAY_EVENT_VBLANK && vblank.sequence == black.value().sequence);
    frame.serial = scene.serial + 1; // The late failure consumed this serial.
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0);
    const auto after_black = program.read(events, sizeof(events));
    CHECK(after_black == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_FOCUS);
    // A newer lock during the store invalidates an otherwise good answer.
    during_copy = [&]
    {
        CHECK(flip(4 * second) && fake_screen.host == (std::array<u32, 8>{}));
        CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
    };
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && compositor.poll() == module_poll_in);
    CHECK(flip(4 * second) && fake_screen.host == (std::array<u32, 8>{}));
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.count == 0 && scene.desktop == desktop.desktop);
    CHECK(flip(5 * second) && fake_screen.pixels == picture_of_desktop && seat.service(6 * second) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, user) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, user) == 0);

    // A black flip while copying belongs to this serial even after the cover opens.
    during_copy = [&]
    {
        frame.serial = scene.serial + 1;
        CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == -OK_EAGAIN);
        CHECK(flip(6 * second) && fake_screen.host == (std::array<u32, 8>{}));
    };
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.serial == frame.serial);
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0 && compositor.poll() == module_poll_in);
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_FOCUS);

    // A full frame on only one of two exposed displays cannot finish a lock.
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    frame.serial = scene.serial;
    CHECK(flip(6 * second) && compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0);
    CHECK(program.read(events, sizeof(events)) == sizeof(events[0]) && events[0].type == OK_WINDOW_EVENT_FRAME);
    CHECK(seat.present(
        7,
        1,
        other->handle,
        0,
        second,
        [&](const display::BufferStorage&, usize)
        { return reinterpret_cast<const std::byte*>(picture_of_desktop.data()); },
        scene.serial
    ));
    now_ns = 7 * second;
    CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && flip(7 * second));
    frame.serial = scene.serial;
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0 && !manager.poll());
    CHECK(!seat.service(7 * second) && !seat.service(8 * second));
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1]);
    CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, user) == 0 && manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, user) == 0);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && flip(9 * second));

    // Hold a fault answer across the zap, as well as installed translations.
    auto late = areas.prepare(&compositor, base);
    CHECK(late && operations.fault(*compositor.file, late->object, 0, fault) == 0);
    const auto old_page = fault.frame.address;
    std::memset(reinterpret_cast<void*>(old_page), 0xa5, Machine::page);
    // A copy finishing during revocation must keep the picture until the zap.
    during_copy = [&]
    {
        CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
        keyboard.type(29, 1);
        keyboard.type(56, 1);
        keyboard.type(14, 1);
        revoking_file = compositor.file;
        defer_zap = true;
        CHECK(seat.service(3) == 7 && seat.recent_holder() == 0);
    };
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    const auto* content = static_cast<Connection*>(program.file->private_data)->windows->content;
    CHECK(content->held && !manager.poll());
    CHECK(!seat.holder() && seat.retirement_pending());
    defer_zap = true;
    CHECK(!seat.service(4) && seat.retirement_pending() && content->held && !manager.poll());
    CHECK(!seat.service(5) && !content->held && compositor.poll() == module_poll_hup);
    CHECK(!seat.retirement_pending());
    CHECK(compositor.read(events, sizeof(events)) == -OK_ENXIO);
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1] == 1);
    CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, user) == 0 && manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, user) == 0);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_ENXIO);
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == -OK_ENXIO);
    CHECK(compositor(OK_WINDOW_IOC_GET_TITLE, title) == -OK_ENXIO);
    CHECK(compositor(OK_WINDOW_IOC_SET_SCREEN, screen) == -OK_ENXIO);
    CHECK(areas.commit(*late, {0, old_page, 0, 0, 0}) == user::ModuleCommit::stale && areas.finish(*late));
    CHECK(translations.installed.size() == 1 && translations.installed.contains(&program));
    CHECK(translations.quiesced.contains(reinterpret_cast<uptr>(&compositor)));
    CHECK(translations.quiesced.contains(reinterpret_cast<uptr>(&child)));
    const auto unmap = [&](const void* owner)
    {
        CHECK(areas.drain([&](auto& pending, usize& cursor)
                          { return areas.remove(owner, base, base + 4096, pending, cursor); }));
    };
    CHECK(replacement_page && replacement_page != old_page);
    touch(&compositor);
    CHECK(fault.frame.address == replacement_page);
    CHECK(operations.fault(*compositor.file, mapping.object, 1, fault) == 0 && fault.frame.address == replacement_page);
    CHECK(operations.fault(*compositor.file, mapping.object, 2, fault) == -OK_EFAULT);
    unmap(&compositor);
    touch(&child);
    CHECK(fault.frame.address == replacement_page);
    CHECK(
        code(areas.admit_protection(&child, base, base + 4096, arch::execution::page_write).status())
        == StatusCode::denied
    );
    CHECK(operations.fault(*program.file, own.object, 0, fault) == 0 && fault.frame.address == old_page);
    CHECK(*reinterpret_cast<const u8*>(old_page) == 0xa5);
    unmap(&child);
    unmap(&program);
    CHECK(seat.acquire(7, alive));
    for (const bool lock_first : {true, false})
    {
        Program next(machine, 71, 7);
        CHECK(next(OK_WINDOW_IOC_CONNECT, connect) == 0 && next(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
        CHECK(!seat.service(second) && flip(second) && fake_screen.host == picture_of_desktop);
        if (lock_first)
        {
            CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
        }
        next.close();
        keyboard.type(32, 1);
        CHECK(seat.read_input(7, index, 1, raw).value() == 2);
        if (!lock_first)
        {
            CHECK(manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
        }
        CHECK(!manager.poll() && seat.holds(7));
        fake_screen.fail = true;
        CHECK(!seat.service(second) && !manager.poll() && fake_screen.host == picture_of_desktop);
        fake_screen.fail = false;
        CHECK(!seat.service(second + 1) && fake_screen.host == (std::array<u32, 8>{}));
        CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1]);
        CHECK(flip(second) && fake_screen.host == (std::array<u32, 8>{}));
        CHECK(manager.number(OK_WINDOW_IOC_UNLOCK, user) == 0 && manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, user) == 0);
    }
    Program exiting(machine, 71, 7);
    CHECK(exiting(OK_WINDOW_IOC_CONNECT, connect) == 0 && exiting(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    CHECK(flip(second) && manager.number(OK_WINDOW_IOC_LOCK, user) == 0);
    fake_screen.fail = true;
    Status deferred{};
    usize retired = 0;
    CHECK(seat.retire(
        7,
        [&](const display::BufferStorage&)
        {
            ++retired;
            return Status::success();
        },
        &deferred
    ));
    CHECK(
        retired == 2 && code(deferred) == StatusCode::io_error && seat.retirement_pending() && !manager.poll()
        && !seat.holder()
    );
    // Another lease can show a picture on the second display while the first
    // still owes a blank for the old lock. Its own lock is independent.
    CHECK(seat.acquire(8, alive));
    auto* const good = seat.reserve_buffer(8, 1, 4, 2, OK_DISPLAY_FORMAT_XRGB8888, 0).value();
    auto* const stuck = seat.reserve_buffer(8, 0, 4, 2, OK_DISPLAY_FORMAT_XRGB8888, 0).value();
    CHECK(seat.commit_buffer(*good, {}) && seat.commit_buffer(*stuck, {}));
    scene.serial = 0;
    const auto show_next = [&](const display::BufferRecord& record)
    {
        return seat.present(
            8,
            record.display,
            record.handle,
            OK_DISPLAY_PRESENT_EVENT,
            second,
            [&](const display::BufferStorage&, usize)
            { return reinterpret_cast<const std::byte*>(picture_of_desktop.data()); },
            scene.serial
        );
    };
    CHECK(code(show_next(*stuck).status()) == StatusCode::would_block);
    CHECK(show_next(*good) && second_screen.host == picture_of_desktop);
    const auto shown = second_screen.flushes;
    CHECK(!seat.service(100 * second) && !manager.poll() && second_screen.flushes == shown);
    CHECK(intruder(OK_WINDOW_IOC_CONNECT, connect) == 0 && intruder(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    now_ns = 101 * second;
    auto another = sized<ok_window_desktop>();
    another.uid = 1001;
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, another) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_LOCK, another.desktop) == 0);
    const auto stops = fake_screen.stops;
    fake_screen.fail = false;
    fake_screen.busy = true;
    CHECK(!seat.service(now_ns) && fake_screen.host == (std::array<u32, 8>{}));
    CHECK(fake_screen.stops == stops + 1 && second_screen.flushes == shown && seat.retirement_pending());
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1]);
    CHECK(events[0].values[0] == static_cast<i32>(user) && !manager.poll());
    CHECK(
        code(show_next(*stuck).status()) == StatusCode::would_block
        && code(show_next(*good).status()) == StatusCode::would_block
    );
    const auto flushed = fake_screen.flushes;
    CHECK(!seat.service(now_ns + second) && fake_screen.flushes == flushed);
    CHECK(second_screen.host == (std::array<u32, 8>{}));
    CHECK(manager.read(events, sizeof(events)) == sizeof(events[0]) && events[0].values[1]);
    CHECK(events[0].values[0] == static_cast<i32>(another.desktop));
    fake_screen.busy = false;
    CHECK(!seat.service(now_ns + second + 1) && !seat.retirement_pending() && fake_screen.flushes == flushed);
    CHECK(intruder(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && show_next(*stuck) && fake_screen.host == picture_of_desktop);
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, another.desktop) == 0);
    exiting.close();
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    desktop.desktop = user;
    CHECK(seat.retire(8, [](const auto&) { return Status::success(); }) && intruder.poll() == module_poll_hup);
    CHECK(seat.acquire(8, alive));
    keyboard.type(32, 1);
    static_cast<void>(seat.service(4));
    CHECK(seat.input_readable(8, index) && seat.read_input(8, index, 4, raw).value() == 2);
    // Another program gets the seat between two passes.
    Program last(machine, 71, 8);
    CHECK(last(OK_WINDOW_IOC_CONNECT, connect) == 0);
    CHECK(seat.release(8) && seat.acquire(9, alive) && seat.service(5) == 0 && last.poll() == module_poll_hup);
    last.close();
    CHECK(seat.release(9) && manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    for (auto* each : {&manager, &program, &compositor, &intruder})
    {
        each->close();
    }
}

// Three buffers per window, one compositor view and one open per client.
void full_desktop(Machine& machine)
{
    const auto before = machine.frames.free_frames();
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    Program manager(machine, 0, 2), compositor(machine, 71, 7);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0 && manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
    connect = role(OK_WINDOW_ROLE_COMPOSITOR);
    CHECK(compositor(OK_WINDOW_IOC_CONNECT, connect) == 0);
    auto screen = Desk::screen(800, 600);
    CHECK(compositor(OK_WINDOW_IOC_SET_SCREEN, screen) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    std::vector<std::unique_ptr<Program>> clients;
    constexpr usize count = OK_WINDOW_MAX_PROGRAM_WINDOWS;
    std::array<int, 8> owners{};
    static_assert(count == 247 && desktop_connection_capacity == OK_WINDOW_MAX_CONNECTIONS);
    for (usize i = 0; i < desktop_connection_capacity; ++i)
    {
        clients.push_back(std::make_unique<Program>(machine, desktop.uid, 100 + i % owners.size()));
        CHECK((*clients.back())(OK_WINDOW_IOC_CONNECT, connect) == 0);
    }
    CHECK(code(machine.table.open_node(machine.node, 2, clients.front()->call).status()) == StatusCode::no_space);
    Program extra(machine, 0, 3);
    extra.call.euid = desktop.uid;
    CHECK(extra(OK_WINDOW_IOC_CONNECT, connect) == -OK_ENOSPC);
    extra.close();
    auto map = [&](Program& program, const void* owner, usize index, u64 offset)
    {
        ModuleMapping mapping{};
        const bool view = &program == &compositor;
        CHECK(
            program.file->operations->mmap(*program.file, program.call, {offset, 4096, view ? 1U : 3U, 1}, mapping) == 0
        );
        CHECK(mapping.read_only == view && areas.backend().reference(program.file));
        const uptr address = 0x100000 + index * 4096;
        CHECK(areas.add(owner, address, 1, program.file, mapping.object, 0, arch::execution::page_read, view));
        auto ticket = areas.prepare(owner, address);
        ModuleFault answer{};
        CHECK(ticket && program.file->operations->fault(*program.file, ticket->object, 0, answer) == 0);
        CHECK(areas.commit(*ticket, {0, answer.frame.address, 0, 0, 0}) == user::ModuleCommit::installed);
        CHECK(areas.finish(*ticket));
        return answer.frame.address;
    };
    std::vector<u32> numbers;
    std::vector<uptr> frames;
    for (usize i = 0; i < count; ++i)
    {
        auto& client = *clients[i % clients.size()];
        auto window = toplevel(32, 32);
        CHECK(client(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
        numbers.push_back(window.window);
        for (usize j = 0; j < OK_WINDOW_MAX_BUFFERS; ++j)
        {
            auto buffer = picture(window.window, 32, 32);
            CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
            const auto address = map(client, &owners[i % owners.size()], i * OK_WINDOW_MAX_BUFFERS + j, buffer.offset);
            if (!j)
            {
                frames.push_back(address);
                auto present = show(window.window, buffer.buffer);
                CHECK(client(OK_WINDOW_IOC_PRESENT, present) == 0);
            }
        }
    }
    auto full = toplevel();
    CHECK((*clients.front())(OK_WINDOW_IOC_CREATE_WINDOW, full) == -OK_ENOSPC);
    std::vector<ok_window_scene_window> entries(count);
    auto scene = sized<ok_window_scene>();
    scene.capacity = count - 1;
    scene.windows = reinterpret_cast<uptr>(entries.data());
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_ENOSPC);
    scene.capacity = count;
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.count == count);
    for (usize i = 0; i < count; ++i)
    {
        CHECK(entries[i].window == numbers[i] && entries[i].damage_count);
        CHECK(map(compositor, &compositor, i, entries[i].offset) == frames[i]);
    }
    // No ordinary file, desktop connection or window slot remains for this UID.
    ok_window_designate grant{sizeof(grant), desktop.desktop, 400, OK_WINDOW_DESIGNATE_NEXT_OPEN};
    CHECK(!manager(OK_WINDOW_IOC_DESIGNATE_SHELL, grant));
    Program support(machine, desktop.uid, 400);
    CHECK(support(OK_WINDOW_IOC_CONNECT, connect) == -OK_EPERM);
    auto as_shell = role(OK_WINDOW_ROLE_SHELL, desktop.desktop);
    CHECK(!support(OK_WINDOW_IOC_CONNECT, as_shell));
    for (u32 i = 0; i < OK_WINDOW_MAX_LAYERS; ++i)
    {
        auto layer = toplevel(0, 0);
        layer.kind = OK_WINDOW_KIND_LAYER;
        CHECK(!support(OK_WINDOW_IOC_CREATE_WINDOW, layer));
    }
    CHECK(support(OK_WINDOW_IOC_CREATE_WINDOW, full) == -OK_ENOSPC);
    auto* panel = static_cast<Connection*>(support.file->private_data)->windows;
    auto protected_buffer = picture(panel->number, 800, 40);
    protected_buffer.flags = OK_WINDOW_BUFFER_SERVICE;
    CHECK(!support(OK_WINDOW_IOC_CREATE_BUFFER, protected_buffer));
    ModuleMapping direct{}, duplicate{};
    auto& ops = *support.file->operations;
    CHECK(
        !ops.mmap(*support.file, support.call, {protected_buffer.offset, 4096, 3, 1}, direct) && direct.service_picture
    );
    CHECK(
        !ops.mmap(*support.file, support.call, {protected_buffer.offset, 4096, 3, 1}, duplicate)
        && !duplicate.service_picture
    );
    ops.map_close(*support.file, direct.object);
    ops.map_close(*support.file, duplicate.object);
    support.close();

    // Invisible windows keep their pictures but do not join the delivered frame.
    auto hidden = sized<ok_window_desktop>();
    hidden.uid = 1001;
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, hidden) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, hidden.desktop);
    std::vector<std::unique_ptr<Program>> others;
    for (usize i = 0; i * OK_WINDOW_MAX_WINDOWS < count; ++i)
    {
        others.push_back(std::make_unique<Program>(machine, hidden.uid, 200 + i));
        auto& client = *others.back();
        CHECK(client(OK_WINDOW_IOC_CONNECT, connect) == 0);
        for (usize j = 0; j < OK_WINDOW_MAX_WINDOWS && i * OK_WINDOW_MAX_WINDOWS + j < count; ++j)
        {
            auto window = toplevel(32, 32);
            CHECK(client(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
            auto buffer = picture(window.window, 32, 32);
            CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
            CHECK(map(client, &client, j, buffer.offset));
            auto present = show(window.window, buffer.buffer);
            CHECK(client(OK_WINDOW_IOC_PRESENT, present) == 0);
        }
    }
    CHECK(areas.statistics().areas == count * 5);
    auto* desk = static_cast<Connection*>(clients.front()->file->private_data)->desktop;
    CHECK(desk->index->highest(799, 599, false) == nullptr);
    CHECK(desk->index->highest(32, 34, false)->number == numbers[(count - 1) / 8 * 8]);
    CHECK(desk->index->highest(0, 0, true)->number == numbers.back());
    // Compare the index to the scene, including frame edges and misses.
    for (i32 y = 0; y < 600; y += 7)
    {
        for (i32 x = 0; x < 800; x += 11)
        {
            u32 expected = 0;
            for (const auto& entry : entries)
            {
                if (x >= entry.x - Desk::grip && x < entry.x + 32 + Desk::grip
                    && y >= entry.y - Desk::title - Desk::grip && y < entry.y + 32 + Desk::grip)
                {
                    expected = entry.window;
                }
            }
            const auto* hit = desk->index->highest(x, y, false);
            CHECK((hit ? hit->number : 0) == expected);
        }
    }
    for (usize i = 0; i < count; i += 2)
    {
        CHECK(clients[i % clients.size()]->number(OK_WINDOW_IOC_DESTROY_WINDOW, numbers[i]) == 0);
    }
    CHECK((*clients.front())(OK_WINDOW_IOC_CREATE_WINDOW, full) == 0 && full.window != numbers.front());
    CHECK(clients.front()->number(OK_WINDOW_IOC_DESTROY_WINDOW, numbers.front()) == -OK_ENXIO);
    ModuleMapping stale{};
    CHECK(
        compositor.file->operations->mmap(*compositor.file, compositor.call, {entries[0].offset, 4096, 1, 1}, stale)
        == -OK_ENXIO
    );
    auto done = sized<ok_window_frame>();
    done.serial = scene.serial;
    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, done) == 0);
    for (auto& client : others)
    {
        auto* connection = static_cast<Connection*>(client->file->private_data);
        CHECK(connection->windows->frame_wanted && !connection->windows->frame_unread);
        CHECK(areas.detach(client.get()));
        client->close();
    }
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, hidden.desktop) == 0);
    for (auto& client : clients)
    {
        client->close();
    }
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    for (auto& owner : owners)
    {
        CHECK(areas.detach(&owner));
    }
    CHECK(areas.detach(&compositor) && areas.backend().pages_in_use == 0);
    CHECK(seat.release(7));
    compositor.close();
    manager.close();
    CHECK(machine.frames.free_frames() == before);
}

void process_limits(Machine& machine)
{
    const auto before = machine.frames.free_frames();
    Program manager(machine, 0, 2), peer(machine, 1000, 3);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 1000;
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0 && manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    std::vector<std::unique_ptr<Program>> clients;
    for (usize i = 0; i < process_connection_capacity; ++i)
    {
        clients.push_back(std::make_unique<Program>(machine, 1000, 17));
        CHECK((*clients.back())(OK_WINDOW_IOC_CONNECT, connect) == 0);
    }
    auto& first = *clients.front();
    CHECK(code(machine.table.open_node(machine.node, 2, first.call).status()) == StatusCode::no_space);
    auto window = toplevel();
    for (usize i = 0; i < process_window_capacity; ++i)
    {
        CHECK((*clients[i % clients.size()])(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
    }
    CHECK(first(OK_WINDOW_IOC_CREATE_WINDOW, window) == -OK_ENOSPC);
    CHECK(peer(OK_WINDOW_IOC_CONNECT, connect) == 0 && peer(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
    clients.back()->close();
    clients.pop_back();
    Program reopened(machine, 1000, 17);
    CHECK(reopened(OK_WINDOW_IOC_CONNECT, connect) == 0 && reopened(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
    auto big = picture(window.window, 1024, 1022);
    CHECK(reopened(OK_WINDOW_IOC_CREATE_BUFFER, big) == 0);
    CHECK(reopened(OK_WINDOW_IOC_CREATE_BUFFER, big) == 0);
    ModuleMapping mapping{};
    CHECK(reopened.file->operations->mmap(*reopened.file, reopened.call, {big.offset, 4096, 3, 1}, mapping) == 0);
    CHECK(reopened.number(OK_WINDOW_IOC_DESTROY_BUFFER, big.buffer) == 0);
    auto small = picture(static_cast<Connection*>(first.file->private_data)->windows->number, 1, 1);
    CHECK(first(OK_WINDOW_IOC_CREATE_BUFFER, small) == -OK_ENOSPC);
    reopened.file->operations->map_close(*reopened.file, mapping.object);
    CHECK(first(OK_WINDOW_IOC_CREATE_BUFFER, small) == 0);
    reopened.close();
    for (auto& client : clients)
    {
        client->close();
    }
    peer.close();
    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    manager.close();
    CHECK(machine.frames.free_frames() == before);
}

// An old compositor view can be the last reference to a program's account.
void release_orders(Machine& machine)
{
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    Program manager(machine, 0, 2), compositor(machine, 71, 7);
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0);
    connect = role(OK_WINDOW_ROLE_COMPOSITOR);
    CHECK(compositor(OK_WINDOW_IOC_CONNECT, connect) == 0);
    const auto usage = [] { return native_module_loader().module_memory().usage(memory::kernel_memory_slot); };
    auto scene = sized<ok_window_scene>();
    ok_window_scene_window entry{};
    scene.capacity = 1;
    scene.windows = reinterpret_cast<uptr>(&entry);
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
    const auto before = usage();
    std::array<int, 5> order{0, 1, 2, 3, 4};
    do
    {
        Program client(machine, 1000, 9);
        auto desktop = sized<ok_window_desktop>();
        desktop.uid = 1000;
        CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
        CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
        connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
        CHECK(client(OK_WINDOW_IOC_CONNECT, connect) == 0);
        auto window = toplevel();
        CHECK(client(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
        auto buffer = picture(window.window, 16, 16);
        CHECK(client(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
        auto present = show(window.window, buffer.buffer);
        CHECK(client(OK_WINDOW_IOC_PRESENT, present) == 0);
        CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.count == 1);
        auto frame = sized<ok_window_frame>();
        frame.serial = scene.serial;
        const auto map = [&](Program& program, u64 offset)
        {
            ModuleMapping mapping{};
            CHECK(program.file->operations->mmap(*program.file, program.call, {offset, 4096, 1, 1}, mapping) == 0);
            CHECK(areas.backend().reference(program.file));
            CHECK(areas.add(
                &program,
                0x100000,
                1,
                program.file,
                mapping.object,
                0,
                arch::execution::page_read,
                mapping.read_only
            ));
        };
        map(client, buffer.offset);
        map(compositor, entry.offset);
        for (const auto action : order)
        {
            switch (action)
            {
                case 0:
                    client.close();
                    break;
                case 1:
                    CHECK(areas.detach(&client));
                    break;
                case 2:
                    CHECK(areas.detach(&compositor));
                    break;
                case 3:
                    CHECK(manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
                    break;
                case 4:
                    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0);
                    break;
            }
        }
        const auto after = usage();
        CHECK(after.heap_bytes == before.heap_bytes && after.heap_objects == before.heap_objects);
        CHECK(after.pages == before.pages && after.page_runs == before.page_runs && !areas.backend().pages_in_use);
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK(seat.release(7));
    compositor.close();
    manager.close();
}

void picture_exhaustion()
{
    Desk model;
    model.service.limit({200000, 200000, 0});
    static_assert(service_pictures == user::module_mapping_service_picture_reserve);
    constexpr auto ordinary = last_buffer_number - service_pictures;
    const u32 window = model.window(model.program, toplevel()).value();
    std::vector<Buffer*> held;
    for (u32 i = 0; i < ordinary; ++i)
    {
        auto record = model.buffer(model.program, picture(window, 1, 1)).value();
        auto mapped = model.service.map_buffer(model.program, record.offset, record.length, false);
        CHECK(mapped && mapped.value()->picture == i + 1);
        held.push_back(mapped.value());
        CHECK(model.destroy_buffer(model.program, record.buffer));
    }
    CHECK(code(model.buffer(model.program, picture(window, 1, 1)).status()) == StatusCode::no_space);
    CHECK(model.service.pages() == 2 * held.size());
    Retired retired{};
    Connection shell{};
    Account opener{.pid = 42};
    auto& service = model.service;
    ok_window_designate grant{sizeof(grant), model.desktop_number, opener.pid, 0};
    CHECK(service.open(shell, 1000, nullptr, &opener) && service.designate(model.manager, grant, retired, true));
    CHECK(service.connect(shell, 1000, role(OK_WINDOW_ROLE_SHELL, model.desktop_number)));
    auto layer = toplevel(0, 0);
    layer.kind = OK_WINDOW_KIND_LAYER;
    auto panel = picture(model.window(shell, layer).value(), 800, 40);
    panel.flags = OK_WINDOW_BUFFER_SERVICE;
    CHECK(model.buffer(shell, panel));
    model.close(shell);
    model.service.unmap_buffer(*held.back(), retired);
    held.pop_back();
    model.collect(retired);
    CHECK(model.buffer(model.program, picture(window, 1, 1)));
    CHECK(model.program.windows->buffers[0]->picture == ordinary + 2);
    model.close(model.program);
    for (auto* buffer : held)
    {
        model.service.unmap_buffer(*buffer, retired);
    }
    model.collect(retired);
    CHECK(!model.records && !model.service.pages());
}

void fragmented_scene(Machine& machine)
{
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    Program manager(machine, 0), compositor(machine, 71, 7), program(machine, 5);
    auto desktop = sized<ok_window_desktop>();
    desktop.uid = 5;
    auto connect = role(OK_WINDOW_ROLE_MANAGER);
    CHECK(manager(OK_WINDOW_IOC_CONNECT, connect) == 0 && manager(OK_WINDOW_IOC_CREATE_DESKTOP, desktop) == 0);
    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, desktop.desktop) == 0);
    connect = role(OK_WINDOW_ROLE_COMPOSITOR);
    CHECK(compositor(OK_WINDOW_IOC_CONNECT, connect) == 0);
    connect = role(OK_WINDOW_ROLE_PROGRAM, desktop.desktop);
    CHECK(program(OK_WINDOW_IOC_CONNECT, connect) == 0);
    std::vector<u32> expected;
    for (usize i = 0; i < SceneWindows::per_page + 1; ++i)
    {
        auto window = toplevel();
        CHECK(program(OK_WINDOW_IOC_CREATE_WINDOW, window) == 0);
        auto buffer = picture(window.window);
        CHECK(program(OK_WINDOW_IOC_CREATE_BUFFER, buffer) == 0);
        auto present = show(window.window, buffer.buffer);
        CHECK(program(OK_WINDOW_IOC_PRESENT, present) == 0);
        expected.push_back(window.window);
    }

    // Give the first snapshot isolated frames, then take all remaining memory.
    std::vector<ok_window_scene_window> windows(OK_WINDOW_MAX_DESKTOP_WINDOWS);
    auto scene = sized<ok_window_scene>();
    scene.capacity = OK_WINDOW_MAX_DESKTOP_WINDOWS;
    scene.windows = reinterpret_cast<uptr>(windows.data());
    memory::ChargeAccount hog;
    std::vector<memory::PhysicalFrame> taken;
    while (machine.frames.free_frames())
    {
        taken.push_back(machine.frames.allocate(hog).value());
    }
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == -OK_ENOMEM);
    auto another = sized<ok_window_desktop>();
    CHECK(manager(OK_WINDOW_IOC_CREATE_DESKTOP, another) == -OK_ENOMEM);
    std::erase_if(
        taken,
        [&](const auto& frame)
        {
            if (frame.index % 2)
            {
                return false;
            }
            CHECK(machine.frames.release(frame, hog));
            return true;
        }
    );
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.count == expected.size());
    for (usize i = 0; i < expected.size(); ++i)
    {
        CHECK(windows[i].window == expected[i] && windows[i].damage_count);
    }
    while (machine.frames.free_frames())
    {
        taken.push_back(machine.frames.allocate(hog).value());
    }
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && !windows.back().window);
    for (const auto frame : taken)
    {
        CHECK(machine.frames.release(frame, hog));
    }

    // A sibling takes a different scene while the first chunk is in flight.
    during_copy = [&]
    {
        CHECK(program.number(OK_WINDOW_IOC_DESTROY_WINDOW, expected.front()) == 0);
        auto next = scene;
        std::vector<ok_window_scene_window> other(windows.size());
        next.windows = reinterpret_cast<uptr>(other.data());
        CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, next) == 0 && next.count + 1 == expected.size());
        CHECK(other.front().window == expected[1]);
    };
    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0 && scene.count == expected.size());
    for (usize i = 0; i < expected.size(); ++i)
    {
        CHECK(windows[i].window == expected[i]);
    }
    CHECK(compositor.poll() == module_poll_in); // Superseded while copying.
    CHECK(seat.release(7) && manager.number(OK_WINDOW_IOC_END_DESKTOP, desktop.desktop) == 0);
    program.close();
    compositor.close();
    manager.close();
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
    auto& seat = display::seat();
    CHECK(seat.acquire(7, [](display::SeatPid) { return true; }));
    Program compositor(machine, 71, 7);
    connect = role(OK_WINDOW_ROLE_COMPOSITOR);
    auto screen = Desk::screen(800, 600);
    CHECK(compositor(OK_WINDOW_IOC_CONNECT, connect) == 0 && compositor(OK_WINDOW_IOC_SET_SCREEN, screen) == 0);
    std::atomic<u32> desktop{};
    std::atomic<bool> stop{};
    std::atomic<usize> presents{};
    test::race(
        5,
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
                    CHECK(manager.number(OK_WINDOW_IOC_SHOW_DESKTOP, record.desktop) == 0);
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
            if (cpu == 3)
            {
                std::vector<ok_window_scene_window> windows(OK_WINDOW_MAX_DESKTOP_WINDOWS);
                auto& operations = *compositor.file->operations;
                while (!stop)
                {
                    auto scene = sized<ok_window_scene>();
                    scene.capacity = OK_WINDOW_MAX_DESKTOP_WINDOWS;
                    scene.windows = reinterpret_cast<uptr>(windows.data());
                    CHECK(compositor(OK_WINDOW_IOC_GET_SCENE, scene) == 0);
                    for (u32 i = 0; i < scene.count; ++i)
                    {
                        ModuleMapping mapping{};
                        ModuleFault fault{};
                        const auto& window = windows[i];
                        const auto mapped =
                            operations
                                .mmap(*compositor.file, compositor.call, {window.offset, window.length, 1, 1}, mapping);
                        CHECK(mapped == 0 || mapped == -OK_ENXIO); // Its program may have left.
                        if (mapped == 0)
                        {
                            CHECK(operations.fault(*compositor.file, mapping.object, 0, fault) == 0);
                            operations.map_close(*compositor.file, mapping.object);
                        }
                    }
                    auto frame = sized<ok_window_frame>();
                    frame.serial = scene.serial;
                    CHECK(compositor(OK_WINDOW_IOC_FRAME_DONE, frame) == 0);
                    ok_window_event event{};
                    const auto got = compositor.read(&event, sizeof(event));
                    CHECK(got == sizeof(event) || got == -OK_EAGAIN);
                    std::this_thread::yield();
                }
                return;
            }
            if (cpu == 2)
            {
                // The seat's input meanwhile.
                std::mt19937 random(1);
                for (u64 pass = 0; !stop; ++pass)
                {
                    keyboard.pending.push_back(
                        {OK_INPUT_TYPE_REL, static_cast<u16>(random() % 2), static_cast<i32>(random() % 400) - 200}
                    );
                    keyboard.type(random() % 2 ? OK_INPUT_BTN_LEFT : 30, static_cast<i32>(random() % 2));
                    CHECK(seat.service(pass * 1'000'000) == 0);
                    std::this_thread::yield();
                }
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
    CHECK(seat.release(7));
    compositor.close();
    manager.close();
    CHECK(machine.free() == free_before && test::lock_violations() == 0);
}
#endif
#include "window_pty_tests.hpp"
#include "window_shell_random.hpp"
} // namespace

int main()
{
    CHECK(constant_service.pages() == 0);
    static_assert(sizeof(ok_window_connect) == 32 && sizeof(ok_window_desktop) == 16 && sizeof(ok_window_create) == 48);
    static_assert(sizeof(ok_window_set) == 560 && sizeof(ok_window_buffer) == 48 && sizeof(ok_window_present) == 288);
    static_assert(
        sizeof(ok_window_event) == 56 && sizeof(ok_window_screen) == 32 && sizeof(ok_window_action) == 32
        && sizeof(ok_window_clipboard) == 96 && offsetof(ok_window_buffer, length) == 32
    );
    static_assert(
        sizeof(ok_window_scene) == 48 && sizeof(ok_window_scene_window) == 336 && sizeof(ok_window_frame) == 16
        && sizeof(ok_window_title) == 272 && offsetof(ok_window_scene, windows) == 8
        && offsetof(ok_window_scene_window, length) == 56
    );
    shell_tests();
    roles_and_desktops();
    windows();
    buffers();
    keys_and_focus();
    retired_and_minimized();
    grabs_and_buttons();
    lost_grabs();
    pointer_and_frame();
    lock_and_seat();
    scenes();
    lock_and_frame();
    cover_transitions();
    clipboard();
    decoding();
    for (u32 seed = 1; seed <= 20; ++seed)
    {
        known_orders(seed);
        random_requests(seed);
        random_field_orders(seed);
        random_shell_requests(seed);
    }
    auto machine = std::make_unique<Machine>();
    through_the_node(*machine);
    greeter_reserve(*machine);
    through_the_seat(*machine);
    shell_node(*machine);
    pty_fields(*machine);
    pty_conversions(*machine);
    ptmx_conversions(*machine);
    shared_master(*machine);
    random_pty_fields(*machine);
#if defined(OK_HOSTED_LOCK_MODEL)
    race_pty_fields(*machine);
#endif
    fragmented_scene(*machine);
    picture_exhaustion();
    release_orders(*machine);
    process_limits(*machine);
    full_desktop(*machine);
    for (u32 seed = 1; seed <= 4; ++seed)
    {
        random_recovery(*machine, seed);
    }
#if defined(OK_HOSTED_LOCK_MODEL)
    race(*machine);
#endif
    // Only the node's shared zero page outlives the last connection.
    const auto usage = native_module_loader().module_memory().usage(memory::kernel_memory_slot);
    CHECK(!usage.heap_bytes && !usage.heap_objects && usage.pages == 1 && usage.page_runs == 1);
    std::printf("WINDOW_SERVICE_MODEL_PASS checks=%zu guest=0\n", checks.load());
    return 0;
}
