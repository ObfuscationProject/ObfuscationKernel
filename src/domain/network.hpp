#pragma once

#include "ok/net/native_udp_executor.hpp"
#include "service.hpp"

namespace ok::domain
{
// The heap comes in runs, each contiguous for a device. Neighbours may be apart.
inline constexpr usize heap_run_pages = 16, heap_run = heap_run_pages * LL_PAGE;
inline constexpr usize heap_runs = LL_HEAP_PAGES / heap_run_pages;
static_assert(LL_HEAP_PAGES % heap_run_pages == 0);

// What the kernel and the driver share. The driver's own memory is only named here.
struct alignas(LL_PAGE) NetStorage
{
    alignas(LL_PAGE) ll_exchange wire{};
    alignas(LL_PAGE) ll_net net{};
    alignas(LL_PAGE) Queue queues[2]{};
    alignas(LL_PAGE) u8 buffers[2 * LL_NET_COUNT][LL_PAGE]{};
    u8 stack[LL_STACK_TOP - LL_STACK_BASE]{};
    // Never mapped for the driver.
    alignas(LL_PAGE) Program program{};
    std::array<u8*, heap_runs> heap{};

    static constexpr usize shared_pages = 31;
    static constexpr usize pages = shared_pages + Program::pages + LL_HEAP_PAGES;

    // Everything a generation wrote. The memory itself stays for the next one.
    void clear()
    {
        __builtin_memset(static_cast<void*>(this), 0, offsetof(NetStorage, program));
        __builtin_memset(program.file, 0, Program::capacity);
        program = {.file = program.file};
        for (u8* run : heap)
        {
            __builtin_memset(run, 0, heap_run);
        }
    }
};

static_assert(sizeof(NetStorage) == NetStorage::shared_pages * LL_PAGE && LL_NET_COUNT == LL_QUEUE_SIZE);
static_assert(LL_NET_BASE + sizeof(ll_net) <= LL_NET_DMA && LL_NET_BASE >= LL_STACK_TOP);
static_assert(LL_NET_DMA + 2 * LL_NET_COUNT * LL_PAGE <= LL_IMAGE_BASE);
static_assert(LL_IMAGE_BASE + LL_IMAGE_PAGES * LL_PAGE <= LL_HEAP_BASE);
// One private page table holds everything.
static_assert(LL_HEAP_BASE + LL_HEAP_PAGES * LL_PAGE <= LL_CODE_BASE + 512 * LL_PAGE);

// Calls map(address, backing, size, access) for each part of the domain that is always mapped.
enum class Access : u8
{
    code,
    constant,
    data
};

template <class Map>
bool map_domain(const NetStorage& s, Map&& map)
{
    const auto& p = s.program;
    const auto part = [&](usize from, usize to, Access access)
    { return map(LL_IMAGE_BASE + from, p.image() + from, to - from, access); };
    return part(0, p.text, Access::code) && part(p.text, p.rodata, Access::constant)
           && part(p.rodata, p.data, Access::data) && map(LL_SHARED_BASE, &s.wire, sizeof(s.wire), Access::data)
           && map(LL_STACK_BASE, s.stack, sizeof(s.stack), Access::data)
           && map(LL_NET_BASE, &s.net, sizeof(s.net), Access::data) && [&]
    {
        for (usize i = 0; i < s.heap.size(); ++i)
        {
            if (!map(LL_HEAP_BASE + i * heap_run, s.heap[i], heap_run, Access::data))
            {
                return false;
            }
        }
        return true;
    }();
}

// The network gate covers both the bounded copy calls and the scheduler slice.
// Credit returns on hardware completion, never on consumption of the TX copy.
class Port final
{
public:
    bool attach(ll_net& net, u64 generation, u64 config)
    {
        net::wire::Mac address{};
        for (usize i = 0; i < address.size(); ++i)
        {
            address[i] = static_cast<u8>(config >> (8 * i));
        }
        if (!generation || net_ || (configured_ && address != mac_) || address == net::wire::Mac{} || (address[0] & 1))
        {
            return false;
        }
        configured_ = true;
        mac_ = address;
        generation_ = generation;
        net_ = &net;
        return refresh(config);
    }

    bool refresh(u64 config)
    {
        auto& link = net_->link;
        if (link.generation != generation_ || link.reserved || link.up != ((config >> 48) & 1)
            || __builtin_memcmp(link.mac, mac_.data(), mac_.size()))
        {
            return false;
        }
        for (usize i = 0; i < mac_.size(); ++i)
        {
            if (mac_[i] != static_cast<u8>(config >> (8 * i)))
            {
                return false;
            }
        }
        up_ = link.up;
        return true;
    }

    // COMMIT can run on another CPU while the gated worker is parked.
    template <class Worker>
    void set_reaper(Worker& worker)
    {
        worker_ = &worker;
        reap_tx_ = [](void* object) { return static_cast<Worker*>(object)->reap_for_shutdown(); };
    }

    Status shutdown_transmit_idle(usize& remaining)
    {
        const bool valid = !worker_ || reap_tx_(worker_);
        remaining = pending();
        if (!valid)
        {
            return Status::io_error("network domain TX completion");
        }
        return remaining ? Status::would_block("network domain owns frames") : Status{};
    }

    void detach()
    {
        cancelled_ += outstanding_ - done_;
        outstanding_ = done_ = 0;
        net_ = nullptr;
        worker_ = nullptr;
        reap_tx_ = nullptr;
        generation_ = 0;
        up_ = corrupt_ = false;
    }

    [[nodiscard]] net::InterfaceConfig config() const
    {
        return {.mac = mac_};
    }

    [[nodiscard]] bool corrupt() const
    {
        return corrupt_;
    }

    [[nodiscard]] usize pending() const
    {
        return outstanding_ - done_;
    }

    [[nodiscard]] u64 cancelled() const
    {
        return cancelled_;
    }

    [[nodiscard]] bool up() const
    {
        return up_ && !corrupt_ && net_ && net_->link.generation == generation_;
    }

    bool complete()
    {
        if (!pending())
        {
            return false;
        }
        ++done_;
        return true;
    }

    Result<net::NativeUdpTransmitState> reap(usize budget)
    {
        const usize count = done_ < budget ? done_ : budget;
        done_ -= count;
        outstanding_ -= count;
        return net::NativeUdpTransmitState{count, up() ? LL_NET_COUNT - outstanding_ : 0};
    }

    Status try_transmit(std::span<const std::byte> frame)
    {
        if (frame.size() < 14 || frame.size() > LL_FRAME_MAX)
        {
            return Status::invalid_argument("domain Ethernet length");
        }
        if (up() && outstanding_ < LL_NET_COUNT)
        {
            const int sent =
                ll_frame_put(&net_->tx, generation_, reinterpret_cast<const u8*>(frame.data()), frame.size());
            if (sent == 1)
            {
                ++outstanding_;
                return {};
            }
            corrupt_ = sent < 0;
        }
        if (net_)
        {
            ++net_->link.stats.tx_busy;
        }
        return Status::would_block("domain transmit back pressure");
    }

    Result<usize> receive(std::span<std::byte> frame)
    {
        ll_frame* item{};
        const int got = up() ? ll_frame_peek(&net_->rx, generation_, &item) : 0;
        if (got != 1)
        {
            corrupt_ |= got < 0;
            return Status::not_found("no domain frame");
        }
        const usize size = item->length;
        if (frame.size() < size)
        {
            return Status::overflow("short Ethernet buffer");
        }
        __builtin_memcpy(frame.data(), item->data, size);
        ll_frame_release(&net_->rx);
        return size;
    }

private:
    ll_net* net_{};
    void* worker_{};
    bool (*reap_tx_)(void*){};
    net::wire::Mac mac_{};
    u64 generation_{}, cancelled_{};
    usize outstanding_{}, done_{};
    bool up_{}, corrupt_{}, configured_{};
};

static_assert(net::NativeUdpTransport<Port>);

enum class Exit
{
    call,
    interrupt,
    timer,
    fault,
    guard
};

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
class Network final
{
    // After this long without an end a new series of attempts begins.
    static constexpr u64 healthy_ns = 60'000'000'000;

public:
    Network(Supervisor& owner, NetStorage& storage, Board& board, Port& port)
        : owner_(owner)
        , s_(storage)
        , board_(board)
        , port_(port)
    {
    }

    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;

    Status start(Bytes file, Bytes manifest, const Policy& policy, u32 target, u32 scenario = 0)
    {
        if (owner_.occupied || owner_.blocked || owner_.attempts >= 4 || id_ || scenario > 2)
        {
            return Status::busy("network domain unavailable");
        }
        if (auto result = admit(s_.program, file, manifest, policy, target); !result)
        {
            end_ = End::refused;
            return result;
        }
        owner_.occupied = true;
        id_ = ++owner_.generation;
        ++owner_.attempts;
        header_ = {
            LL_MAGIC,
            LL_MAJOR,
            LL_NET_MINOR,
            sizeof(ll_exchange),
            target,
            LL_SPLIT_NET,
            LL_SPLIT_NET,
            id_,
            token(1),
            LL_PAGE,
            LL_TICK_NS,
            LL_SLOTS,
            LL_HEAP_PAGES,
            scenario,
            0
        };
        s_.wire.header = header_;
        if (!board_.publish(s_) || !board_.claim(id_))
        {
            finish(End::refused);
            return Status::denied("network domain mapping or device");
        }
        return {};
    }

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

    [[nodiscard]] usize charged() const
    {
        return id_ && owner_.occupied && owner_.generation == id_ ? NetStorage::pages * LL_PAGE : 0;
    }

    [[nodiscard]] bool watchdog_fired() const
    {
        return stalls_ == 2;
    }

    [[nodiscard]] bool guard_fault() const
    {
        return guard_;
    }

    bool reap_for_shutdown()
    {
        return waiting() && poll(1);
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
        stopping_ |= stop;
        // A worker that did not run for a while has completions that nobody has read yet.
        if (!stopping_ && overdue() && (!waiting_ || !poll(1) || overdue()))
        {
            finish(End::timeout);
            return;
        }
        // Four quick failures in a row are final. One failure a day is not.
        if (attached_ && now - attached_at_ >= healthy_ns)
        {
            owner_.attempts = 0;
        }
        if (!waiting_)
        {
            return;
        }
        ll_message event{};
        if (stopping_)
        {
            event.operation = LL_SHUTDOWN;
        }
        else if (irq_)
        {
            event.operation = LL_IRQ;
            irq_ = false;
            ++interrupts_;
            ack_ = events_ + 1;
        }
        else if (now >= deadline_)
        {
            event.operation = LL_TIMER;
            ++timers_;
        }
        else if (s_.net.tx.head != s_.net.tx.tail)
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
        event.sequence = ++events_;
        event.value = now / LL_TICK_NS;
        waiting_ = false;
        deadline_ = 0;
        if (!event.sequence || ll_put(&s_.wire.events, &event) != 1)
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
        if (++slice_ > 64 || (reason == Exit::timer && ++stalls_ >= 2))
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
            || r.size != sizeof(r) || r.status || r.auxiliary || r.flags || r.length || r.reserved
            || (r.operation == LL_HELLO) != (calls_ == 1) || !dispatch(r))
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
        deadline_ = ack_ = 0;
        port_.detach();
        const auto fence = board_.fence();
        if (!board_.retire() || fence == Fence::unsafe)
        {
            owner_.blocked = true;
            end_ = End::unsafe;
            return;
        }
        if (fence != Fence::drained)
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

private:
    u64 token(u32 index) const
    {
        return id_ << 32 | index;
    }

    u64 address(u32 q) const
    {
        return reinterpret_cast<uptr>(&s_.buffers[q * LL_NET_COUNT]);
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
        auto& proposal = s_.net.queue[q];
        const u16 next = __atomic_load_n(&proposal.available, __ATOMIC_ACQUIRE);
        const u16 count = next - queue.available;
        if (!count || count > LL_NET_COUNT || proposal.reserved || (q && count + in_flight() > port_.pending()))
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
        auto& mirror = s_.net.queue[q];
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
                || (q ? item.length || !port_.complete() : item.length < 26 || item.length > sizeof(ll_net_buffer)))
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
        if (q > (queue ? 1u : 0u) || r.handle != token(queue && r.operation != LL_DMA ? 2 + q : 1)
            || (ack_ && r.operation != LL_IRQ_ACK)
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
                if (!ready_ || !r.value || r.value > 50 || deadline_ || now_ > ~u64{0} - r.value * LL_TICK_NS)
                {
                    return false;
                }
                deadline_ = now_ + r.value * LL_TICK_NS;
                return true;
            case LL_WAIT:
                if (!deadline_ || busy_[0] != 255 || s_.net.tx.head != s_.net.tx.tail || in_flight() != port_.pending()
                    || (attached_ ? !port_.refresh(config_) : !port_.attach(s_.net, id_, config_)))
                {
                    return false;
                }
                port_.set_reaper(*this);
                if (!attached_)
                {
                    attached_at_ = now_;
                }
                attached_ = waiting_ = true;
                slice_ = 0;
                return true;
            case LL_STOP:
                if (!stopping_)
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
    NetStorage& s_;
    Board& board_;
    Port& port_;
    ll_header header_{};
    End end_{};
    u64 id_{}, calls_{}, events_{}, features_{}, config_{}, now_{}, deadline_{}, ack_{}, interrupts_{}, timers_{},
        attached_at_{};
    std::array<char, LL_TEXT_MAX> text_{};
    usize text_size_{};
    u64 submitted_[LL_NET_COUNT]{};
    u32 leased_{}, bound_{}, busy_[2]{}, stalls_{}, slice_{};
    u16 consumed_[2]{};
    bool negotiated_{}, ready_{}, attached_{}, waiting_{}, irq_{}, stopping_{}, guard_{};
};
} // namespace ok::domain
