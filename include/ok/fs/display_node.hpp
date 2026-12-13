#pragma once

#include "ok/core/types.hpp"
#include "ok/fs/attributes.hpp"

namespace ok::fs
{
// Display, input and seat device nodes (docs/modules/display-input.md). The
// device filesystem only names them; the native runtime routes ioctl, read and
// mmap on their descriptors to seat0 (ok/display/seat.hpp).
inline constexpr usize display_node_capacity = 4; // /dev/display0..3, OK_DISPLAY_MAX_DEVICES
inline constexpr usize input_node_capacity = 8;   // /dev/input/event0..7, OK_INPUT_MAX_DEVICES
// Linux numbers where Linux has the device: DRM card (226), evdev (13, 64+N).
// The seat node has no Linux counterpart; it takes a misc minor.
inline constexpr u32 display_major = 226, input_major = 13, input_minor_base = 64;
inline constexpr u32 seat_major = 10, seat_minor = 242;

enum class DisplayNodeKind : u8
{
    none,
    display, // /dev/displayN
    input,   // /dev/input/eventN
    seat,    // /dev/seat0
};

struct DisplayNode
{
    DisplayNodeKind kind{};
    u32 index{};
    constexpr bool operator==(const DisplayNode &) const = default;
};

[[nodiscard]] constexpr FilesystemDevice display_device_number(DisplayNode node)
{
    switch (node.kind)
    {
    case DisplayNodeKind::display:
        return {display_major, node.index};
    case DisplayNodeKind::input:
        return {input_major, input_minor_base + node.index};
    case DisplayNodeKind::seat:
        return {seat_major, seat_minor};
    case DisplayNodeKind::none:
        break;
    }
    return {};
}
} // namespace ok::fs
