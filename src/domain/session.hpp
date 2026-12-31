#pragma once

#include "port.hpp"
#include "service.hpp"
#include "storage.hpp"

namespace ok::domain
{
enum class Exit
{
    call,
    interrupt,
    timer,
    fault,
    guard
};

// The part of a domain's supervision that no device changes: the exchange,
// events, limits and the end. Self gives the device its operations:
//   dispatch(message)      one request, false for a broken protocol
//   stalled()              the device owes a completion for too long
//   delivered(event)       completes an interrupt event
//   fence(end)             silences the device and says what it may still do
//   stop_grace             nanoseconds it may take to stop, slice_limit requests between two waits,
//                          stall_limit ticks without any request
// The network gate serializes every method, with the worker stopped on a trap.
template <class Self, class Board, class Backing>
class Session
{
    // After this long without an end a new series of attempts begins.
    static constexpr u64 healthy_ns = 60'000'000'000;

public:
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] bool live() const
    {
        return id_ && end_ == End::none;
    }

    [[nodiscard]] bool waiting() const
    {
        return live() && waiting_;
    }

    [[nodiscard]] End end() const
    {
        return end_;
    }

    [[nodiscard]] u64 calls() const
    {
        return calls_;
    }

    // Untrusted text from a domain that has ended: printable ASCII, or empty.
    [[nodiscard]] std::string_view text() const
    {
        return {text_.data(), text_size_};
    }

    [[nodiscard]] u64 generation() const
    {
        return id_;
    }

    [[nodiscard]] u64 deadline() const
    {
        return deadline_;
    }

    [[nodiscard]] u64 interrupts() const
    {
        return interrupts_;
    }

    [[nodiscard]] u64 timers() const
    {
        return timers_;
    }

    [[nodiscard]] bool attached() const
    {
        return attached_;
    }

    [[nodiscard]] bool transmitted() const
    {
        return s_.net.link.stats.tx_packets != 0;
    }

    [[nodiscard]] bool watchdog_fired() const
    {
        return stalls_ == Self::stall_limit;
    }

    // The device was not reset. Nobody may ever use the memory again whose bus addresses it knows.
    [[nodiscard]] bool lingering() const
    {
        return lingering_;
    }

    [[nodiscard]] bool guard_fault() const
    {
        return guard_;
    }

    void interrupt(u64 binding)
    {
        if (live() && binding == id_)
        {
            irq_ = true;
        }
    }

    void resume(u64 now, bool stop)
    {
        if (!live())
        {
            return;
        }
        if (port_.corrupt() || now < now_)
        {
            finish(End::protocol);
            return;
        }
        now_ = now;
        if (stop && !stopping_)
        {
            stopping_ = true;
            stopping_at_ = now;
        }
        // The driver was told to stop and waits for something else.
        if (told_ && now - stopping_at_ >= Self::stop_grace)
        {
            finish(End::protocol);
            return;
        }
        if (!stopping_ && self().stalled())
        {
            finish(End::timeout);
            return;
        }
        // Four quick failures in a row are final. One failure a day is not.
        if (ready_ && now - ready_at_ >= healthy_ns)
        {
            owner_.attempts = 0;
        }
        if (!waiting_)
        {
            return;
        }
        ll_message event{};
        event.sequence = events_ + 1;
        if (stopping_ && !told_)
        {
            told_ = true;
            event.operation = LL_SHUTDOWN;
        }
        else if (irq_)
        {
            event.operation = LL_IRQ;
            irq_ = false;
            ++interrupts_;
            self().delivered(event);
        }
        else if (now >= deadline_)
        {
            event.operation = LL_TIMER;
            ++timers_;
        }
        else if (attached_ && (s_.net.tx.head != s_.net.tx.tail || port_.emptied()))
        {
            event.operation = LL_NET_WAKE;
        }
        else
        {
            return;
        }
        event.handle = header_.device;
        event.generation = id_;
        event.size = sizeof(event);
        event.value = now / LL_TICK_NS;
        waiting_ = false;
        deadline_ = 0;
        if (!++events_ || ll_put(&s_.wire.events, &event) != 1)
        {
            finish(End::protocol);
        }
    }

    void trap(Exit reason)
    {
        if (!live() || waiting_)
        {
            return;
        }
        if (reason == Exit::fault || reason == Exit::guard)
        {
            guard_ = reason == Exit::guard;
            finish(End::fault);
            return;
        }
        // Also bound a loop of valid calls that never parks.
        if (++slice_ > Self::slice_limit || (reason == Exit::timer && ++stalls_ >= Self::stall_limit))
        {
            finish(End::timeout);
            return;
        }
        if (reason != Exit::call)
        {
            return;
        }
        stalls_ = 0;
        ll_message r{};
        auto& wire = s_.wire;
        if (__builtin_memcmp(&header_, &wire.header, sizeof(header_)) || ll_get(&wire.commands, &r) != 1
            || wire.commands.head != wire.commands.tail || wire.replies.head != wire.replies.tail
            || wire.events.head != wire.events.tail || r.generation != id_ || !++calls_ || r.sequence != calls_
            || r.size != sizeof(r) || r.status || r.auxiliary || r.reserved
            || (r.operation == LL_HELLO) != (calls_ == 1) || !self().dispatch(r))
        {
            finish(End::protocol);
            return;
        }
        if (live() && ll_put(&wire.replies, &r) != 1)
        {
            finish(End::protocol);
        }
    }

    void finish(End reason)
    {
        if (!live())
        {
            return;
        }
        end_ = reason;
        deadline_ = 0;
        port_.detach();
        const auto fence = self().fence(reason);
        if (!board_.retire() || fence == Fence::unsafe)
        {
            owner_.blocked = true;
            end_ = End::unsafe;
            return;
        }
        lingering_ = fence == Fence::lingering;
        if (fence != Fence::drained && !lingering_)
        {
            owner_.blocked = true;
            end_ = End::quarantined;
            return;
        }
        for (; text_size_ < text_.size(); ++text_size_)
        {
            const char c = s_.net.text[text_size_];
            if (c < ' ' || c > '~')
            {
                break;
            }
            text_[text_size_] = c;
        }
        s_.clear();
        owner_.occupied = false;
    }

protected:
    Session(Supervisor& owner, Backing& storage, Board& board, Port& port)
        : owner_(owner)
        , s_(storage)
        , board_(board)
        , port_(port)
    {
    }

    [[nodiscard]] bool available() const
    {
        return !owner_.occupied && !owner_.blocked && owner_.attempts < 4 && !id_;
    }

    Status refuse(Status reason)
    {
        end_ = End::refused;
        return reason;
    }

    // The program is admitted. Give the domain its identity and its device.
    Status begin(u16 minor, u32 target, u32 profile, u32 heap_pages, u32 scenario)
    {
        owner_.occupied = true;
        id_ = ++owner_.generation;
        ++owner_.attempts;
        header_ = {
            LL_MAGIC,
            LL_MAJOR,
            minor,
            sizeof(ll_exchange),
            target,
            profile,
            profile,
            id_,
            token(1),
            LL_PAGE,
            LL_TICK_NS,
            LL_SLOTS,
            heap_pages,
            scenario,
            0
        };
        s_.wire.header = header_;
        if (!board_.publish(s_) || !board_.claim(id_))
        {
            finish(End::refused);
            return Status::denied("domain mapping or device");
        }
        return {};
    }

    [[nodiscard]] u64 token(u32 index) const
    {
        return id_ << 32 | index;
    }

    bool arm(u64 ticks)
    {
        if (!ticks || ticks > 50 || deadline_ || now_ > ~u64{0} - ticks * LL_TICK_NS)
        {
            return false;
        }
        deadline_ = now_ + ticks * LL_TICK_NS;
        return true;
    }

    // Parks the worker. A driver that offers a link gets it published here.
    bool park(bool link, u64 config)
    {
        if (!deadline_
            || (link
                && (s_.net.tx.head != s_.net.tx.tail
                    || (attached_ ? !port_.refresh(config) : !port_.attach(s_.net, id_, config)))))
        {
            return false;
        }
        if (!ready_)
        {
            ready_ = true;
            ready_at_ = now_;
        }
        attached_ |= link;
        waiting_ = true;
        slice_ = 0;
        return true;
    }

    // The operations that every device has.
    bool common(const ll_message& r)
    {
        switch (r.operation)
        {
            case LL_STOP:
                // A domain that serves nobody may also stop when its work is done.
                if (!stopping_ && header_.required != LL_PCI)
                {
                    return false;
                }
                finish(End::stopped);
                return true;
            case LL_ABORT:
                finish(End::fault);
                return true;
            default:
                return false;
        }
    }

    Supervisor& owner_;
    Backing& s_;
    Board& board_;
    Port& port_;
    ll_header header_{};
    u64 id_{}, calls_{}, now_{}, deadline_{};
    bool attached_{}, waiting_{};

private:
    Self& self()
    {
        return static_cast<Self&>(*this);
    }

    End end_{};
    u64 events_{}, interrupts_{}, timers_{}, ready_at_{}, stopping_at_{};
    std::array<char, LL_TEXT_MAX> text_{};
    usize text_size_{};
    u32 stalls_{}, slice_{};
    bool ready_{}, irq_{}, stopping_{}, told_{}, guard_{}, lingering_{};
};
} // namespace ok::domain
