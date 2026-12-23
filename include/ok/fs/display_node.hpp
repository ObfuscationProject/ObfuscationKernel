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
// Linux numbers where Linux has the device: evdev (13, 64+N). /dev/displayN
// has no Linux counterpart, so it takes a major of Linux's local/experimental
// range (240, display UAPI version 2, OK_DISPLAY_NODE_MAJOR); 226 belongs to
// the DRM nodes (/dev/dri/cardN, renderD128+N), which libdrm and other Linux
// programs check by major (GPU plan decision 6). The seat node has no Linux
// counterpart either; it takes a misc minor.
inline constexpr u32 display_major = 240, input_major = 13, input_minor_base = 64;
inline constexpr u32 seat_major = 10, seat_minor = 242;
// /dev/windows (docs/modules/window-service.md), a node of the module file table.
inline constexpr u32 window_major = 10, window_minor = 243;
inline constexpr u32 drm_major = 226; // Reserved for module character devices (DRM).
static_assert(display_major != drm_major);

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
    constexpr bool operator==(const DisplayNode&) const = default;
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
