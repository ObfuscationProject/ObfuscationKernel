#pragma once

#include <ok/memory/charges.hpp>

#include <array>
#include <span>

namespace ok::net::tcp
{
// Zero leaves that direction under automatic sizing.
struct BufferSizes
{
    u32 send{}, receive{};
};

inline constexpr usize buffer_limit = 1024 * 1024;
inline constexpr usize buffer_page = 4096;

inline constexpr u32 buffer_size(u32 requested)
{
    if (requested >= buffer_limit)
    {
        return buffer_limit;
    }
    return requested ? (requested + buffer_page - 1) & ~(buffer_page - 1) : buffer_page;
}

// The service gate serializes account lookup, allocation and release.
class Storage final
{
public:
    template <class Allocator>
    Status attach(Allocator& allocator)
    {
        if (context_)
        {
            return Status::busy("TCP storage already bound");
        }
        context_ = &allocator;
        allocate_ = [](void* context, usize size, memory::ChargeAccount& account)
        { return static_cast<Allocator*>(context)->allocate(size, account); };
        release_ = [](void* context, void* ptr, usize size, memory::ChargeAccount& account)
        { return static_cast<Allocator*>(context)->release(ptr, size, account); };
        return {};
    }

    Result<void*> allocate(usize size, memory::ChargeAccount& account)
    {
        if (!context_)
        {
            return Status::no_memory("TCP connection storage unavailable");
        }
        return allocate_(context_, size, account);
    }

    Status release(void* ptr, usize size, memory::ChargeAccount& account)
    {
        return release_(context_, ptr, size, account);
    }

private:
    void* context_{};
    Result<void*> (*allocate_)(void*, usize, memory::ChargeAccount&){};
    Status (*release_)(void*, void*, usize, memory::ChargeAccount&){};
};

struct BufferOwner
{
    u32 uid{};
    bool idle_growth{};
    memory::ChargeAccount bytes{4 * buffer_limit};
    memory::ChargeAccount growth{buffer_limit};
};

using Ring = std::span<std::byte>;

class BufferPool final
{
public:
    // 128 default pairs already use the full UID budget. Reserve the excess
    // separately so automatic sizing cannot displace a default connection.
    struct Charge
    {
        usize base{}, growth{};
    };

    bool full(usize bytes) const
    {
        return bytes > total_.limit() - total_.used();
    }

    static usize growth_room(const memory::ChargeAccount& base, const memory::ChargeAccount& extra)
    {
        const usize free = base.limit() - base.used();
        const usize limit = free < extra.limit() ? free : extra.limit();
        return limit > extra.used() ? limit - extra.used() : 0;
    }

    usize growth_room(const BufferOwner& owner) const
    {
        const auto local = growth_room(owner.bytes, owner.growth), global = growth_room(total_, growth_);
        return local < global ? local : global;
    }

    Result<Ring> acquire(Storage& storage, BufferOwner& owner, usize size, Charge next, Charge old = {0, 0})
    {
        const auto base = excess(next.base, old.base);
        const auto growth = excess(next.growth, old.growth);
        if (growth && growth > growth_room(owner))
        {
            return Status::no_memory("TCP automatic growth budget exhausted");
        }
        if (auto status = reserve(owner.bytes, total_, base); !status)
        {
            return status;
        }
        if (auto status = reserve(owner.growth, growth_, growth); !status)
        {
            uncharge(owner, {base, 0});
            return status;
        }
        auto allocation = storage.allocate(size, physical_);
        if (!allocation)
        {
            uncharge(owner, {base, growth});
            return allocation.status();
        }
        return Ring{static_cast<std::byte*>(allocation.value()), size};
    }

    bool release(Storage& storage, BufferOwner& owner, Ring ring, Charge old, Charge next = {0, 0})
    {
        return storage.release(ring.data(), ring.size(), physical_)
               && uncharge(owner, {excess(old.base, next.base), excess(old.growth, next.growth)});
    }

private:
    static usize excess(usize a, usize b)
    {
        return a > b ? a - b : 0;
    }

    static Status reserve(memory::ChargeAccount& owner, memory::ChargeAccount& table, usize size)
    {
        if (auto status = owner.charge(size); !status)
        {
            return status;
        }
        if (auto status = table.charge(size); !status)
        {
            owner.uncharge(size);
            return status;
        }
        return {};
    }

    bool uncharge(BufferOwner& owner, Charge charge)
    {
        return owner.bytes.uncharge(charge.base) && total_.uncharge(charge.base) && owner.growth.uncharge(charge.growth)
               && growth_.uncharge(charge.growth);
    }

    memory::ChargeAccount total_{6 * buffer_limit}, growth_{2 * buffer_limit};
    // The service gate permits one additional ring during a replacement.
    memory::ChargeAccount physical_{9 * buffer_limit};
};
} // namespace ok::net::tcp
