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
    memory::ChargeAccount bytes{4 * buffer_limit};
};

using Ring = std::span<std::byte>;

class BufferPool final
{
public:
    Result<Ring> acquire(Storage& storage, BufferOwner& owner, usize size)
    {
        if (auto status = owner.bytes.charge(size); !status)
        {
            return status;
        }
        auto allocation = storage.allocate(size, total_);
        if (!allocation)
        {
            owner.bytes.uncharge(size);
            return allocation.status();
        }
        return Ring{static_cast<std::byte*>(allocation.value()), size};
    }

    bool release(Storage& storage, BufferOwner& owner, Ring ring)
    {
        return storage.release(ring.data(), ring.size(), total_) && owner.bytes.uncharge(ring.size());
    }

private:
    memory::ChargeAccount total_{6 * buffer_limit};
};
} // namespace ok::net::tcp
