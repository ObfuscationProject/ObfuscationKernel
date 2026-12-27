#pragma once

#include "ok/core/types.hpp"

#include <bit>

namespace ok::driver::qemu_virt
{

// One firmware configuration item the kernel writes again and again through
// fw_cfg's DMA interface, and the one descriptor it uses. The device owns the
// descriptor until it clears the control word (or leaves only the error bit):
// a write that did not finish in time is remembered, never overwritten, and
// can be asked for later. `Submit` hands the device the descriptor's address.
class FwCfgWrite final
{
public:
    static constexpr usize attempts = 1000000;
    static constexpr u32 error = 1u << 0;
    static constexpr u32 select = 1u << 3;
    static constexpr u32 write = 1u << 4;

    struct Access
    {
        volatile u32 control;
        volatile u32 length;
        volatile u64 address;
    };

    void describe(u16 selector, u64 data, u32 length)
    {
        command_ = (u32{selector} << 16) | select | write;
        data_ = data;
        length_ = length;
    }

    // Writes the item now. Busy when the device keeps a descriptor, io_error
    // when it refused; the item stays owed after either.
    template <typename Submit>
    Status restore(Submit submit)
    {
        owed_ = true;
        return settle(submit);
    }

    // Finishes what an earlier call left: waits for the descriptor and writes
    // an item that is still owed. Success means neither is left.
    template <typename Submit>
    Status settle(Submit submit)
    {
        if (!wait(attempts))
        {
            return Status::busy("fw_cfg still owns the rescue console's transfer");
        }
        if (!owed_)
        {
            return {};
        }
        access_.control = std::byteswap(command_);
        access_.length = std::byteswap(length_);
        access_.address = std::byteswap(data_);
        outstanding_ = true;
        asm volatile("" ::: "memory");
        submit(&access_);
        if (!wait(attempts))
        {
            return Status::busy("fw_cfg still owns the rescue console's transfer");
        }
        if (access_.control)
        {
            return Status::io_error("fw_cfg refused the rescue console's configuration");
        }
        owed_ = false;
        return {};
    }

    // One look at the descriptor; submits nothing.
    Status inspect()
    {
        return wait(1) ? Status{} : Status::busy("fw_cfg still owns the rescue console's transfer");
    }

    // The item is not wanted any more. An unfinished transfer stays recorded.
    void forget()
    {
        owed_ = false;
    }

private:
    bool wait(usize left)
    {
        for (; outstanding_ && left; --left)
        {
            asm volatile("" ::: "memory");
            outstanding_ = (std::byteswap(u32{access_.control}) & ~error) != 0;
        }
        return !outstanding_;
    }

    alignas(16) Access access_{};
    u64 data_{};
    u32 length_{};
    u32 command_{};
    bool outstanding_{};
    bool owed_{};
};

} // namespace ok::driver::qemu_virt
