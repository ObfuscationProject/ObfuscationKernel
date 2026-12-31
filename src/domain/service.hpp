#pragma once

#include "block.hpp"
#include "image.hpp"
#include "ok/arch/direct.hpp"

namespace ok::domain
{
struct alignas(LL_PAGE) Storage
{
    Image image{};
    alignas(LL_PAGE) ll_exchange wire{};
    alignas(LL_PAGE) u8 arena[LL_ARENA_PAGES][LL_PAGE]{};
    alignas(LL_PAGE) ll_block_page dma{};
    Queue queue{};
    u8 stack[LL_STACK_TOP - LL_STACK_BASE]{};
};

static_assert(sizeof(Storage) == 14 * LL_PAGE);

enum class End
{
    none,
    stopped,
    refused,
    protocol,
    fault,
    timeout,
    device,
    unsafe,
    quarantined
};

struct Report
{
    End end{};
    u32 charged{}, peak{}, ticks{}, calls{}, interrupts{}, timers{}, pages{}, stalled_ticks{};
    bool submitted{};
};

struct Supervisor
{
    u64 generation{};
    // Starts since the last generation that ran for a while.
    u32 attempts{};
    bool occupied{};
    bool blocked{};
};

template <typename T>
concept Platform = BlockBus<T> && requires(T& p, Storage& storage, u32 mask, bool writing) {
    { p.publish(storage) } -> std::same_as<bool>;
    p.permissions(mask, writing, writing);
    { p.retire() } -> std::same_as<bool>;
};

// The boot CPU serializes every method, with the worker stopped on a trap.
template <Platform Board>
class Service final
{
public:
    Service(Supervisor& owner, Storage& storage, Board& board)
        : owner_(owner)
        , s_(storage)
        , board_(board)
        , device_(board)
    {
    }

    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    Status start(Bytes file, Bytes manifest, const Policy& policy, u32 scenario)
    {
        if (owner_.occupied || owner_.blocked || owner_.generation >= 4 || report_.end != End::none || scenario > 3)
        {
            return Status::busy("domain unavailable");
        }
        if (auto status = admit(s_.image, file, manifest, policy); !status)
        {
            report_.end = End::refused;
            return status;
        }
        owner_.occupied = true;
        generation_ = ++owner_.generation;
        header_ = {
            LL_MAGIC,
            LL_MAJOR,
            LL_MINOR,
            sizeof(ll_exchange),
            LL_X86_64,
            LL_SPLIT_BLOCK,
            LL_SPLIT_BLOCK,
            generation_,
            token(1),
            LL_PAGE,
            LL_TICK_NS,
            LL_SLOTS,
            LL_ARENA_PAGES,
            scenario,
            0
        };
        s_.wire.header = header_;
        // Includes guarded worker backing, both queue pages and alignment slack.
        report_.charged = report_.peak = sizeof(Storage);
        if (!board_.publish(s_))
        {
            finish(End::refused);
            return Status::unsupported("domain protection unavailable");
        }
        if (auto status = device_.claim(); !status)
        {
            finish(End::refused);
            return status;
        }
        live_ = true;
        return Status::success();
    }

    [[nodiscard]] bool live() const
    {
        return live_;
    }

    [[nodiscard]] bool waiting() const
    {
        return waiting_;
    }

    [[nodiscard]] u64 generation() const
    {
        return generation_;
    }

    [[nodiscard]] const Report& report() const
    {
        return report_;
    }

    void trap()
    {
        if (!live_ || waiting_)
        {
            return;
        }
        auto& wire = s_.wire;
        ll_message request{};
        if (++report_.calls > 128 || ll_get(&wire.commands, &request) != 1 || wire.commands.head != wire.commands.tail
            || wire.replies.tail != wire.replies.head || request.size != sizeof(request)
            || request.generation != generation_ || request.sequence != report_.calls || request.reserved
            || request.flags || request.status || request.auxiliary || (request.operation == LL_HELLO) != (!ready_)
            || __builtin_memcmp(&wire.header, &header_, sizeof(header_)))
        {
            finish(End::protocol);
            return;
        }
        // A synchronous call reserves one reply. No other writer can run until return.
        if (!dispatch(request))
        {
            finish(End::protocol);
            return;
        }
        if (!live_)
        {
            return;
        }
        last_progress_ = report_.ticks;
        board_.permissions(pages_, pinned_, !device_.busy());
        if (ll_put(&wire.replies, &request) != 1)
        {
            finish(End::protocol);
        }
    }

    void tick()
    {
        if (!live_)
        {
            return;
        }
        ++report_.ticks;
        if (report_.ticks >= 200 || (!waiting_ && report_.ticks - last_progress_ >= 2)
            || ((irq_pending_ || irq_sequence_) && report_.ticks - irq_tick_ >= 2)
            || (device_.busy() && report_.ticks - submitted_ >= 50))
        {
            report_.stalled_ticks = report_.ticks - last_progress_;
            finish(End::timeout);
            return;
        }
        if (deadline_ && deadline_ <= report_.ticks)
        {
            deadline_ = 0;
            ++report_.timers;
            timer_pending_ = true;
        }
        deliver();
    }

    void interrupt(u64 binding)
    {
        if (!live_ || generation_ != binding)
        {
            return;
        }
        if (irq_sequence_ || !device_.interrupt(s_.queue, s_.dma))
        {
            finish(End::device);
            return;
        }
        board_.permissions(pages_, true, true);
        ++report_.interrupts;
        irq_tick_ = report_.ticks;
        irq_pending_ = true;
        deliver();
    }

    void fault()
    {
        if (live_)
        {
            finish(End::fault);
        }
    }

private:
    [[nodiscard]] u64 token(u32 index) const
    {
        return (generation_ << 32) | index;
    }

    void deliver()
    {
        // Retain a masked IRQ or elapsed timer across event-ring pressure.
        while (irq_pending_ || timer_pending_)
        {
            const bool irq = irq_pending_;
            ll_message event{};
            event.size = sizeof(event);
            event.operation = irq ? LL_IRQ : LL_TIMER;
            event.generation = generation_;
            event.sequence = next_event_;
            event.handle = irq ? token(1) : token(2);
            event.value = report_.ticks;
            const int result = ll_put(&s_.wire.events, &event);
            if (result < 0)
            {
                finish(End::protocol);
                return;
            }
            if (!result)
            {
                break;
            }
            if (irq)
            {
                irq_sequence_ = next_event_;
                irq_pending_ = false;
            }
            else
            {
                timer_pending_ = false;
            }
            ++next_event_;
        }
        if (waiting_ && s_.wire.events.head != s_.wire.events.tail)
        {
            waiting_ = false;
            last_progress_ = report_.ticks;
        }
    }

    bool dispatch(ll_message& r)
    {
        const bool device = r.handle == header_.device;
        const bool plain = !r.offset && !r.length && !r.value;
        switch (r.operation)
        {
            case LL_HELLO:
                ready_ = device && plain && ll_compatible(&s_.wire.header);
                return ready_;
            case LL_ALLOC:
                if (!device || r.offset || r.value || !r.length)
                {
                    return false;
                }
                if (r.length <= LL_PAGE)
                {
                    for (u32 i = 0; i < LL_ARENA_PAGES; ++i)
                    {
                        if (!(pages_ & (1u << i)))
                        {
                            pages_ |= 1u << i;
                            ++report_.pages;
                            handles_[i] = token(16 + report_.calls);
                            r.handle = handles_[i];
                            r.offset = i * LL_PAGE;
                            return true;
                        }
                    }
                }
                r.status = LL_NO_MEMORY;
                return true;
            case LL_FREE:
                for (u32 i = 0; i < LL_ARENA_PAGES; ++i)
                {
                    if ((pages_ & (1u << i)) && r.handle == handles_[i] && r.offset == i * LL_PAGE && !r.value
                        && !r.length)
                    {
                        __builtin_memset(s_.arena[i], 0, LL_PAGE);
                        pages_ &= ~(1u << i);
                        --report_.pages;
                        return true;
                    }
                }
                return false;
            case LL_DMA:
                if (!device || pinned_ || r.offset || r.value || r.length != LL_PAGE)
                {
                    return false;
                }
                pinned_ = true;
                r.handle = token(3);
                r.value = arch::physical_address(&s_.dma);
                return true;
            case LL_PCI_READ:
            case LL_MMIO_READ:
            case LL_MMIO_WRITE:
                return device && device_.access(r);
            case LL_BIND_QUEUE:
                return pinned_ && r.handle == token(3) && plain && device_.bind(s_.queue);
            case LL_NOTIFY:
                if (!pinned_ || r.handle != token(3) || !plain
                    || !device_.notify(s_.queue, s_.dma, arch::physical_address(&s_.dma)))
                {
                    return false;
                }
                report_.submitted = true;
                submitted_ = report_.ticks;
                return true;
            case LL_ARM:
                if (!device || r.offset || r.length || !r.value || r.value > 50 || deadline_ || timer_pending_)
                {
                    return false;
                }
                deadline_ = report_.ticks + static_cast<u32>(r.value);
                r.handle = token(2);
                return true;
            case LL_WAIT:
                if (!device || !plain)
                {
                    return false;
                }
                waiting_ = true;
                deliver();
                return !waiting_ || deadline_ || device_.busy();
            case LL_IRQ_ACK:
                if (!device || !r.value || r.value != irq_sequence_ || r.offset || r.length || !device_.acknowledge())
                {
                    return false;
                }
                irq_sequence_ = 0;
                return true;
            case LL_STOP:
                if (!device || !plain || device_.busy() || irq_sequence_ || irq_pending_ || pages_ || deadline_
                    || timer_pending_ || s_.wire.events.head != s_.wire.events.tail)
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

    void finish(End reason)
    {
        live_ = false;
        waiting_ = false;
        deadline_ = 0;
        const Fence result = device_.fence();
        const bool revoked = board_.retire();
        if (!revoked || result != Fence::drained)
        {
            owner_.blocked = true;
            report_.end = revoked && result == Fence::confined ? End::quarantined : End::unsafe;
            return;
        }
        __builtin_memset(static_cast<void*>(&s_), 0, sizeof(s_));
        report_.charged = report_.pages = 0;
        owner_.occupied = false;
        report_.end = reason;
    }

    Supervisor& owner_;
    Storage& s_;
    Board& board_;
    BlockLease<Board> device_;
    ll_header header_{};
    Report report_{};
    u64 generation_{}, handles_[LL_ARENA_PAGES]{}, irq_sequence_{}, next_event_{1};
    u32 pages_{}, deadline_{}, last_progress_{}, submitted_{}, irq_tick_{};
    bool ready_{}, live_{}, waiting_{}, pinned_{}, irq_pending_{}, timer_pending_{};
};
} // namespace ok::domain
