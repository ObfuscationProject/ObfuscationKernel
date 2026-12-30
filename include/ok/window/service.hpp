#pragma once

// The window service's state (docs/modules/window-service.md): desktops, the
// connections of their programs, windows in stacking order, window buffers and
// the events each connection has still to read.
//
// This class is pure state, as the display's seat is: it allocates nothing,
// copies nothing from user space and wakes nobody. The node
// (src/window/node.cpp) brings the memory of every record, checks who calls,
// and gives back what a request retired once the service's lock is dropped.
// Every call runs under that lock.
//
// Most events are facts about a window that its program has not read yet, kept
// in the window itself. A newer one replaces an unread one.
// Keys, buttons and the focus are a history, so they wait in the connection's
// bounded queue, in their order.
//
// The compositor takes a scene and reports completion. A replaced picture
// goes back to its program when the scene lets go of it. A lock waits for
// a new frame or a confirmed blank.
//
// Input comes from the seat's devices while a compositor is connected. It goes to
// the shown desktop only: keys to the window with the focus, the pointer to the
// window under it, and a release always to where its press went.

#include "ok/core/types.hpp"
#include "ok/uapi/window.h"

#include <array>
#include <span>
#include <string_view>

namespace ok::sched
{
struct PtyField;
} // namespace ok::sched

namespace ok::window
{
inline constexpr usize buffer_page_size = 4096;
inline constexpr usize table_entries = buffer_page_size / sizeof(uptr);

constexpr usize buffer_tables(usize pages)
{
    return (pages + table_entries - 1) / table_entries;
}

// Opaque page offsets fit even a 32-bit byte offset.
inline constexpr u32 buffer_offset_shift = 12;
inline constexpr u32 last_buffer_number = 0xffff;
// Two pictures per shell and per ordinary desktop's engine. As many opens, for
// a service and its replacement.
inline constexpr u32 service_pictures = 2 * (2 * OK_WINDOW_MAX_DESKTOPS - 1);
inline constexpr u32 user_connection_capacity = OK_WINDOW_MAX_CONNECTIONS;
inline constexpr u32 ordinary_connections = 256 - service_pictures - 2;
inline constexpr u32 desktop_connection_capacity = OK_WINDOW_MAX_CONNECTIONS;
inline constexpr u32 process_connection_capacity = 64;
inline constexpr u32 process_window_capacity = OK_WINDOW_MAX_DESKTOP_WINDOWS / 2;
// Keys and buttons held down at the same time; a further press is ignored.
inline constexpr usize pressed_capacity = 32;
// Two presses on a title bar within this time are a double click.
inline constexpr u32 double_click_milliseconds = 400;
// How long the input method may leave a key or a candidate click undecided. A
// loaded machine takes over a second to draw the first candidates, and the
// letters typed meanwhile must not end up in the text.
inline constexpr u32 method_patience_milliseconds = 3000;
// How long a locked desktop's last picture may stay before the screen goes black.
inline constexpr u64 cover_nanoseconds = 1'000'000'000;
static_assert((u64{last_buffer_number} << buffer_offset_shift) <= ~u32{0});

struct Connection;
struct Desktop;

struct Text
{
    std::array<char, OK_WINDOW_TEXT_CAPACITY> bytes{};
    u32 size{};

    [[nodiscard]] std::string_view view() const
    {
        return {bytes.data(), size};
    }
};

enum class BufferState : u8
{
    program, // The program may draw into it, present it or destroy it.
    content, // The window's picture; the service's until it is released.
    screen,  // Replaced, but the compositor's scene still shows it.
    pending, // The create reply is still being copied.
};

// Shared by opens from one process. A picture mapping can outlive every open.
struct Account
{
    Account* next{};
    u32 pid{};
    u32 connections{};
    u32 windows{};
    usize pages{};
};

struct Buffer
{
    Account* account{};
    Buffer* next{}; // Held picture bucket or Retired list.
    u32 number{};
    u32 width{};
    u32 height{};
    u32 format{};
    u32 pitch{};
    usize pages{};   // Only data pages are mapped.
    void* storage{}; // The node's: the pages themselves.
    BufferState state{BufferState::program};
    bool greeter{}; // Charge class survives desktop teardown.
    bool held{};    // Part of the compositor's scene.
    bool service{}; // Charged to a shell's or an engine's share.
    bool release_unread{};
    u32 picture{};    // Its number for the compositor; 0 for a clipboard item.
    u32 references{}; // Window, pending reply and mappings.
    u32 mappings{};   // Direct program views and their copies.
    u32 desktop{};    // The number of the desktop it is charged to.
};

struct Window
{
    Window* next{}; // Its connection's windows, newest first; or a Retired list.
    Window* popup_next{};
    Window** popup_link{};
    Window* scene_next{};
    Window** scene_link{};
    Window* below{};
    Window* above{};
    Connection* connection{};
    Window* parent{};
    u32 number{};
    u8 kind{};
    u8 layer{};
    u8 keyboard{};
    bool passive{};
    i32 x{}; // On the desktop; a popup's is relative to its parent.
    i32 y{};
    u32 state{}; // OK_WINDOW_STATE_*
    u16 minimum_width{};
    u16 minimum_height{};
    u16 maximum_width{};
    u16 maximum_height{};
    i16 popup_x{}, popup_y{}; // Requested before fitting to the work area.
    u16 popup_width{}, popup_height{};
    Text title{};
    Text application{};
    u32 title_serial{};
    // What its place in the index was made of, for the popups on it.
    i32 shown_x{};
    i32 shown_y{};

    std::array<Buffer*, OK_WINDOW_MAX_BUFFERS> buffers{};
    Buffer* content{}; // Null until the first PRESENT and once dismissed.
    // What changed in the picture since the compositor last looked.
    std::array<ok_window_rectangle, OK_WINDOW_MAX_DAMAGE> damage{};
    u16 damage_count{};
    u16 close_after{};     // Earlier ordered events still unread.
    bool frame_wanted{};   // Presented, and in no scene yet.
    bool frame_composed{}; // In a scene that is not on the screen yet.
    bool dismissed{};
    bool undecorated{};

    [[nodiscard]] bool framed() const
    {
        return kind == OK_WINDOW_KIND_TOPLEVEL && !undecorated;
    }

    bool shown{}; // With shown_x: it and every parent has a picture and is not hidden.
    // The edges that stay where they are while the size of its picture changes,
    // because the user drags the opposite ones: OK_WINDOW_EDGE_LEFT or TOP.
    u8 moving_edges{};
    u8 cursor{}; // OK_WINDOW_CURSOR_*
    u32 born{};  // The newest press when it was created.
    // Its place and size before it was maximized.
    i32 normal_x{};
    i32 normal_y{};
    u16 normal_width{};
    u16 normal_height{};

    // What the program has not read.
    bool configure_unread{};
    bool close_unread{};
    bool dismissed_unread{};
    bool frame_unread{};
    u32 token{};

    void cancel_frame()
    {
        frame_wanted = frame_composed = frame_unread = false;
    }

    u32 dismissed_serial{}; // DISMISSED for popups, outside CLOSE for overlays.
    bool pointer_unread{};
    bool pointer_inside{};
    u8 pointer_modifiers{};
    u8 wheel_modifiers{};
    i32 pointer_x{};
    i32 pointer_y{};
    u32 pointer_time{};
    i32 wheel_x{};
    i32 wheel_y{};
    u32 wheel_time{};
    u32 frame_time{};
    i32 wheel_up{}; // Steps, both 0: read.
    i32 wheel_right{};
    u32 serial{}; // Of the newest CONFIGURE, with its size:
    u32 width{};
    u32 height{};
};

// Each bit represents one stable window slot. Compare 32 rectangles in parallel.
struct WindowIndex
{
    using Edge = std::array<u32, 13>;

    struct Block
    {
        u32 visible{};
        u32 focusable{};
        Edge left{}, right{}, top{}, bottom{};
        std::array<u32, 8> rank{};
    };

    std::array<Block, OK_WINDOW_MAX_DESKTOP_WINDOWS / 32> blocks{};
    std::array<Window*, OK_WINDOW_MAX_DESKTOP_WINDOWS> slots{};

    void insert(Window& window, u32 rank);
    void erase(Window& window);
    u32 rank(const Window& window) const;
    Window* highest(i32 x, i32 y, bool focus) const;
};

struct Layer
{
    Window* window{};
    ok_window_layer options{};
};

using WindowMask = std::array<u32, OK_WINDOW_MAX_DESKTOP_WINDOWS / 32>;

struct Designation
{
    Connection* opener{};
    u32 next_pid{};
};

struct Desktop
{
    u32 number{}; // Zero until publication.
    u32 reserved{};
    u32 uid{};
    u32 input_serial{};
    bool caps_lock{};
    bool num_lock{};
    bool greeter{};
    u32 ready{}; // Roots with a usable picture.
    u64 activity_ns{};
    bool locked{};
    bool cover_wanted{};  // The current lease still owes a frame or blank.
    bool locked_unread{}; // What the manager has not read, with:
    bool blanked{};
    u32 retiring{}; // Only the outstanding blanks this lock must wait for.
    u32 connections{};
    u32 windows{};
    WindowIndex* index{};
    Window* popups{};

    template <typename Visit>
    void visit_popups(Visit&& visit)
    {
        // Snapshot newest first. A visit may unlink its popup.
        std::array<u8, OK_WINDOW_MAX_DESKTOP_WINDOWS> slots;
        usize count = 0;
        for (auto* popup = popups; popup; popup = popup->popup_next)
        {
            slots[count++] = static_cast<u8>(popup->number);
        }
        while (count)
        {
            visit(*index->slots[slots[--count]]);
        }
    }

    Connection* shell{};
    u64 shell_generation{};
    Designation shell_grant{}, method_grant{};
    std::array<Buffer*, 4> protected_pictures{}; // The shell's two, then the engine's.
    Connection* method{};
    Connection* observers{};
    std::array<Layer, OK_WINDOW_MAX_LAYERS> layers{};
    ok_window_rectangle work{};
    WindowMask maximized{};
    WindowMask toplevels{};
    Window* bottom{}; // Stacking order, linked through above and below.
    Window* top{};
    Window* focus{}; // Restored when an exclusive layer leaves.
    usize pages{};   // Buffer pages charged to it.
    // The clipboard's item; null when it is empty.
    Buffer* clipboard{};
    u32 clipboard_length{};
    u32 clipboard_item{};
    std::array<char, OK_WINDOW_TYPE_CAPACITY> clipboard_type{};
};

// A KEY, BUTTON or FOCUS that waits to be read.
struct QueuedEvent
{
    u32 window{};
    u32 serial{};
    u32 milliseconds{};
    i32 x{};
    i32 y{};
    u32 queued_ms{};
    u16 code{};
    u8 type : 5 {};
    u8 cancelled : 1 {};
    u8 decided : 1 {};
    u8 on : 1 {}; // Pressed, or focused.
    u8 modifiers{};
};

// One snapshot in page-sized pieces. The node lends it to one call at a time.
struct SceneWindows
{
    static constexpr usize per_page = buffer_page_size / sizeof(ok_window_scene_window);
    static constexpr usize page_count = (OK_WINDOW_MAX_DESKTOP_WINDOWS + per_page - 1) / per_page;
    using Page = std::array<ok_window_scene_window, per_page>;
    std::array<Page*, page_count> pages{};

    ok_window_scene_window& operator[](usize index) const
    {
        return (*pages[index / per_page])[index % per_page];
    }
};

struct Connection
{
    Connection* next{};
    Account* account{};
    void* file{}; // The node's: whom to wake.
    u32 owner{};  // The uid that opened it.
    u32 role{};
    Desktop* desktop{};
    Window* windows{};
    Window* reservations{};
    u32 window_count{};
    u32 last_buffer{};
    u32 reserved_role{};
    u32 reserved_desktop{};

    [[nodiscard]] bool opened_by(u32 pid, u32 uid) const
    {
        return pid && account && !opener_retired && account->pid == pid && owner == uid;
    }

    [[nodiscard]] bool service_role() const
    {
        return role && role != OK_WINDOW_ROLE_PROGRAM;
    }

    bool opener_retired{};
    bool ended{}; // Its desktop is gone.
    bool ended_unread{};
    bool watch_desktops{};
    bool desktops_unread{};
    bool list_unread{};
    bool field_unread{};
    bool unresponsive{};
    Connection* timed_next{};
    Connection** timed_link{};
    bool output_unread{};
    Connection* observer_next{};
    Connection** observer_link{};
    bool wake{}; // Something became readable since the node last looked; with:
    Connection* wake_next{};
    u32 press_root{};
    u32 last_serial{};    // The newest press it was sent.
    u32 clipboard_item{}; // The newest item it set or read.
    bool clipboard_unread{};
    bool scene_unread{};     // The compositor's.
    SceneWindows snapshot{}; // The node's spare storage.

    std::array<QueuedEvent, OK_WINDOW_MAX_QUEUED> queue{};

    struct ReadPass
    {
        Window* window{};
        u32 queued{};
        u8 field{};
        bool active{};
        bool motion{};
        u8 state{};
        Window* close{};
    } pass{};

    u32 queue_head{};
    u32 queue_count{};
    u16 reset_after{};
    u8 closes{};
    bool queue_lost{}; // An event found no room: SYNC_LOST comes after the queue.
    u8 recovery_modifiers{};
    // Modifier snapshots recorded since the most recent loss of sync.
    using Updated = std::array<u32, OK_WINDOW_MAX_DESKTOP_WINDOWS / 32>;
    Updated pointer_updated{}, wheel_updated{};
};

// Records a request took out of the service, for the node to free.
struct Retired
{
    WindowIndex* index{};
    Account* accounts{};
    Window* windows{};
    Buffer* buffers{};
    usize pages{}; // Still charged until the node frees the buffers.
    usize ordinary_pages{};
};

// Buffer pages: all together, one desktop alone, and the part of the total
// that only the greeter's desktop may use.
struct PageLimits
{
    usize total{};
    usize desktop{};
    usize reserve{};
};

class Service final
{
public:
    void limit(const PageLimits& limits)
    {
        limits_ = limits;
    }

    // `uid`: the caller's effective user, here and in connect. `seat`: whether the
    // caller holds the seat lease.
    // The node lends a fresh account. Only the first open retains it.
    // `files`: open files in the shared table, without this one.
    Status open(Connection& connection, u32 uid, void* file, Account* candidate = nullptr, u32 files = 0);
    Designation* pending_open(u32 pid, u32 uid, Connection* connection = nullptr);
    // True when the process was the manager.
    bool retire_process(u32 pid, Retired& retired);
    void close(Connection& connection, Retired& retired);
    Status connect(Connection& connection, u32 uid, const ok_window_connect& request, bool seat = false);

    Status retire_shell(const Connection& manager, const ok_window_retire_shell& request, Retired& retired);
    Status designate(
        const Connection& manager,
        const ok_window_designate& request,
        Retired& retired,
        bool shell = false
    );
    Status set_text_field(Connection& connection, ok_window_text_field& request, bool defer = false);

    void bind_pty(sched::PtyField& field)
    {
        pty_ = &field;
    }

    void revoke_pty(u64 generation);

    [[nodiscard]] bool owns_pty_field(const Connection& connection, u64 generation) const
    {
        return pty_ && field_ && field_->connection == &connection && generation_ == generation;
    }

    Status finish_field(Connection& connection, const ok_window_text_field& request, bool copied);
    Status return_key(Connection& connection, const ok_window_return_key& request);
    Status reposition(Connection& connection, const ok_window_reposition& request);
    Status get_toplevel(const Connection& shell, ok_window_toplevel& request) const;
    Status task(const Connection& shell, const ok_window_task& request);
    void tick(u64 nanoseconds);
    Status get_output(Connection& connection, ok_window_output& request);
    Status set_layer(Connection& connection, const ok_window_layer& request);
    Status get_desktops(Connection& manager, ok_window_desktops& request);
    void activity(u64 nanoseconds);
    Status create_desktop(const Connection& manager, ok_window_desktop& request, WindowIndex& index);
    Status reserve_desktop(const Connection& manager, ok_window_desktop& request);
    Status finish_desktop(const Connection& manager, u32 number, WindowIndex& index, bool copied);
    Status end_desktop(const Connection& manager, uptr number, Retired& retired);
    Status show_desktop(const Connection& manager, uptr number);
    Status lock_desktop(const Connection& manager, uptr number, u64 nanoseconds);
    Status unlock_desktop(const Connection& manager, uptr number);

    // `record`: value-initialized; the service's from success until it is retired.
    Status create_window(Connection& connection, ok_window_create& request, Window& record);
    Status reserve_window(Connection& connection, ok_window_create& request, Window& record);
    Status finish_window(Connection& connection, const ok_window_create& request, Window& record, bool publish);
    Status destroy_window(Connection& connection, uptr number, Retired& retired);
    Status set_window(Connection& connection, const ok_window_set& request);

    // Reserve charges the pages before allocation. A failed attach needs cancel.
    // After attach, finish_buffer publishes or drops the pending buffer.
    Status get_budget(const Connection& connection, ok_window_budget& request) const;
    Status reserve_buffer(Connection& connection, ok_window_buffer& request, Buffer& record);
    Status attach_buffer(Connection& connection, ok_window_buffer& request, Buffer& record);
    Status finish_buffer(Connection& connection, Buffer& record, bool publish, Retired& retired);
    void cancel_buffer(Buffer& record, Retired& retired);
    void refund_pages(Retired& retired);
    Status destroy_buffer(Connection& connection, uptr number, Retired& retired);
    Status present(Connection& connection, const ok_window_present& request);

    // A program's own buffer, or a picture of the compositor's scene, which it may
    // not write. A mapping keeps the pages and their charge, not the buffer.
    Result<Buffer*> map_buffer(Connection& connection, u64 offset, u64 length, bool write);
    static void duplicate_mapping(Buffer& buffer);
    void unmap_buffer(Buffer& buffer, Retired& retired);

    Status act(Connection& connection, const ok_window_action& request);

    // In two steps as a buffer: reserve charges the item's pages, which the caller
    // then fills; set makes it the item, or fails and leaves the caller to cancel.
    // An empty item has no record.
    Status reserve_clipboard(const Connection& connection, const ok_window_clipboard& request, Buffer& record);
    Status prepare_clipboard(const Connection& connection, ok_window_clipboard& request, const Buffer* record) const;
    Status set_clipboard(
        Connection& connection,
        ok_window_clipboard& request,
        Buffer* record,
        Retired& retired,
        u32 expected = 0
    );
    // Describes the item in `request` and refers to its pages until unmap_buffer;
    // null when it is empty.
    Result<Buffer*> read_clipboard(Connection& connection, ok_window_clipboard& request);
    void obtained_clipboard(Connection& connection, u32 item);

    // The compositor's screen, and the input of the seat while it is connected.
    [[nodiscard]] Status check_compositor(const Connection& connection) const;
    Status set_screen(const Connection& compositor, const ok_window_screen& request);
    // The compositor lost the seat: its connection ends.
    void seat_lost(u32 pending = 0, bool blanked = false);
    void retirement_blanked(u32 displays);
    void input_lost(u32 device, u32 milliseconds);
    Result<bool> begin_present(u32 display, u32 serial);
    void presented(u32 display, u32 serial);

    // The shown desktop in stacking order. Check capacity before releasing
    // the previous scene's pictures.
    Status take_scene(
        const Connection& compositor,
        ok_window_scene& request,
        const SceneWindows& windows,
        u64& generation
    );
    void finish_scene(const Connection& compositor, u32 serial, u64 generation, bool copied);
    Status frame_done(const Connection& compositor, const ok_window_frame& request);
    Status read_title(const Connection& compositor, ok_window_title& request);
    // The seat confirms the same decision only after every flush succeeds.
    u64 cover(u64 nanoseconds);
    void confirm_cover(u64 generation, bool performed);

    [[nodiscard]] bool covered() const
    {
        return cover_ != Cover::open;
    }

    [[nodiscard]] bool takes_input() const
    {
        return compositor_ != nullptr;
    }

    // A key or a pointer button (evdev codes).
    void key(u32 code, bool pressed, u32 milliseconds, u32 device = 0);
    void move_pointer(i32 right, i32 down, u32 milliseconds);
    // From an absolute device: 0 .. 65535 across the screen.
    void place_pointer(u32 x, u32 y, u32 milliseconds);
    void wheel(i32 up, i32 right, u32 milliseconds);

    // What the user asks of any window.
    Status resize(u32 window, u32 width, u32 height);
    Status ask_close(u32 window);
    Status dismiss(u32 popup);

    // Whole events, as many as fit; would_block when none is due.
    Result<usize> read(Connection& connection, std::span<ok_window_event> out);
    [[nodiscard]] bool readable(const Connection& connection) const;
    [[nodiscard]] bool private_input(const Connection& connection) const;

    // A single pass under the lock, over those with news alone: input wakes one
    // of hundreds. Later changes belong to their producers.
    template <typename Collect>
    void take_wakes(Collect&& collect)
    {
        while (auto* connection = wakes_)
        {
            wakes_ = connection->wake_next;
            connection->wake = false;
            collect(*connection);
        }
    }

    [[nodiscard]] const Desktop* desktop(uptr number) const;

    [[nodiscard]] u32 input_generation() const
    {
        return input_generation_;
    }

    [[nodiscard]] u32 shown() const
    {
        return shown_;
    }

    [[nodiscard]] i32 pointer_x() const
    {
        return pointer_x_;
    }

    [[nodiscard]] i32 pointer_y() const
    {
        return pointer_y_;
    }

    [[nodiscard]] const Window* focused() const
    {
        return focused_;
    }

    [[nodiscard]] usize pages() const
    {
        return pages_;
    }

private:
    [[nodiscard]] Status check_manager(const Connection& connection) const;

    // What the pointer is on: a window's content or a part of its frame.
    enum class Part : u8
    {
        none,
        content,
        title,
        minimize,
        maximize,
        close,
        edge,
    };

    struct Hit
    {
        Window* window{};
        Part part{Part::none};
        u32 edges{};
    };

    // From the first button's press to the last one's release the pointer
    // belongs to what it was pressed on.
    struct Grab
    {
        Window* window{};
        Part part{Part::none}; // title: moving; edge: resizing.
        u32 edges{};
        i32 x{}; // The pointer when it began,
        i32 y{};
        i32 window_x{}; // and the window.
        i32 window_y{};
        u32 width{};
        u32 height{};
        u32 device{}; // The bit of the device whose press began it.
        u32 origin{}; // A popup can start a drag of its parent.
    };

    enum class Route : u8
    {
        direct,
        waiting,
        forwarded,
        consumed
    };

    struct Pressed
    {
        u32 code{}; // 0: free; no device sends it.
        u32 devices{};
        u32 window{};
        u32 desktop{};
        u32 serial{};
        bool frame{};
        Route route{};
    };

    struct Intercept
    {
        QueuedEvent event{};
        Route route{};
    };

    // Only the shown desktop can have an active field.
    Window* field_{};
    sched::PtyField* pty_{};
    Window* candidate_{};
    void place_candidate();
    void dismiss_candidate();
    u64 generation_{};
    bool field_pending_{};
    ok_window_rectangle caret_{};
    std::array<Intercept, OK_WINDOW_MAX_INTERCEPTED> intercepted_{};
    u32 first_key_{};
    u32 key_count_{};
    u32 dispatch_{}; // No second offer until the program has handled this serial.
    bool offer_read_{};
    bool decision_read_{};
    void offer_key();
    void stop_repeat(u32 serial);

    struct CandidateAction
    {
        QueuedEvent event{};
        u32 after{};
    };

    std::array<CandidateAction, OK_WINDOW_MAX_INTERCEPTED> actions_{};
    u32 first_action_{};
    u32 action_count_{};
    void candidate_action(QueuedEvent event);
    void dispatch_actions(u32 serial);
    void revoke_method(Desktop& desktop, Retired& retired);
    void field_changed(Connection& connection);
    void end_field(bool recover);
    bool intercept(Pressed& pressed, QueuedEvent event);
    void decide(bool forward, bool answered = false);
    void deliver_key(Window& window, const QueuedEvent& event);
    void check_method();

    struct Area
    {
        i32 x{};
        i32 y{};
        u32 width{};
        u32 height{};
    };

    [[nodiscard]] static bool visible(const Window& window);
    [[nodiscard]] static Area content_area(const Window& window);
    void index_window(Window& window);
    void index_group(Window& window, bool force = false);
    [[nodiscard]] Hit hit() const;
    void press(u32 code, u32 milliseconds, u32 devices);
    void press_button(Pressed& pressed, bool first, u32 milliseconds);
    void release(Pressed& pressed, u32 milliseconds, bool cancelled = false);
    void release_frame();
    void pointer_moved(u32 milliseconds);
    void drag();
    void begin_drag(Window& window, Part part, u32 edges);
    void tell_pointer(Window& window, bool inside, u32 milliseconds);
    void drop_input();
    [[nodiscard]] u8 modifiers(const Desktop& desktop) const;
    [[nodiscard]] bool button_down() const;
    void list_changed(Desktop& desktop);
    u32 scene_flags(const Window& window) const;
    void watch_queue(Connection& connection);
    Connection* timed_{};
    u64 milliseconds_{};
    u64 next_check_{~u64{0}};
    void queue(Connection& connection, const QueuedEvent& event);
    void send(Window& window, const QueuedEvent& event);
    void show(Desktop* desktop);
    void activate(Window& toplevel);
    void appear(Window& toplevel);
    void set_state(Window& toplevel, u32 state);
    void withdraw_oversized(Window& window, u32 width, u32 height);
    void hide_popup(Window& window);
    void resolve_popup(Window& window, bool force = false);
    void fit_popups(Desktop& desktop);
    void raise_root(Window& window);
    void layout_layer(Layer& layer);
    bool update_work(Desktop& desktop, bool screen_changed = false);
    void remove_layer(Window& window);
    static Window* keyboard_focus(Desktop& desktop);
    static void detach_observer(Connection& connection);
    static void mark(WindowMask& mask, u32 number, bool present);
    void fill_screen(Window& toplevel);
    void keep_reachable(Window& toplevel) const;
    void dismiss_others(Desktop& desktop, const Window* kept, u32 serial);
    void dismiss_popup(Window& popup);
    void dismiss_one(Window& popup, u32 serial = 0);
    // After any change: who has the focus and what the pointer is over.
    void settle();
    void rehover();
    void forget(const Window& window);
    Desktop* find_desktop(uptr number);
    Window* find_window(u32 number);
    void remove_window(Window& window, Retired& retired);
    void remove_all(Connection& connection, Retired& retired);
    void hang_up(Connection& connection, Retired& retired);
    void drop_buffer(Buffer& buffer, Retired& retired);
    void release_account(Account& account, Retired& retired);

    struct Space
    {
        usize total{};
        usize ordinary{};
        bool fits{};
    };

    Space space() const;
    [[nodiscard]] usize service_share(const Desktop& desktop, bool shell) const;
    [[nodiscard]] usize service_rest(const Desktop& desktop, bool shell) const;
    [[nodiscard]] usize service_room(const Connection& connection) const;
    Status charge(Desktop& desktop, usize pages, Buffer& record);
    [[nodiscard]] bool newest_press(const Connection& connection, u32 serial) const;
    // Tells the program with the focus about an item it does not know.
    void offer_clipboard();
    void configure(Window& window, u32 width, u32 height);
    void notify(Connection& connection);
    // The scene is not what the compositor last read.
    void scene_changed();
    void picture_changed(Window& window, const ok_window_present& request, bool size);
    [[nodiscard]] u32 cursor() const;
    // The service does not need the buffer any more; its program gets it back at
    // once, or when the compositor lets go of it.
    void give_back(Window& window, Buffer& buffer);
    // The compositor's scene ends.
    void let_go(bool superseded, u32 milliseconds = 0);
    Window* composing_{};
    std::array<Buffer*, OK_WINDOW_MAX_DESKTOP_WINDOWS> held_{};
    void release_picture(Buffer& buffer);
    void compositor_gone();
    [[nodiscard]] bool lock_waits() const;
    void complete_lock(bool blanked);
    void desktops_changed();
    void ready_changed(Desktop& desktop, bool added);
    void publish_lock(Desktop& desktop);
    [[nodiscard]] u32 next_picture();

    std::array<Desktop, OK_WINDOW_MAX_DESKTOPS> desktops_{};
    Account* accounts_{};
    Connection* connections_{};
    Connection* manager_{};
    Connection* compositor_{};
    u32 shown_{};
    u32 input_generation_{};
    u32 last_desktop_{};
    u32 last_window_{};
    Connection* wakes_{}; // Each once, newest first.
    usize pages_{};
    usize ordinary_pages_{};
    PageLimits limits_{};

    enum class ScenePhase : u8
    {
        done,
        copying,
        delivered,
    };

    struct Scene
    {
        u32 serial{};
        ScenePhase phase{};
        u32 black{}; // Displays still showing a substitute for this scene.
        bool lock_eligible{};
        u32 cursor{};
    };

    Scene scene_{};
    u64 cover_nanoseconds_{}; // Deadline of the first outstanding LOCK.
    enum class Cover : u8
    {
        open,
        blanking,
        covered,
    };
    Cover cover_{};
    u32 retiring_{}; // Unconfirmed blanks from former leases.
    u64 cover_generation_{1};
    u32 exposed_{};   // Displays that may still show a desktop.
    u32 uncovered_{}; // Those still awaiting a full post-lock present.
    u32 last_picture_{};
    u32 ordinary_pictures_{};
    std::array<u64, (last_buffer_number + 1) / 64> pictures_{}; // The numbers in use.

    ok_window_screen screen_{};
    i32 pointer_x_{};
    i32 pointer_y_{};
    u32 now_{}; // Milliseconds of the newest input.
    std::array<Pressed, pressed_capacity> pressed_{};
    Grab grab_{};
    Window* hover_{};              // Whose content the pointer is in, as it was told.
    Window* focused_{};            // Which window was told that it has the focus.
    const Window* title_window_{}; // The last press on a title bar.
    u32 title_time_{};
};
} // namespace ok::window
