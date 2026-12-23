#pragma once

// Driver-backed user pages (GPU plan K2 row 15, ok/arch/execution.hpp
// insert_device_page / clear_device_pages) on this profile's translation
// hardware: user code loads through a page no record describes, the page is
// cleared and the same load faults, another frame is inserted and the load
// sees it (no stale TLB entry or cache record survives the clear). The probe
// snippet loads the word at its stack pointer into the first syscall argument
// and makes a syscall, so the frame's stack pointer is the device page.

#include "ok/arch/execution.hpp"

#include <string_view>

namespace ok::test::device_pages
{
namespace hw = arch::execution;

// A page of the user window that no probe space maps.
inline constexpr uptr address = hw::user_end - 0x01000000;
// The two frames the page shows in turn (kernel image RAM, admitted like
// a record's frame).
alignas(hw::page_size) inline u8 frames[2][hw::page_size]{};

template <typename Trap>
struct Result
{
    Trap trap;
    uptr value;
};

// `run(sp)` enters the probe snippet with that stack
// pointer in `space` until a trap other than a timer and returns {trap,
// syscall argument 0}. Returns an empty view, or what failed (a literal, so
// .data() is a C string; built with sv, so no strlen in freestanding probes).
template <typename Run>
std::string_view check(hw::AddressSpace& space, Run&& run)
{
    using namespace std::string_view_literals;
    const auto word = [](uptr frame) { return *reinterpret_cast<const volatile uptr*>(frame); };
    const uptr frame_a = reinterpret_cast<uptr>(frames[0]), frame_b = reinterpret_cast<uptr>(frames[1]);
    *reinterpret_cast<volatile uptr*>(frame_a) = static_cast<uptr>(0x5a5a5a5a5a5a5a5aULL);
    *reinterpret_cast<volatile uptr*>(frame_b) = static_cast<uptr>(0x0123456789abcdefULL);
    const hw::PageMapping first{address, frame_a, hw::page_read, 0, hw::device_page_attribute(0)};
    if (!hw::insert_device_page(space, first))
    {
        return "insert"sv;
    }
    if (hw::insert_device_page(space, first).code() != StatusCode::already_exists)
    {
        return "duplicate insert"sv;
    }
    if (!hw::user_range(space, address, sizeof(uptr)) || hw::user_range(space, address, 1, true))
    {
        return "kernel view of the inserted page"sv;
    }
    uptr copied{};
    if (!hw::copy_from_user(space, &copied, address, sizeof(copied)) || copied != word(frame_a))
    {
        return "kernel copy"sv;
    }
    auto result = run(address);
    if (result.trap.kind != hw::TrapKind::syscall || result.value != word(frame_a))
    {
        return "user load"sv;
    }
    auto cleared = hw::clear_device_pages(space, address, 1);
    if (!cleared || cleared.value() != 1)
    {
        return "clear"sv;
    }
    if (hw::user_range(space, address, 1))
    {
        return "kernel view of the cleared page"sv;
    }
    result = run(address);
    if (result.trap.kind != hw::TrapKind::page_fault)
    {
        return "user load of the cleared page"sv;
    }
    const hw::PageMapping second{address, frame_b, hw::page_read, 0, hw::device_page_attribute(0)};
    if (!hw::insert_device_page(space, second))
    {
        return "second insert"sv;
    }
    result = run(address);
    if (result.trap.kind != hw::TrapKind::syscall || result.value != word(frame_b))
    {
        return "stale translation"sv;
    }
    cleared = hw::clear_device_pages(space, address, 1);
    if (!cleared || cleared.value() != 1 || hw::user_range(space, address, 1))
    {
        return "final clear"sv;
    }
    return {};
}
} // namespace ok::test::device_pages
