#pragma once

#include "../driver/pci_internal.hpp"
#include "boot.hpp"
#include "function.hpp"
#include "memory.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/dma.hpp"

namespace ok::domain
{
// Another CPU may be inside the PCI service. Its operations are short.
template <class Operation>
auto settle(Operation operation) -> decltype(operation())
{
    const auto begin = arch::monotonic_nanoseconds();
    for (;;)
    {
        auto result = operation();
        const auto now = arch::monotonic_nanoseconds();
        if (result || !begin || !now || now.value() - begin.value() > 200'000'000)
        {
            return result;
        }
        if constexpr (requires { result.status(); })
        {
            if (result.status().code() != StatusCode::busy)
            {
                return result;
            }
        }
        else if (result.code() != StatusCode::busy)
        {
            return result;
        }
        arch::ArchOperations::spin_pause();
    }
}

// The first function that a package matches and nobody has claimed.
[[nodiscard]] Result<PciDevice> find_function(Bytes manifest, u32 matches);

// One PCI function for a domain, over the kernel's PCI service.
template <class Cpu, class Backing>
class FunctionBoard final : public Cpu
{
public:
    FunctionBoard(Place place, Memory<Backing>& memory, arch::PciFunction address)
        : Cpu(place)
        , place_(place)
        , memory_(memory)
        , address_(address)
        , signals(records[static_cast<usize>(place)])
    {
        signals.place = place;
        signals.pending.store(0, std::memory_order_relaxed);
    }

    FunctionBoard(const FunctionBoard&) = delete;
    FunctionBoard& operator=(const FunctionBoard&) = delete;

    bool claim(u64 generation)
    {
        owner_ = pci::domain_owner(static_cast<u32>(place_), static_cast<u32>(generation));
        held_ = settle([&] { return native_module_pci_claim(owner_, address_); }).ok();
        return held_;
    }

    [[nodiscard]] Result<PciBar> bar(u8 index)
    {
        return settle([&] { return native_module_pci_bar(owner_, address_, index); });
    }

    [[nodiscard]] u32 read(u16 offset) const
    {
        return arch::pci_config_read(address_, offset);
    }

    void write(u16 offset, u32 value)
    {
        arch::managed_pci_write(address_, offset, value);
    }

    [[nodiscard]] Result<u16> capability(u16 id, bool extended)
    {
        auto found = settle([&] { return native_module_pci_capability(address_, id, extended); });
        if (!found && found.status().code() == StatusCode::not_found)
        {
            return u16{0};
        }
        return found;
    }

    bool map(uptr va, u64 address, usize pages, Access access)
    {
        return this->driver().map(va, address, pages, access);
    }

    void unmap(uptr va, usize pages)
    {
        this->driver().unmap(va, pages);
    }

    // Where a graphics driver sees its buffers.
    [[nodiscard]] auto& views()
    {
        return Cpu::views();
    }

    u8* allocate(usize pages, u64 last)
    {
        return memory_.take(pages, last);
    }

    void release(const u8* bytes, usize)
    {
        memory_.give(bytes);
    }

    // Replaces nothing: the session asks for vectors only when there are none.
    Status vectors(PciInterrupt kind, u32 count)
    {
        Status status{};
        while (!count && bound_)
        {
            status = settle([&] { return native_module_pci_free_irq(owner_, address_, static_cast<u16>(bound_ - 1)); });
            if (!status)
            {
                return status;
            }
            --bound_;
        }
        kind_ = kind;
        signals.address = address_;
        signals.line = kind == PciInterrupt::intx;
        while (bound_ < count)
        {
            auto& line = signals.lines[bound_];
            line = {&signals, u32{1} << bound_};
            const auto bound = settle(
                [&]
                { return native_module_pci_irq(owner_, address_, kind, static_cast<u16>(bound_), 0, handle, &line); }
            );
            if (!bound)
            {
                static_cast<void>(vectors(kind, 0));
                return bound.status();
            }
            ++bound_;
        }
        return status;
    }

    Status mask(u32 index, bool masked)
    {
        if (kind_ == PciInterrupt::intx)
        {
            arch::managed_pci_update(address_, 4, 0x400, masked ? 0x400 : 0);
            return {};
        }
        return settle([&] { return native_module_pci_mask(owner_, address_, static_cast<u16>(index), masked); });
    }

    Status master(bool enabled)
    {
        arch::managed_pci_update(address_, 4, 4, enabled ? 4 : 0);
        mastering_ = enabled;
        used_ |= enabled;
        return {};
    }

    Status reset()
    {
        auto status = settle([&] { return native_module_pci_reset(owner_, address_); });
        // The reset has forgotten every address, and it clears the bit in the command register.
        used_ &= !status;
        mastering_ &= !status;
        return status;
    }

    [[nodiscard]] u64 clock() const
    {
        const auto now = arch::monotonic_nanoseconds();
        return now ? now.value() : 0;
    }

    [[nodiscard]] u64 frequency() const
    {
        return arch::clock_frequency();
    }

    [[nodiscard]] u32 take()
    {
        return signals.pending.exchange(0, std::memory_order_acquire);
    }

    // Bus mastering goes first, which also ends message interrupts, whatever fails later.
    // The service then waits for transactions that are still under way.
    Fence fence(bool orderly)
    {
        if (!held_)
        {
            return Fence::drained;
        }
        held_ = false;
        // A driver that stopped in order has told its card to forget its buffers.
        const bool clean = !used_ || (orderly && !mastering_);
        arch::managed_pci_update(address_, 4, 4, 0);
        const bool quiet = vectors(kind_, 0).ok();
        const auto status = quiet ? reset() : Status::busy("vectors remain");
        const bool released = settle([&] { return native_module_pci_release(owner_, address_); }).ok();
        if (!released || (!status && status.code() != StatusCode::unsupported))
        {
            return Fence::confined;
        }
        return status || clean ? Fence::drained : Fence::lingering;
    }

private:
    // What a handler needs. It outlives the worker, because a broken card may keep its vectors.
    struct Signals
    {
        struct Line
        {
            Signals* owner{};
            u32 bit{};
        };

        Place place{};
        arch::PciFunction address{};
        bool line{};
        std::array<Line, LL_PCI_VECTORS_MAX> lines{};
        std::atomic<u32> pending{};
    };

    static inline constinit std::array<Signals, places> records{};

    static void handle(void* opaque, interrupt::IrqLine)
    {
        const auto& line = *static_cast<const typename Signals::Line*>(opaque);
        auto& signals = *line.owner;
        if (signals.line)
        {
            // Another function may share the line. Bit 19 says that this one asserts it.
            if (!(arch::pci_config_read(signals.address, 4) & (1u << 19)))
            {
                return;
            }
            arch::managed_pci_update(signals.address, 4, 0, 0x400);
        }
        signals.pending.fetch_or(line.bit, std::memory_order_release);
        wake(signals.place);
    }

    Place place_;
    Memory<Backing>& memory_;
    arch::PciFunction address_;
    Signals& signals;
    NativeModuleContext owner_{};
    u32 bound_{};
    PciInterrupt kind_{};
    // Bus mastering is on, and it was on since the last reset.
    bool held_{}, mastering_{}, used_{};
};
} // namespace ok::domain
