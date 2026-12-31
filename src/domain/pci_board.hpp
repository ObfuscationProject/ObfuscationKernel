#pragma once

#include "../driver/pci_internal.hpp"
#include "function.hpp"
#include "memory.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/dma.hpp"

namespace ok::domain
{
void wake();

// The first function that a package matches and nobody has claimed.
[[nodiscard]] Result<PciDevice> find_function(Bytes manifest, u32 matches);

// One PCI function for a domain, over the kernel's PCI service.
template <class Cpu>
class FunctionBoard final : public Cpu
{
public:
    FunctionBoard(Memory<PciStorage>& memory, arch::PciFunction address)
        : memory_(memory)
        , address_(address)
    {
    }

    FunctionBoard(const FunctionBoard&) = delete;
    FunctionBoard& operator=(const FunctionBoard&) = delete;

    bool claim(u64 generation)
    {
        owner_ = pci::domain_owner(static_cast<u32>(generation));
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

    [[nodiscard]] u16 capability(u16 id, bool extended)
    {
        const auto found = settle([&] { return native_module_pci_capability(address_, id, extended); });
        return found ? found.value() : u16{0};
    }

    bool map(uptr va, u64 address, usize pages, Access access)
    {
        return Cpu::driver().map(va, address, pages, access);
    }

    void unmap(uptr va, usize pages)
    {
        Cpu::driver().unmap(va, pages);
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
        while (bound_ < count)
        {
            auto& line = lines_[bound_];
            line = {this, u32{1} << bound_};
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
        return {};
    }

    Status reset()
    {
        return settle([&] { return native_module_pci_reset(owner_, address_); });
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
        return pending_.exchange(0, std::memory_order_acquire);
    }

    // Vectors go first, so nothing may wake the worker. The service then turns bus
    // mastering off and waits for transactions that are still under way.
    Fence fence()
    {
        if (!held_)
        {
            return Fence::drained;
        }
        held_ = false;
        const bool quiet = vectors(kind_, 0).ok();
        const auto status = quiet ? reset() : Status::busy("vectors remain");
        const bool stopped = status || status.code() == StatusCode::unsupported;
        const bool released = settle([&] { return native_module_pci_release(owner_, address_); }).ok();
        return stopped && released ? Fence::drained : Fence::confined;
    }

private:
    struct Line
    {
        FunctionBoard* board{};
        u32 bit{};
    };

    static void handle(void* opaque, interrupt::IrqLine)
    {
        const auto& line = *static_cast<Line*>(opaque);
        auto& board = *line.board;
        if (board.kind_ == PciInterrupt::intx)
        {
            // Another function may share the line. Bit 19 says that this one asserts it.
            if (!(arch::pci_config_read(board.address_, 4) & (1u << 19)))
            {
                return;
            }
            arch::managed_pci_update(board.address_, 4, 0, 0x400);
        }
        board.pending_.fetch_or(line.bit, std::memory_order_release);
        wake();
    }

    // Another CPU may be inside the PCI service. Its operations are short.
    template <class Operation>
    static auto settle(Operation operation) -> decltype(operation())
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

    Memory<PciStorage>& memory_;
    arch::PciFunction address_;
    NativeModuleContext owner_{};
    std::array<Line, LL_PCI_VECTORS_MAX> lines_{};
    std::atomic<u32> pending_{};
    u32 bound_{};
    PciInterrupt kind_{};
    bool held_{};
};
} // namespace ok::domain
