#pragma once

#include "ok/arch/execution.hpp"

#include <utility>

namespace ok::arch::execution
{
// Private to one backend invocation. Non-syscall traps spill in assembly,
// before any interrupt handler. Refused re-entry must spill too.
Result<Trap> enter_batched(AddressSpace&, UserFrame&, const KernelEntryStackView&, u32* resident);
extern "C" void ok_spill_user_fp(UserFrame*);

#if defined(OK_ARCH_TARGET_X86_64) && defined(OK_KERNEL_FREESTANDING)
// The pinned CPU owns last_trap until the next entry. Materialize just the terminal result.
const Trap* enter_pinned(AddressSpace&, UserFrame&, uptr top, u32* resident, Status& failure);

// Fixed-size, non-recovering transfers on a pinned syscall return.
bool read_mask_word(const AddressSpace&, uptr, void*);
bool write_mask_word(const AddressSpace&, uptr, const void*);
bool write_clock_pair(const AddressSpace&, uptr, const void*);
#endif

#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_WORD_PAIR_MODEL))
// The two words must share a page. The destination expires with the caller's kernel window.
std::byte* read_word_pair(const AddressSpace&, uptr input, uptr output, void* word);

constexpr bool same_word_page(uptr input, uptr output)
{
    return input / page_size == output / page_size && input % page_size <= page_size - sizeof(u64)
           && output % page_size <= page_size - sizeof(u64);
}
#endif

#if defined(OK_ARCH_TARGET_X86_64) && (defined(OK_KERNEL_FREESTANDING) || defined(OK_POLL_OUTPUT_MODEL))
bool write_poll_results(const AddressSpace&, uptr, std::span<const u16>);

// The caller holds one window. Only the final two bytes of each record belong to us.
inline bool store_poll_results(uptr address, std::span<const u16> events, auto resolve)
{
    constexpr usize stride = 8;
    if (events.empty() || events.size() > (page_size - address % page_size) / stride)
    {
        return false;
    }
    auto* bytes = resolve(address, events.size() * stride);
    if (!bytes)
    {
        return false;
    }
    for (const auto& value : events)
    {
        __builtin_memcpy(bytes + stride - sizeof(value), &value, sizeof(value));
        bytes += stride;
    }
    return true;
}
#endif

class EntryFp final : private NonCopyable
{
public:
    explicit EntryFp(UserFrame& frame)
        : frame_(frame)
    {
    }

#if defined(OK_ARCH_TARGET_X86_64) && defined(OK_KERNEL_FREESTANDING)
    struct Outcome
    {
        const Trap* trap;
        const Status* error;

        explicit operator bool() const
        {
            return trap;
        }

        const Trap& value() const
        {
            return *trap;
        }

        operator Result<Trap>() const
        {
            return trap ? Result<Trap>{*trap} : Result<Trap>{*error};
        }
    };

    Outcome enter(AddressSpace& space, const KernelEntryStackView& view)
    {
        if (first_)
        {
            top_ = view.entry_top();
            if (!top_)
            {
                failure_ = Status::invalid_argument("native entry requires a live owned kernel stack");
                return refused();
            }
        }
        // Only can_repeat can continue this invocation with the same live view.
        return {
            enter_pinned(space, frame_, top_, std::exchange(first_, false) ? nullptr : &resident_, failure_),
            &failure_
        };
    }

    Outcome invalid_capture()
    {
        failure_ = Status::fault("native trap left its kernel stack");
        return refused();
    }

    Outcome refused() const
    {
        return {nullptr, &failure_};
    }
#else
    static Result<Trap> refused()
    {
        return Status::denied("nested user entry");
    }

    Result<Trap> enter(AddressSpace& space, const KernelEntryStackView& view)
    {
        // First admission may take serving gates. Only the repeats run
        // entirely in general-register code on the pinned CPU.
        return enter_batched(space, frame_, view, std::exchange(first_, false) ? nullptr : &resident_);
    }
#endif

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
#if defined(OK_ARCH_TARGET_X86_64) && defined(OK_KERNEL_FREESTANDING)
    Status failure_{Status::denied("nested user entry")};
    uptr top_{};
#endif
    u32 resident_{};
    bool first_{true};
};
} // namespace ok::arch::execution
