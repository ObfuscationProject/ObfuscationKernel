#pragma once

#include "ok/arch/execution.hpp"

#include <utility>

namespace ok::arch::execution
{
// Private to one backend invocation. Non-syscall traps spill in assembly,
// before any interrupt handler. Refused re-entry must spill too.
Result<Trap> enter_batched(AddressSpace&, UserFrame&, const KernelEntryStackView&, u32* resident);
extern "C" void ok_spill_user_fp(UserFrame*);

class EntryFp final : private NonCopyable
{
public:
    explicit EntryFp(UserFrame& frame)
        : frame_(frame)
    {
    }

    Result<Trap> enter(AddressSpace& space, const KernelEntryStackView& view)
    {
        // First admission may take serving gates. Only the repeats run
        // entirely in general-register code on the pinned CPU.
        return enter_batched(space, frame_, view, std::exchange(first_, false) ? nullptr : &resident_);
    }

    void spill()
    {
        if (std::exchange(resident_, 0))
        {
            ok_spill_user_fp(&frame_);
        }
    }

    ~EntryFp()
    {
        spill();
    }

private:
    UserFrame& frame_;
    u32 resident_{};
    bool first_{true};
};
} // namespace ok::arch::execution
