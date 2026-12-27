#pragma once

#include "ok/core/native_shutdown.hpp"
#include "ok/interrupt/platform.hpp"

#include <array>

namespace ok::interrupt
{

// A stalled diagnostic port must not veto a committed power action.
template <class Ready, class Pending>
bool console_tx_ready(Ready ready, Pending pending)
{
    do
    {
        for (usize attempt = 0; attempt < 100000; ++attempt)
        {
            if (ready())
            {
                return true;
            }
        }
    } while (!pending());
    return false;
}

// Console bytes a UART receive interrupt's bottom half moved out of the FIFO.
// fill() runs from the bound handler and posts EventSource::console; take()
// runs when the kernel loop serves the console, hands over one byte and posts
// the console again while bytes remain. A full ring leaves the rest in the
// FIFO; take() refills from it once the ring is empty, because an edge line
// does not fire again for bytes that were already waiting. Until the console
// is driven take() reads the UART itself. Any CPU, interrupts disabled.
//
// A level-triggered UART keeps its line asserted while bytes wait, so a full
// ring would be interrupted again as soon as its line is unmasked, and a device
// wait inside a system call (which drains bottom halves but not the console)
// would spin on it. Those UARTs pass `quiet`: quiet(true) turns their receive
// interrupt off while the ring is full and bytes are left behind, and
// quiet(false) turns it back on once take() has emptied the FIFO.
struct NoQuiet
{
    void operator()(bool) const
    {
    }
};

template <usize Capacity>
class ConsoleRing final
{
public:
    template <typename Read, typename Quiet = NoQuiet>
    void fill(Read read, Quiet quiet = {})
    {
        bool pending{};
        {
            const Lock::Guard guard(lock_);
            refill(read, quiet);
            pending = head_ != tail_;
        }
        if (pending)
        {
            post_event(EventSource::console);
        }
    }

    template <typename Read, typename Quiet = NoQuiet>
    int take(Read read, Quiet quiet = {})
    {
        int value;
        bool pending;
        {
            const Lock::Guard guard(lock_);
            if (head_ == tail_)
            {
                if (!event_driven(EventSource::console))
                {
                    return read();
                }
                if (!backlog_)
                {
                    return -1;
                }
                refill(read, quiet);
                if (head_ == tail_)
                {
                    return -1;
                }
            }
            value = bytes_[tail_++ % Capacity];
            pending = head_ != tail_ || backlog_;
        }
        if (pending)
        {
            post_event(EventSource::console);
        }
        return value;
    }

private:
    using Lock = smp::RankedSpinLock<smp::LockRank::device>;
    Lock lock_{};

    template <typename Read, typename Quiet>
    void refill(Read read, Quiet quiet)
    {
        backlog_ = true;
        while (head_ - tail_ < Capacity)
        {
            const int value = read();
            if (value < 0)
            {
                backlog_ = false;
                break;
            }
            bytes_[head_++ % Capacity] = static_cast<u8>(value);
        }
        if (backlog_ != quiet_)
        {
            quiet(backlog_);
            quiet_ = backlog_;
        }
    }

    std::array<u8, Capacity> bytes_{};
    usize head_{0};
    usize tail_{0};
    bool backlog_{false};
    bool quiet_{false};
};

} // namespace ok::interrupt
