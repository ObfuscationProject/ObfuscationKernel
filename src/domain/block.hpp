#pragma once

#include "liblinux/split_block.h"
#include "ok/arch/direct.hpp"
#include "ok/core/types.hpp"

#include <atomic>

namespace ok::domain
{
struct alignas(LL_PAGE) Queue
{
    ll_descriptor descriptors[LL_QUEUE_SIZE];
    u16 flags;
    u16 available;
    u16 heads[LL_QUEUE_SIZE];
    alignas(64) u16 device_flags;
    u16 consumed;
    ll_used used[LL_QUEUE_SIZE];
};

static_assert(sizeof(Queue) == LL_PAGE && offsetof(Queue, flags) == 128 && offsetof(Queue, device_flags) == 192);

enum class Fence
{
    drained,
    // Silent, but it may go on with its old addresses once somebody enables bus mastering again.
    lingering,
    confined,
    unsafe
};

template <typename T>
concept BlockBus = requires(T& bus, u32 reg, u32 value, u8 line) {
    { bus.config(reg) } -> std::same_as<u32>;
    bus.configure(reg, value);
    { bus.reserve(line) } -> std::same_as<bool>;
    { bus.map(u64{}) } -> std::same_as<bool>;
    { bus.firmware_owner() } -> std::same_as<bool>;
    { bus.confined() } -> std::same_as<bool>;
    { bus.read(reg, value) } -> std::same_as<u32>;
    bus.write(reg, value, value);
    bus.mask();
    bus.unmask();
    bus.release();
};

template <BlockBus Bus, u32 Device = LL_PCI_ID>
class BlockLease final
{
public:
    explicit BlockLease(Bus& bus)
        : bus_(bus)
    {
    }

    BlockLease(const BlockLease&) = delete;
    BlockLease& operator=(const BlockLease&) = delete;

    Status claim()
    {
        if (held_ || bus_.config(0) != Device || (bus_.config(0x0c) & 0xff0000u) || !(bus_.config(4) & 0x100000))
        {
            return Status::denied("domain PCI function");
        }
        const u32 route = bus_.config(0x3c);
        const u8 line = static_cast<u8>(route);
        command_ = bus_.config(4) & 0xffff;
        base_ = bus_.config(0x20);
        high_ = bus_.config(0x24);
        const u64 address = (u64{high_} << 32) | (base_ & ~15u);
        if ((route & 0xff00) != 0x100 || line < 9 || line > 11 || ((command_ & 4) && !bus_.firmware_owner())
            || (base_ & 0x3ff7) != 4 || high_ >= 16 || (!high_ && (base_ < 0xc0000000 || base_ >= 0xfec00000))
            || !capabilities() || !bus_.reserve(line))
        {
            return Status::denied("domain PCI lease");
        }
        held_ = true;
        // Boot firmware may have probed this disk. End that tenure before sizing.
        bool mapped = false;
        if ((command_ & 4) && (command_ & 2))
        {
            mapped = bus_.map(address);
            if (!mapped)
            {
                rollback();
                return Status::denied("domain firmware mapping");
            }
            mastering_ = true;
            command_ &= ~4u;
            if (!reset())
            {
                return Status::io_error("domain firmware reset");
            }
            mastering_ = false;
        }
        else if (command_ & 4)
        {
            rollback();
            return Status::denied("domain firmware decode");
        }
        // Size both halves with decoding off. Keep the firmware placement.
        bus_.configure(4, (command_ & ~7u) | 0x400);
        if (bus_.config(4) & 7)
        {
            rollback();
            return Status::io_error("domain PCI decode");
        }
        bus_.configure(0x20, ~0u);
        bus_.configure(0x24, ~0u);
        const bool sized = (bus_.config(0x20) & ~15u) == 0xffffc000 && bus_.config(0x24) == ~0u;
        bus_.configure(0x24, high_);
        bus_.configure(0x20, base_);
        bus_.configure(4, (command_ & ~7u) | 0x402);
        if (!sized || bus_.config(0x20) != base_ || bus_.config(0x24) != high_ || (bus_.config(4) & 0x407) != 0x402
            || (!mapped && !bus_.map(address)))
        {
            rollback();
            return Status::denied("domain BAR");
        }
        // Firmware can leave its driver status behind without mastering. Such a
        // device cannot transfer, so a reset needs no lease of its memory.
        if (bus_.read(20, 1) != 0 && (!bus_.firmware_owner() || !reset()))
        {
            rollback();
            return Status::denied("domain active device");
        }
        return Status::success();
    }

    bool master()
    {
        mastering_ = true;
        bus_.configure(4, (command_ & ~0x407u) | 6);
        return (bus_.config(4) & 0x407) == 6;
    }

    [[nodiscard]] bool access(ll_message& r)
    {
        if (!held_ || r.value > 0xffffffffu)
        {
            return false;
        }
        const u32 reg = r.offset, width = r.length, value = static_cast<u32>(r.value);
        if (r.operation == LL_PCI_READ)
        {
            if (width != 4 || (reg != 0 && reg != 8))
            {
                return false;
            }
            r.value = bus_.config(reg);
            return true;
        }
        if (r.operation == LL_MMIO_READ)
        {
            if (!((reg == 20 && width == 1) || (reg == 4 && width == 4) || (reg == 24 && width == 2)))
            {
                return false;
            }
            r.value = bus_.read(reg, width);
            return true;
        }
        if (r.operation != LL_MMIO_WRITE)
        {
            return false;
        }
        if (reg == 20 && width == 1)
        {
            if (!((status_ == 0 && value == 1) || (status_ == 1 && value == 3)
                  || (status_ == 3 && value == 11 && version_) || (status_ == 11 && value == 15 && bound_)))
            {
                return false;
            }
            status_ = value;
        }
        else if (status_ == 3 && width == 4 && (reg == 0 || reg == 8) && value <= 1)
        {
            if (reg == 8)
            {
                feature_bank_ = value;
            }
        }
        else if (status_ == 3 && width == 4 && reg == 12 && (feature_bank_ ? value == 1 : (value & ~32u) == 0))
        {
            version_ |= feature_bank_ == 1;
        }
        else if (!(status_ == 11 && !bound_ && width == 2 && reg == 22 && !value))
        {
            return false;
        }
        bus_.write(reg, width, value);
        return reg != 20 || bus_.read(20, 1) == value;
    }

    [[nodiscard]] bool bind(Queue& queue)
    {
        const auto base = arch::physical_address(&queue);
        if (!held_ || bound_ || status_ != 11 || bus_.read(20, 1) != 11 || bus_.read(22, 2) != 0
            || bus_.read(24, 2) < LL_QUEUE_SIZE || bus_.read(28, 2) || bus_.read(30, 2) != 0)
        {
            return false;
        }
        bus_.write(24, 2, LL_QUEUE_SIZE);
        for (auto reg : {32u, 40u, 48u})
        {
            const u64 address = base
                                + (reg == 32   ? 0
                                   : reg == 40 ? offsetof(Queue, flags)
                                               : offsetof(Queue, device_flags));
            bus_.write(reg, 4, static_cast<u32>(address));
            bus_.write(reg + 4, 4, static_cast<u32>(address >> 32));
        }
        if (bus_.read(24, 2) != LL_QUEUE_SIZE)
        {
            return false;
        }
        // A pin survives the worker until reset completion.
        if (!master())
        {
            return false;
        }
        bus_.write(28, 2, 1);
        bound_ = bus_.read(28, 2) == 1;
        return bound_;
    }

    [[nodiscard]] bool notify(Queue& queue, ll_block_page& page, u64 address)
    {
        if (!bound_ || status_ != 15 || busy_ || masked_ || page.flags || page.available != completed_ + 1
            || page.heads[completed_ % LL_QUEUE_SIZE] != 0 || page.status != 0xff)
        {
            return false;
        }
        // The device never follows mutable descriptor chains from the image.
        const ll_descriptor expected[] = {
            {address + LL_REQUEST_OFFSET, 16, 1, 1},
            {address + LL_DATA_OFFSET, 512, 3, 2},
            {address + LL_STATUS_OFFSET, 1, 2, 0}
        };
        if (__builtin_memcmp(page.descriptors, expected, sizeof(expected)))
        {
            return false;
        }
        for (auto b : page.request)
        {
            if (b)
            {
                return false;
            }
        }
        __builtin_memcpy(queue.descriptors, expected, sizeof(expected));
        queue.heads[completed_ % LL_QUEUE_SIZE] = 0;
        busy_ = true;
        __atomic_store_n(&queue.available, page.available, __ATOMIC_RELEASE);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        bus_.unmask();
        bus_.write(0x3000, 2, 0);
        return true;
    }

    [[nodiscard]] bool interrupt(Queue& queue, ll_block_page& page)
    {
        if (!held_ || masked_ || !busy_)
        {
            return false;
        }
        bus_.mask();
        masked_ = true;
        if (!(bus_.read(0x1000, 1) & 1) || __atomic_load_n(&queue.consumed, __ATOMIC_ACQUIRE) != completed_ + 1)
        {
            return false;
        }
        const auto index = completed_ % LL_QUEUE_SIZE;
        const auto item = queue.used[index];
        if (item.id != 0 || item.length != 513 || page.status)
        {
            return false;
        }
        page.used[index] = item;
        page.consumed = ++completed_;
        busy_ = false;
        return true;
    }

    [[nodiscard]] bool acknowledge()
    {
        if (!masked_ || busy_ || bus_.read(0x1000, 1))
        {
            return false;
        }
        masked_ = false;
        bus_.unmask();
        return true;
    }

    [[nodiscard]] Fence fence()
    {
        if (!held_)
        {
            return Fence::drained;
        }
        bus_.mask();
        const bool drained = reset();
        bus_.configure(4, (command_ & ~7u) | 0x400);
        if ((mastering_ || Device != LL_PCI_ID) && (!drained || (bus_.config(4) & 4)))
        {
            return bus_.confined() ? Fence::confined : Fence::unsafe;
        }
        rollback();
        return Fence::drained;
    }

    [[nodiscard]] bool busy() const
    {
        return busy_;
    }

    [[nodiscard]] u16 completed() const
    {
        return completed_;
    }

private:
    bool reset()
    {
        bus_.write(20, 1, 0);
        for (u32 i = 0; i < 100000; ++i)
        {
            if (bus_.read(20, 1) == 0)
            {
                return true;
            }
        }
        return false;
    }

    // This profile admits only the QEMU modern BAR4 capability layout.
    bool capabilities()
    {
        u32 cap = bus_.config(0x34) & 255;
        u32 found = 0;
        for (unsigned i = 0; cap && i < 48; ++i)
        {
            if (cap < 0x40 || cap > 0xfc || (cap & 3))
            {
                return false;
            }
            const u32 word = bus_.config(cap), kind = word >> 24;
            if (((word & 255) == 0x11 && (word & 0x80000000)) || ((word & 255) == 5 && (word & 0x10000)))
            {
                return false;
            }
            if ((word & 255) == 9 && kind >= 1 && kind <= (Device == LL_PCI_ID ? 3u : 4u))
            {
                const u32 length = (word >> 16) & 255;
                const u32 offset = kind == 1 ? 0 : kind == 2 ? 0x3000 : kind == 4 ? 0x2000 : 0x1000;
                if (length < (kind == 2 ? 20u : 16u) || cap + length > 256 || (found & (1u << kind))
                    || (bus_.config(cap + 4) & 255) != 4 || bus_.config(cap + 8) != offset
                    || bus_.config(cap + 12)
                           < (kind == 1   ? 56u
                              : kind == 2 ? 4u
                                          : 1u)
                    || bus_.config(cap + 12) > 4096 || (kind == 4 && bus_.config(cap + 12) < 8)
                    || (Device != LL_PCI_ID && kind == 2 && (bus_.config(cap + 16) != 4 || bus_.config(cap + 12) < 8)))
                {
                    return false;
                }
                found |= 1u << kind;
            }
            cap = (word >> 8) & 255;
        }
        return !cap && found == (Device == LL_PCI_ID ? 14u : 30u);
    }

    void rollback()
    {
        // A restarted network generation must explicitly reopen decoding.
        bus_.configure(4, Device == LL_PCI_ID ? command_ : (command_ & ~7u) | 0x400u);
        bus_.release();
        held_ = false;
    }

    Bus& bus_;
    u32 base_{}, high_{}, command_{}, status_{}, feature_bank_{};
    u16 completed_{};
    bool held_{}, version_{}, mastering_{}, bound_{}, busy_{}, masked_{};
};
} // namespace ok::domain
