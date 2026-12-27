#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::detail
{

// Counter ticks per second, measured against a clock chip that raises an
// "updating" flag for a moment before each new second.
//
// The flag alone is not enough: it is up for a fraction of a millisecond, so
// a virtual CPU that does not run then misses it and takes two or three
// seconds for one. Each mark therefore also reads the chip's seconds, soon
// enough that they are the ones the flag announced, and an interval is as
// long as the chip says it was.
//
// Reference: u32 count(); bool updating(); u8 second() (0 to 59, read while
// not updating). Zero is returned when the chip does not advance, or when no
// interval could be verified within `max_intervals`.
template <typename Reference>
class SecondReference
{
public:
    static constexpr u32 max_intervals = 16;
    // More could wrap a 32-bit counter unseen.
    static constexpr u32 max_seconds = 8;
    static constexpr u32 max_polls = 100000000;
    // A mark this tight (in parts of a second) ends the search at once; while
    // the CPU is being taken away, the tightest verified interval is kept.
    static constexpr u32 good_fraction = 16384;
    static constexpr u32 usable_fraction = 64;

    explicit SecondReference(Reference& reference)
        : reference_{reference}
    {
    }

    u32 frequency()
    {
        Mark first{}, second{};
        if (!next(first))
        {
            return 0;
        }
        u32 best = 0, best_error = ~u32{0};
        for (u32 interval = 0; interval < max_intervals; ++interval, first = second)
        {
            if (!next(second))
            {
                return 0;
            }
            const u32 seconds = (second.second + 60u - first.second) % 60;
            if (seconds == 0 || seconds > max_seconds)
            {
                continue;
            }
            const u32 ticks = (second.after - first.after) / seconds;
            // A chip second read long after its flag may belong to a later one.
            const u32 late = first.delay > second.delay ? first.delay : second.delay;
            if (late > ticks / 4)
            {
                continue;
            }
            const u32 error = (first.width > second.width ? first.width : second.width) / seconds;
            if (error < best_error)
            {
                best = ticks;
                best_error = error;
            }
            if (best_error <= best / good_fraction)
            {
                break;
            }
        }
        return best_error <= best / usable_fraction ? best : 0;
    }

private:
    // The flag rose at some point in the `width` ticks before `after`, and the
    // seconds were read within `delay` ticks of it.
    struct Mark
    {
        u32 after{}, width{}, delay{};
        u8 second{};
    };

    bool next(Mark& mark)
    {
        u32 before = 0;
        if (!wait(false, before) || !wait(true, before))
        {
            return false;
        }
        mark.after = reference_.count();
        mark.width = mark.after - before;
        if (!wait(false, before))
        {
            return false;
        }
        mark.second = reference_.second();
        mark.delay = reference_.count() - mark.after + mark.width;
        return true;
    }

    // `before` is the counter ahead of the poll that saw the wanted state's
    // predecessor last, so the change lies after it.
    bool wait(bool wanted, u32& before)
    {
        for (u32 poll = 0; poll < max_polls; ++poll)
        {
            const u32 now = reference_.count();
            if (reference_.updating() == wanted)
            {
                if (!wanted)
                {
                    before = now;
                }
                return true;
            }
            before = now;
        }
        return false;
    }

    Reference& reference_;
};

} // namespace ok::arch::detail
