#pragma once

#include "ok/arch/pci_config.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <bit>

namespace ok::arch::detail
{
// The GT-64120 takes a little-endian selector and converts downstream data.
template <typename Pair, std::endian Order = std::endian::native>
struct MaltaPciPorts
{
    static u32 read(u32 address)
    {
        return data(address, Pair::read(selector(address)));
    }

    static void write(u32 address, u32 value)
    {
        Pair::write(selector(address), data(address, value));
    }

private:
    static constexpr u32 selector(u32 address)
    {
        return Order == std::endian::big ? std::byteswap(address) : address;
    }

    static constexpr u32 data(u32 address, u32 value)
    {
        // Its own registers bypass the bridge's downstream conversion.
        constexpr u32 bus_and_slot = 0x00fff800;
        return Order == std::endian::big && !(address & bus_and_slot) ? std::byteswap(value) : value;
    }
};

// `Ports` reads and writes the register a configuration address word names.
// It may need several accesses to do so; the lock makes them one.
template <typename Ports>
class PciConfigPort final
{
public:
    [[nodiscard]] u32 read(PciFunction function, u16 offset)
    {
        if (!valid(function, offset))
        {
            return ~u32{0};
        }
        const smp::RankedSpinGuard guard(lock_);
        return read_locked(function, offset);
    }

    // A legacy bus-zero driver may still own a live device. Do not take
    // its registers away while it is mastering the bus.
    Status reserve(PciFunction f)
    {
        const smp::RankedSpinGuard guard(lock_);
        if (!valid(f, 4) || count_ == owned_.size() || owned(f) || (read_locked(f, 4) & 4))
        {
            return Status::busy("PCI registers in use");
        }
        owned_[count_++] = f;
        return {};
    }

    void release(PciFunction f)
    {
        const smp::RankedSpinGuard guard(lock_);
        for (usize i = 0; i < count_; ++i)
        {
            if (owned_[i] == f)
            {
                owned_[i] = owned_[--count_];
                return;
            }
        }
    }

    void write(PciFunction function, u16 offset, u32 value, bool managed = false)
    {
        if (valid(function, offset))
        {
            const smp::RankedSpinGuard guard(lock_);
            if (managed || !owned(function))
            {
                write_locked(function, offset, value);
            }
        }
    }

    void update(PciFunction function, u16 offset, u32 clear, u32 set, bool managed = false)
    {
        if (!valid(function, offset))
        {
            return;
        }
        const smp::RankedSpinGuard guard(lock_);
        if (!managed && owned(function))
        {
            return;
        }
        const u32 prior = read_locked(function, offset);
        if (prior != ~u32{0})
        {
            const u32 mask = offset == 4 ? 0xffffu : ~u32{0};
            write_locked(function, offset, (prior & mask & ~clear) | set);
        }
    }

private:
    [[nodiscard]] static constexpr bool valid(PciFunction function, u16 offset)
    {
        if (function.slot >= 32 || function.function >= 8 || offset % 4)
        {
            return false;
        }
        if constexpr (requires { Ports::valid(function, offset); })
        {
            return Ports::valid(function, offset);
        }
        return !function.segment && offset < 256;
    }

    [[nodiscard]] static constexpr u32 address(PciFunction function, u16 offset)
    {
        return 0x80000000u | (u32{function.bus} << 16) | (u32{function.slot} << 11) | (u32{function.function} << 8)
               | offset;
    }

    static u32 read_locked(PciFunction function, u16 offset)
    {
        if constexpr (requires { Ports::read(function, offset); })
        {
            return Ports::read(function, offset);
        }
        else
        {
            return Ports::read(address(function, offset));
        }
    }

    static void write_locked(PciFunction function, u16 offset, u32 value)
    {
        if constexpr (requires { Ports::write(function, offset, value); })
        {
            Ports::write(function, offset, value);
        }
        else
        {
            Ports::write(address(function, offset), value);
        }
    }

    bool owned(PciFunction f) const
    {
        for (usize i = 0; i < count_; ++i)
        {
            if (owned_[i] == f)
            {
                return true;
            }
        }
        return false;
    }

    std::array<PciFunction, 256> owned_{};
    usize count_{};
    smp::RankedSpinLock<smp::LockRank::pci_config> lock_{};
};
} // namespace ok::arch::detail
