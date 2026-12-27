#pragma once

#include "ok/arch/pci_config.hpp"
#include "ok/smp/lock.hpp"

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
        return Ports::read(address(function, offset));
    }

    void write(PciFunction function, u16 offset, u32 value)
    {
        if (valid(function, offset))
        {
            const smp::RankedSpinGuard guard(lock_);
            Ports::write(address(function, offset), value);
        }
    }

    void update(PciFunction function, u16 offset, u32 clear, u32 set)
    {
        if (!valid(function, offset))
        {
            return;
        }
        const smp::RankedSpinGuard guard(lock_);
        const u32 prior = Ports::read(address(function, offset)) & (offset == 4 ? 0xffffu : ~u32{0});
        Ports::write(address(function, offset), (prior & ~clear) | set);
    }

private:
    [[nodiscard]] static constexpr bool valid(PciFunction function, u16 offset)
    {
        return function.slot < 32 && function.function < 8 && offset < 256 && offset % 4 == 0;
    }

    [[nodiscard]] static constexpr u32 address(PciFunction function, u16 offset)
    {
        return 0x80000000u | (u32{function.slot} << 11) | (u32{function.function} << 8) | offset;
    }

    smp::RankedSpinLock<smp::LockRank::pci_config> lock_{};
};
} // namespace ok::arch::detail
