#pragma once

// From a seat device's records (ok/uapi/input.h) to the window service's
// pointer and keys. A device reports one movement as several records that a
// SYN ends; a button in between is pressed where the pointer is by then.

#include "ok/display/device.hpp"
#include "ok/uapi/input.h"
#include "ok/window/service.hpp"

namespace ok::window
{
class InputDecoder final
{
public:
    // `axes`: the range of the device's absolute x and y; empty when it has none.
    void feed(Service& service, const ok_input_event& event, const std::array<display::InputAxis, 2>& axes, u32 device)
    {
        // A movement half reported before a desktop switch belongs to neither
        // desktop. An absolute place is where the device is, so it stays.
        if (partial_ && generation_ != service.input_generation())
        {
            drop_movement();
            discarding_ = true;
        }
        if (discarding_)
        {
            discarding_ = event.type != OK_INPUT_TYPE_SYN;
            if (event.type == OK_INPUT_TYPE_REL)
            {
                return;
            }
        }
        if (event.type == OK_INPUT_TYPE_REL || event.type == OK_INPUT_TYPE_ABS)
        {
            generation_ = service.input_generation();
            partial_ = true;
        }
        const auto milliseconds = static_cast<u32>(event.timestamp_ns / 1'000'000);
        if (event.type == OK_INPUT_TYPE_KEY || event.type == OK_INPUT_TYPE_ABS
            || (event.type == OK_INPUT_TYPE_REL && event.value))
        {
            service.activity(event.timestamp_ns);
        }
        switch (event.type)
        {
            case OK_INPUT_TYPE_REL:
                (event.code == OK_INPUT_REL_X       ? right_
                 : event.code == OK_INPUT_REL_Y     ? down_
                 : event.code == rel_wheel_side     ? turned_right_
                 : event.code == OK_INPUT_REL_WHEEL ? turned_up_
                                                    : ignored_) += event.value;
                break;
            case OK_INPUT_TYPE_ABS:
                if (event.code <= OK_INPUT_ABS_Y && axes[event.code].minimum < axes[event.code].maximum)
                {
                    place_[event.code] = scaled(event.value, axes[event.code]);
                    placed_ = true;
                }
                break;
            case OK_INPUT_TYPE_KEY:
                flush(service, milliseconds);
                if (event.value != OK_INPUT_KEY_REPEATED)
                {
                    service.key(event.code, event.value == OK_INPUT_KEY_PRESSED, milliseconds, device);
                }
                break;
            case OK_INPUT_TYPE_SYN:
                partial_ = false;
                flush(service, milliseconds);
                break;
            default:
                break;
        }
    }

private:
    static constexpr u32 rel_wheel_side = 6;

    static u32 scaled(i32 value, const display::InputAxis& axis)
    {
        const i64 range = i64{axis.maximum} - axis.minimum;
        const i64 offset = i64{value} - axis.minimum;
        return static_cast<u32>((offset < 0 ? 0 : offset > range ? range : offset) * 65535 / range);
    }

    void flush(Service& service, u32 milliseconds)
    {
        if (placed_)
        {
            service.place_pointer(place_[0], place_[1], milliseconds);
        }
        if (right_ || down_)
        {
            service.move_pointer(right_, down_, milliseconds);
        }
        service.wheel(turned_up_, turned_right_, milliseconds);
        drop_movement();
        placed_ = false;
    }

    void drop_movement()
    {
        for (auto* sum : {&right_, &down_, &turned_up_, &turned_right_, &ignored_})
        {
            *sum = {};
        }
    }

    // Wrapping sums: a device that floods without a SYN only loses its place.
    struct Sum
    {
        u32 value{};

        Sum& operator+=(i32 change)
        {
            value += static_cast<u32>(change);
            return *this;
        }

        operator i32() const
        {
            return static_cast<i32>(value);
        }
    };

    Sum right_{};
    Sum down_{};
    Sum turned_up_{};
    Sum turned_right_{};
    Sum ignored_{};
    std::array<u32, 2> place_{}; // The last of each axis: a device reports only what changed.
    u32 generation_{};
    bool placed_{};
    bool partial_{};
    bool discarding_{};
};
} // namespace ok::window
