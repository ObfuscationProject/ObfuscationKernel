#pragma once

#include "ethernet.hpp"
#include "ok/arch/direct.hpp"
#include "session.hpp"

namespace ok::domain
{
// The kernel owns both queues of a virtio network device. The driver only proposes descriptors.
struct alignas(LL_PAGE) NetStorage : DomainStorage<ll_net>
{
    alignas(LL_PAGE) Queue queues[2]{};
    alignas(LL_PAGE) u8 buffers[2 * LL_NET_COUNT][LL_PAGE]{};

    static constexpr usize shared_pages = 31, file_pages = 1 + LL_IMAGE_PAGES, heap_pages_limit = LL_HEAP_PAGES;
    static constexpr usize pages = shared_pages + file_pages + LL_HEAP_PAGES;
    static constexpr uptr heap_address = LL_HEAP_BASE;

    void clear()
    {
        DomainStorage<ll_net>::clear();
        __builtin_memset(static_cast<void*>(queues), 0, sizeof(queues));
        __builtin_memset(buffers, 0, sizeof(buffers));
    }
};

static_assert(sizeof(NetStorage) == NetStorage::shared_pages * LL_PAGE && LL_NET_COUNT == LL_QUEUE_SIZE);
static_assert(LL_NET_DMA + 2 * LL_NET_COUNT * LL_PAGE <= LL_IMAGE_BASE);
static_assert(LL_IMAGE_BASE + LL_IMAGE_PAGES * LL_PAGE <= LL_HEAP_BASE && LL_HEAP_PAGES % heap_run_pages == 0);
static_assert(LL_HEAP_BASE + LL_HEAP_PAGES * LL_PAGE <= LL_CODE_BASE + 512 * LL_PAGE);

template <class T>
concept NetBoard = requires(T& p, NetStorage& s, u32 index, u64 id) {
    { p.publish(s) } -> std::same_as<bool>;
    { p.claim(id) } -> std::same_as<bool>;
    { p.features() } -> std::same_as<u64>;
    { p.negotiate(id) } -> std::same_as<bool>;
    { p.bind(index, s.queues[index]) } -> std::same_as<bool>;
    { p.ready() } -> std::same_as<bool>;
    { p.config() } -> std::same_as<u64>;
    p.permissions(index);
    p.kick(index);
    { p.fence() } -> std::same_as<Fence>;
    { p.retire() } -> std::same_as<bool>;
};

template <NetBoard Board>
class Network final : public Session<Network<Board>, Board, NetStorage>
{
    using Base = Session<Network<Board>, Board, NetStorage>;
    friend Base;
    static constexpr u32 slice_limit = 64;
    // Ticks also pass while a loaded host or another domain has the processor.
    static constexpr u32 stall_limit = 10;
    static constexpr u64 stop_grace = 0;
    using Base::arm;
    using Base::board_;
    using Base::calls_;
    using Base::common;
    using Base::header_;
    using Base::id_;
    using Base::now_;
    using Base::owner_;
    using Base::park;
    using Base::s_;
    using Base::token;

public:
    using Base::waiting;

    Network(Supervisor& owner, NetStorage& storage, Board& board, Port& port)
        : Base(owner, storage, board)
        , link_(port, storage.region)
    {
    }

    Status start(Bytes file, Bytes manifest, const Policy& policy, u32 target, u32 scenario = 0)
    {
        if (!this->available() || scenario > 2)
        {
            return Status::busy("network domain unavailable");
        }
        if (auto result = admit(s_.program, file, manifest, policy, target); !result)
        {
            return this->refuse(result);
        }
        return this->begin(LL_NET_MINOR, target, LL_SPLIT_NET, LL_HEAP_PAGES, scenario);
    }

    [[nodiscard]] const Ethernet& link() const
    {
        return link_;
    }

    [[nodiscard]] usize charged() const
    {
        return id_ && owner_.occupied && owner_.generation == id_ ? NetStorage::pages * LL_PAGE : 0;
    }

    bool reap_for_shutdown()
    {
        return waiting() && poll(1);
    }

private:
    // A worker that did not run for a while has completions that nobody has read yet.
    bool stalled()
    {
        return overdue() && (!waiting() || !poll(1) || overdue());
    }

    Fence fence(End)
    {
        return board_.fence();
    }

    [[nodiscard]] bool broken() const
    {
        return link_.broken();
    }

    [[nodiscard]] bool news(ll_message& event) const
    {
        return link_.news(event);
    }

    [[nodiscard]] static constexpr bool takes(u32)
    {
        return false;
    }

    void close()
    {
        link_.close();
    }

    void delivered(ll_message& event)
    {
        ack_ = event.sequence;
    }

    u64 address(u32 q) const
    {
        return arch::physical_address(&s_.buffers[q * LL_NET_COUNT]);
    }

    void permissions()
    {
        const u32 mask = ((leased_ & 1) ? 255u : 0u) | ((leased_ & 2) ? 0xff00u : 0u);
        board_.permissions(mask & ~(busy_[0] | (busy_[1] << LL_NET_COUNT)));
    }

    [[nodiscard]] bool overdue() const
    {
        for (u32 i = 0; i < LL_NET_COUNT; ++i)
        {
            if ((busy_[1] & (1u << i)) && now_ - submitted_[i] >= 50ull * LL_TICK_NS)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] usize in_flight() const
    {
        usize count = 0;
        for (u32 i = 0; i < LL_NET_COUNT; ++i)
        {
            count += (busy_[1] >> i) & 1;
        }
        return count;
    }

    bool submit(u32 q)
    {
        auto& queue = s_.queues[q];
        auto& proposal = s_.region.queue[q];
        const u16 next = __atomic_load_n(&proposal.available, __ATOMIC_ACQUIRE);
        const u16 count = next - queue.available;
        if (!count || count > LL_NET_COUNT || proposal.reserved || (q && count + in_flight() > link_.port().pending()))
        {
            return false;
        }
        for (u16 i = 0; i < count; ++i)
        {
            const u32 slot = (queue.available + i) % LL_NET_COUNT;
            const u32 head = proposal.heads[slot];
            if (head >= LL_NET_COUNT || (busy_[q] & (1u << head)))
            {
                return false;
            }
            const auto desc = proposal.descriptors[head];
            if (desc.address != address(q) + head * LL_PAGE || desc.next || desc.flags != (q ? 0 : 2)
                || desc.length > sizeof(ll_net_buffer) || desc.length < (q ? 26u : sizeof(ll_net_buffer)))
            {
                return false;
            }
            if (q)
            {
                for (u32 j = 0; j < 12; ++j)
                {
                    if (s_.buffers[LL_NET_COUNT + head][j])
                    {
                        return false;
                    }
                }
                submitted_[head] = now_;
            }
            busy_[q] |= 1u << head;
            queue.descriptors[head] = desc;
            queue.heads[slot] = head;
        }
        permissions();
        __atomic_store_n(&queue.available, next, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        board_.kick(q);
        return true;
    }

    bool poll(u32 q)
    {
        const auto& queue = s_.queues[q];
        auto& mirror = s_.region.queue[q];
        const u16 used = __atomic_load_n(&queue.consumed, __ATOMIC_ACQUIRE);
        if (mirror.consumed != consumed_[q] || static_cast<u16>(used - consumed_[q]) > LL_NET_COUNT)
        {
            return false;
        }
        while (consumed_[q] != used)
        {
            const u32 slot = consumed_[q]++ % LL_NET_COUNT;
            const auto item = queue.used[slot];
            if (item.id >= LL_NET_COUNT || !(busy_[q] & (1u << item.id))
                || (q ? item.length || !link_.port().complete()
                      : item.length < 26 || item.length > sizeof(ll_net_buffer)))
            {
                return false;
            }
            busy_[q] &= ~(1u << item.id);
            mirror.used[slot] = item;
        }
        permissions();
        __atomic_store_n(&mirror.consumed, used, __ATOMIC_RELEASE);
        return true;
    }

    bool dispatch(ll_message& r)
    {
        const u32 q = r.offset;
        const bool queue = r.operation == LL_DMA || r.operation == LL_BIND_QUEUE || r.operation == LL_NET_POLL
                           || r.operation == LL_NOTIFY;
        if (r.flags || r.length || q > (queue ? 1u : 0u)
            || r.handle != token(queue && r.operation != LL_DMA ? 2 + q : 1) || (ack_ && r.operation != LL_IRQ_ACK)
            || (r.value && r.operation != LL_NET_NEGOTIATE && r.operation != LL_DMA && r.operation != LL_ARM
                && r.operation != LL_IRQ_ACK))
        {
            return false;
        }
        switch (r.operation)
        {
            case LL_HELLO:
                return ll_net_compatible(&header_, header_.target);
            case LL_NET_FEATURES_READ:
                if (calls_ != 2)
                {
                    return false;
                }
                r.value = features_ = board_.features();
                return true;
            case LL_NET_NEGOTIATE:
                negotiated_ = calls_ == 3 && r.value == LL_NET_FEATURES && (features_ & r.value) == r.value
                              && board_.negotiate(r.value);
                return negotiated_;
            case LL_DMA:
                if (!negotiated_ || (leased_ & (1u << q)) || r.value != LL_NET_COUNT)
                {
                    return false;
                }
                leased_ |= 1u << q;
                r.handle = token(2 + q);
                r.value = address(q);
                permissions();
                return true;
            case LL_BIND_QUEUE:
                if (!(leased_ & (1u << q)) || (bound_ & (1u << q)) || !board_.bind(q, s_.queues[q]))
                {
                    return false;
                }
                bound_ |= 1u << q;
                return true;
            case LL_NET_READY:
                return bound_ == 3 && !ready_ && (ready_ = board_.ready());
            case LL_NET_CONFIG:
                if (!ready_)
                {
                    return false;
                }
                r.value = config_ = board_.config();
                return !(config_ >> 49);
            case LL_NET_POLL:
                return ready_ && poll(q);
            case LL_NOTIFY:
                return ready_ && submit(q);
            case LL_IRQ_ACK:
                if (!ack_ || r.value != ack_)
                {
                    return false;
                }
                ack_ = 0;
                return true;
            case LL_ARM:
                return ready_ && arm(r.value);
            case LL_WAIT:
                if (busy_[0] != 255 || in_flight() != link_.port().pending() || !link_.publish(id_, config_) || !park())
                {
                    return false;
                }
                link_.port().set_reaper(*this);
                return true;
            default:
                return common(r);
        }
    }

    Ethernet link_;
    u64 features_{}, config_{}, ack_{};
    u64 submitted_[LL_NET_COUNT]{};
    u32 leased_{}, bound_{}, busy_[2]{};
    u16 consumed_[2]{};
    bool negotiated_{}, ready_{};
};
} // namespace ok::domain
