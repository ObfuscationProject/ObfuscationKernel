#pragma once

// The window service's state (docs/modules/window-service.md): desktops, the
// connections of their programs, windows in stacking order, window buffers and
// the events each connection has still to read.
//
// This class is pure state, as the display's seat is: it allocates nothing,
// copies nothing from user space, wakes nobody and knows no process. The node
// (src/window/node.cpp) brings the memory of every record, checks who calls,
// and gives back what a request retired once the service's lock is dropped.
// Every call runs under that lock.
//
// An event is a fact about a window that its program has not read yet, kept in
// the window itself. So no event is lost however slow the reader is, a newer
// CONFIGURE replaces an unread one, and there is no queue to bound.

#include "ok/core/types.hpp"
#include "ok/uapi/window.h"

#include <array>
#include <span>
#include <string_view>

namespace ok::window
{
inline constexpr usize buffer_page_size = 4096;
// A buffer's number names its mmap offset: 2^28 bytes apart, the largest
// buffer (8192 * 8192 * 4). 16-bit numbers keep the offset inside the 44 bits
// a 32-bit program's mmap2 can express.
inline constexpr u32 buffer_offset_shift = 28;
inline constexpr u32 last_buffer_number = 0xffff;
// Connections one user other than root may hold open, in all roles.
inline constexpr u32 user_connection_capacity = 128;
static_assert(u64{OK_WINDOW_MAX_EDGE} * OK_WINDOW_MAX_EDGE * 4 <= u64{1} << buffer_offset_shift);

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
};

struct Buffer
{
    Buffer* next{}; // Only in a Retired list.
    u32 number{};
    u32 width{};
    u32 height{};
    u32 format{};
    u32 pitch{};
    usize pages{};
    void* storage{}; // The node's: the pages themselves.
    BufferState state{BufferState::program};
    bool release_unread{};
    u32 references{}; // The window's one and one per mapping.
    u32 desktop{};    // The number of the desktop it is charged to.
};

struct Window
{
    Window* next{}; // Its connection's windows, newest first; or a Retired list.
    Window* below{};
    Window* above{};
    Connection* connection{};
    Window* parent{};
    u32 number{};
    u32 kind{};
    i32 x{}; // On the desktop; a popup's is relative to its parent.
    i32 y{};
    u32 state{}; // OK_WINDOW_STATE_*
    u32 minimum_width{};
    u32 minimum_height{};
    u32 maximum_width{};
    u32 maximum_height{};
    Text title{};
    Text application{};

    std::array<Buffer*, OK_WINDOW_MAX_BUFFERS> buffers{};
    Buffer* content{}; // Null until the first PRESENT and once dismissed.
    bool dismissed{};

    // What the program has not read.
    bool configure_unread{};
    bool close_unread{};
    bool dismissed_unread{};
    u32 serial{}; // Of the newest CONFIGURE, with its size:
    u32 width{};
    u32 height{};
};

struct Desktop
{
    u32 number{}; // 0: a free slot.
    u32 uid{};
    bool greeter{};
    u32 connections{};
    u32 windows{};
    Window* bottom{}; // Stacking order, linked through above and below.
    Window* top{};
    usize pages{}; // Buffer pages charged to it.
};

struct Connection
{
    Connection* next{};
    void* file{}; // The node's: whom to wake.
    u32 owner{};  // The uid that opened it.
    u32 role{};
    Desktop* desktop{};
    Window* windows{};
    u32 window_count{};
    u32 last_buffer{};
    bool ended{}; // Its desktop is gone.
    bool ended_unread{};
    bool wake{}; // Something became readable since the node last looked.
};

// Records a request took out of the service, for the node to free.
struct Retired
{
    Window* windows{};
    Buffer* buffers{};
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

    // `uid`: the caller's effective user, here and in connect.
    Status open(Connection& connection, u32 uid, void* file);
    void close(Connection& connection, Retired& retired);
    Status connect(Connection& connection, u32 uid, const ok_window_connect& request);

    Status create_desktop(const Connection& manager, ok_window_desktop& request);
    Status end_desktop(const Connection& manager, uptr number, Retired& retired);
    Status show_desktop(const Connection& manager, uptr number);

    // `record`: value-initialized; the service's from success until it is retired.
    Status create_window(Connection& connection, ok_window_create& request, Window& record);
    Status destroy_window(Connection& connection, uptr number, Retired& retired);
    Status set_window(Connection& connection, const ok_window_set& request);

    // A buffer comes in two steps, so that its pages are found and cleared
    // without the lock: reserve charges it and describes it in `record`;
    // attach gives it to its window, or fails and leaves the caller to cancel.
    Status reserve_buffer(Connection& connection, ok_window_buffer& request, Buffer& record);
    Status attach_buffer(Connection& connection, ok_window_buffer& request, Buffer& record);
    void cancel_buffer(const Buffer& record);
    Status destroy_buffer(Connection& connection, uptr number, Retired& retired);
    Status present(Connection& connection, const ok_window_present& request);

    // A mapping keeps the pages and their charge, not the buffer.
    Result<Buffer*> map_buffer(Connection& connection, u64 offset, u64 length);
    static void duplicate_mapping(Buffer& buffer);
    void unmap_buffer(Buffer& buffer, Retired& retired);

    // What the user asks of any window; step 2 brings the requests.
    Status resize(u32 window, u32 width, u32 height);
    Status ask_close(u32 window);
    Status dismiss(u32 popup);

    // Whole events, as many as fit; would_block when none is due.
    Result<usize> read(Connection& connection, std::span<ok_window_event> out);
    [[nodiscard]] static bool readable(const Connection& connection);
    // The next connection with news, once per change.
    Connection* take_wake();

    [[nodiscard]] const Desktop* desktop(uptr number) const;

    [[nodiscard]] u32 shown() const
    {
        return shown_;
    }

    [[nodiscard]] usize pages() const
    {
        return pages_;
    }

private:
    Desktop* find_desktop(uptr number);
    Window* find_window(u32 number);
    void remove_window(Window& window, Retired& retired);
    void remove_all(Connection& connection, Retired& retired);
    void drop_buffer(Buffer& buffer, Retired& retired);
    void uncharge(const Buffer& buffer);
    void configure(Window& window, u32 width, u32 height);
    void notify(Connection& connection);

    std::array<Desktop, OK_WINDOW_MAX_DESKTOPS> desktops_{};
    Connection* connections_{};
    const Connection* manager_{};
    u32 shown_{};
    u32 last_desktop_{};
    u32 last_window_{};
    bool wake_{};
    usize pages_{};
    PageLimits limits_{};
};
} // namespace ok::window
