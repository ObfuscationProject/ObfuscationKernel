#pragma once

// Native driver interfaces of the display and input mechanism
// (docs/modules/display-input.md). Display and input drivers are
// distribution driver modules (ObfuscationOS drivers/display, drivers/input):
// they implement these interfaces and publish the object through
// native_module_publish_device with ModuleDeviceClass::display or ::input and
// the interface name below. The kernel acquires the device, keeps the counted
// reference for as long as it is attached, and calls it only under the kernel
// lock. A device is chosen at run time from whatever modules loaded, so these
// are virtual: a runtime device boundary.

#include "ok/core/types.hpp"

#include <span>
#include <string_view>

namespace ok::display
{

// Names compared by content, not shared state: internal linkage, so a module
// build that uses one keeps no vague-linkage copy of a kernel object (the OS
// packaging step refuses unexported ones, ok/core/kernel_state.hpp).
constexpr std::string_view scanout_interface{"ok.display.scanout.v1"};
constexpr std::string_view input_interface{"ok.input.device.v2"};

struct ScanoutMode
{
    u32 width{0};
    u32 height{0};
    u32 pitch{0};       // bytes between rows of framebuffer()
    u32 refresh_mhz{0}; // 60000 = 60 Hz
    bool hardware_vblank{false};
};

class ScanoutDevice
{
public:
    [[nodiscard]] virtual ScanoutMode mode() const = 0;
    // The device's own scanout memory: mode().pitch * mode().height bytes of
    // native-endian 0x00RRGGBB words, valid while the device is published.
    [[nodiscard]] virtual u32* framebuffer() = 0;
    // The seat lease holder starts presenting: make framebuffer() the visible
    // image (ramfb points the firmware at it; virtio-gpu sets the scanout).
    virtual Status activate() = 0;
    // The rectangle of framebuffer() changed; push it to the display.
    virtual Status flush(u32 x, u32 y, u32 width, u32 height) = 0;
    // The lease ended. The kernel then lets its rescue console take the
    // display back (ok_platform_display_reclaim).
    virtual Status deactivate() = 0;

    // Modes the device can switch to; mode() is the active one. A device with
    // one mode keeps the defaults. set_mode may move framebuffer().
    [[nodiscard]] virtual usize mode_count() const
    {
        return 1;
    }

    [[nodiscard]] virtual ScanoutMode mode_at(usize index) const
    {
        return index ? ScanoutMode{} : mode();
    }

    [[nodiscard]] virtual usize active_mode() const
    {
        return 0;
    }

    virtual Status set_mode(usize index)
    {
        return index ? Status::invalid_argument("the device has one mode") : Status::success();
    }

protected:
    ~ScanoutDevice() = default;
};

// One event as a driver reports it; the kernel adds the timestamp. Types and
// codes are the ok/uapi/input.h numbering (Linux evdev values).
struct InputRecord
{
    u16 type{0};
    u16 code{0};
    i32 value{0};
};

enum class InputOrigin : u8
{
    poll,
    interrupt
};

// Keep the origin with the record from staging through dequeue.
struct InputSample
{
    InputRecord record{};
    InputOrigin origin{};

    constexpr InputSample() = default;

    constexpr InputSample(InputRecord value, InputOrigin source)
        : record(value)
        , origin(source)
    {
    }
};

// The range of one absolute axis: minimum < maximum, both reachable.
struct InputAxis
{
    i32 minimum{0};
    i32 maximum{0};
    u32 resolution{0}; // units per millimetre, 0 = unknown
};

class InputDevice
{
public:
    // Bit (1 << OK_INPUT_TYPE_*) for every event type the device reports.
    [[nodiscard]] virtual u32 capabilities() const = 0;
    // Moves the events the hardware has delivered since the last call into
    // `events` (never more than its size) and returns how many it wrote.
    // Only zero confirms an empty backlog.
    virtual usize poll(std::span<InputSample> events) = 0;

    // A lease starts or ends. A device that shares hardware with the kernel
    // rescue console takes it here and gives it back (lend_rescue_input).
    virtual Status activate()
    {
        return Status::success();
    }

    virtual Status deactivate()
    {
        return Status::success();
    }

    // The range of absolute axis `code` (OK_INPUT_ABS_*); not_found when the
    // device does not report it. A device with OK_INPUT_TYPE_ABS answers for
    // every axis it sends.
    [[nodiscard]] virtual Result<InputAxis> axis(u16 code) const
    {
        static_cast<void>(code);
        return Status::not_found("the input device has no such absolute axis");
    }

protected:
    // On confirmed loss, discard staged reports, call this in poll and return zero.
    void report_loss()
    {
        lost_ = true;
    }

    ~InputDevice() = default;

private:
    friend class Seat;
    bool lost_{};
};

// The platform's rescue keyboard controller (the PC's i8042) is lent to a
// driver module while a lease holder reads it: the kernel rescue console then
// leaves the controller alone. Under the BKL, serialize with the driver's
// pump and preserve the returned mouse packet size and controller settings.
struct Ps2Framing
{
    usize packet_size{};
    usize mouse_tail{}, key_tail{};

    // A second loan may precede the end of the first owner's packet.
    void leave(usize mouse_index, bool extended)
    {
        if (mouse_index && mouse_index < packet_size)
        {
            mouse_tail = packet_size - mouse_index;
        }
        if (extended)
        {
            key_tail = 1;
        }
    }

    bool discard_mouse()
    {
        return consume(mouse_tail);
    }

    bool discard_key(u8 byte)
    {
        if (consume(key_tail))
        {
            return true;
        }
        if (byte == 0xe1)
        {
            key_tail = 5; // Set 1 Pause.
            return true;
        }
        return false;
    }

private:
    static bool consume(usize& remaining)
    {
        if (!remaining)
        {
            return false;
        }
        --remaining;
        return true;
    }
};

void lend_rescue_input(bool lent, Ps2Framing& framing);
[[nodiscard]] bool rescue_input_lent();

// The platform's own transfer that gives a display back to the rescue console
// (ok_platform_display_reclaim). Without `finish` it only looks: busy while
// the device still owns the descriptor. With it the call waits for a bounded
// time and repeats a reclaim that failed: busy when the device still owns the
// descriptor, io_error when it refused. Success on platforms without one.
// Under the kernel lock; `finish` only when no lease is left.
[[nodiscard]] Status settle_rescue_console(bool finish);

} // namespace ok::display
