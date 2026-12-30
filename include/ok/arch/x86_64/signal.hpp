#pragma once
// x86-64 native signal frames, delivery and return decoding.
#include "ok/arch/execution.hpp"
#include "ok/user/native_signal_delivery.hpp"
#include "ok/user/native_signal_info.hpp"
#include "ok/user/native_signal_mask.hpp"

#include <bit>

namespace ok::user::native
{
// Linux x86_64 RT layout for the current FXSAVE-only native CPU contract.
// Private Debug delivery uses this codec; the production interface is separate.
struct X86SignalFrame
{
    using Frame = arch::execution::UserFrame;
    using MaskCodec = SignalMaskCodec<abi::linux_user::Profile::x86_64>;
    using InfoCodec = SignalInfoCodec<abi::linux_user::Profile::x86_64>;
    static constexpr usize prefix_bytes = 440, restore_bytes = 312, fp_bytes = 512;
    static constexpr usize context_offset = 48, mask_offset = 304, info_offset = 312;
    static_assert(info_offset + InfoCodec::bytes <= prefix_bytes);
    static constexpr u64 user_cs = 0x23, user_ss = 0x1b;
    static constexpr u64 flags_mask = 0x250fd5;
    static constexpr u64 restored_flags_mask = 0x50dd5; // Linux FIX_EFLAGS.
    // Linux register order mapped to this backend's assembly capture order.
    static constexpr std::array<usize, 15> register_slots{7, 6, 5, 4, 3, 2, 1, 0, 9, 10, 8, 13, 11, 14, 12};

    struct Stack
    {
        u64 pointer{};
        u64 size{};
        u32 flags{2};
    };

    // Typed sender/child/timer payload. Other fault variants remain unavailable.
    struct Info
    {
        i32 signal{};
        i32 code{};
        u32 sender_pid{};
        u32 sender_uid{};
        i32 child_status{};
        i32 timer{};
        i32 overrun{};
        u64 value{};
    };

    static constexpr bool valid_info(Info info)
    {
        return InfoCodec::template frame_valid<>(info);
    }

    struct Placement
    {
        u64 address{};
        u64 fp_address{};
    };

    struct Image
    {
        std::array<std::byte, prefix_bytes> prefix{};
        std::array<std::byte, fp_bytes> fp{};
    };

    struct Restored
    {
        Frame frame{};
        SignalMask mask{};
        Stack stack{};
    };

    template <usize N>
    static constexpr u64 get(const std::array<std::byte, N>& bytes, usize at, usize count)
    {
        u64 value{};
        if (!std::is_constant_evaluated() && std::endian::native == std::endian::little)
        {
            __builtin_memcpy(&value, bytes.data() + at, count);
            return value;
        }
        for (usize i = 0; i < count; ++i)
        {
            value |= static_cast<u64>(bytes[at + i]) << (i * 8);
        }
        return value;
    }

    template <usize N>
    static constexpr void put(std::array<std::byte, N>& bytes, usize at, u64 value, usize count)
    {
        if (!std::is_constant_evaluated() && std::endian::native == std::endian::little)
        {
            __builtin_memcpy(bytes.data() + at, &value, count);
            return;
        }
        for (usize i = 0; i < count; ++i)
        {
            bytes[at + i] = static_cast<std::byte>(value >> (i * 8));
        }
    }

    static constexpr bool range(u64 address, u64 size, u64 begin, u64 end)
    {
        return begin <= address && address < end && size <= end - address;
    }

    static constexpr bool place_below(u64 top, u64 begin, u64 end, Placement& out)
    {
        // Top has already accounted for red-zone/alternate-stack selection.
        if (top <= begin || top > end || top - begin < fp_bytes)
        {
            return false;
        }
        const u64 fp = (top - fp_bytes) & ~u64{63};
        if (fp < begin || fp - begin < prefix_bytes)
        {
            return false;
        }
        const u64 aligned = (fp - prefix_bytes) & ~u64{15};
        if (aligned < 8)
        {
            return false;
        }
        const u64 frame = aligned - 8;
        if (!range(frame, prefix_bytes, begin, end) || !range(fp, fp_bytes, begin, end))
        {
            return false;
        }
        out = {frame, fp};
        return true;
    }

    static constexpr bool place(u64 top, u64 begin, u64 end, Placement& out)
    {
        return top <= end && top >= 128 && place_below(top - 128, begin, end, out);
    }

    static constexpr std::array<std::byte, fp_bytes> reset_fp()
    {
        std::array<std::byte, fp_bytes> fp{};
        put(fp, 0, 0x37f, 2);
        put(fp, 24, 0x1f80, 4);
        return fp;
    }

    static constexpr void scrub_fp(std::array<std::byte, fp_bytes>& fp, u32 mxcsr_mask)
    {
        fp[5] = std::byte{};
        put(fp, 28, mxcsr_mask, 4);
#pragma GCC unroll 8
        for (usize i = 0; i < 8; ++i)
        {
            put(fp, 32 + 16 * i + 10, 0, 4);
            put(fp, 32 + 16 * i + 14, 0, 2);
        }
        // FXSAVE leaves these bytes untouched. Never export stale storage.
        for (usize i = 416; i < fp.size(); ++i)
        {
            fp[i] = std::byte{};
        }
    }

    static Image encode(
        const Frame& frame,
        SignalMask mask,
        Stack stack,
        Info info,
        Placement placement,
        u64 restorer,
        u32 mxcsr_mask
    )
    {
        Image image;
        return encode_into(image, frame, mask, stack, info, placement, restorer, mxcsr_mask) ? image : Image{};
    }

    // Build directly in a fresh, zeroed image. Padding goes to user space.
    static bool encode_into(
        Image& image,
        const Frame& frame,
        SignalMask mask,
        Stack stack,
        Info info,
        Placement placement,
        u64 restorer,
        u32 mxcsr_mask
    )
    {
        if (!valid_info(info))
        {
            return false;
        }
        put(image.prefix, 0, restorer, 8);
        put(image.prefix, 8, 6, 8); // UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS; no XSAVE.
        put(image.prefix, 24, stack.pointer, 8);
        put(image.prefix, 32, stack.flags, 4);
        put(image.prefix, 40, stack.size, 8);
#pragma GCC unroll 15
        for (usize i = 0; i < register_slots.size(); ++i)
        {
            put(image.prefix, context_offset + i * 8, frame.registers[register_slots[i]], 8);
        }
        put(image.prefix, context_offset + 120, frame.sp, 8);
        put(image.prefix, context_offset + 128, frame.pc, 8);
        put(image.prefix, context_offset + 136, frame.flags, 8);
        put(image.prefix, context_offset + 144, user_cs, 2);
        put(image.prefix, context_offset + 150, user_ss, 2);
        put(image.prefix, context_offset + 168, mask.words[0], 8);
        put(image.prefix, context_offset + 184, placement.fp_address, 8);
        put(image.prefix, mask_offset, mask.words[0], 8);
        if (!InfoCodec::encode_into(info, image.prefix, info_offset))
        {
            return false;
        }
        image.fp = std::bit_cast<decltype(image.fp)>(frame.fp_state);
        scrub_fp(image.fp, mxcsr_mask ? mxcsr_mask : 0xffbf);
        return true;
    }

    // Caller supplies checked copies and a trusted CPU MXCSR mask. Decode into
    // staging only; any failure must become a user fault, never ordinary EFAULT
    // returned into a restorer, and must not partially replace live registers.
    struct DisabledStack
    {
        constexpr bool operator()(Stack raw, Stack& normalized) const noexcept
        {
            if (raw.flags != 2)
            {
                return false;
            }
            normalized = {};
            return true;
        }
    };

    template <typename Read, typename StackPolicy = DisabledStack>
    static bool decode(
        u64 syscall_sp,
        const Frame& current,
        u64 begin,
        u64 end,
        u32 mxcsr_mask,
        Read&& read,
        Restored& out,
        const StackPolicy& policy = {}
    )
    {
        return decode_checked(
            syscall_sp,
            current,
            begin,
            end,
            mxcsr_mask,
            read,
            {out.frame, out.mask, out.stack},
            policy,
            [](u64, u64) { return true; }
        );
    }

    struct RestoreTarget
    {
        Frame& frame;
        SignalMask& mask;
        Stack& stack;
    };

    // A pinned return can target the current registers. Keep both wire
    // images private until the last fallible PC and stack checks succeed.
    template <typename Read, typename StackPolicy, typename Admit>
    static bool decode_checked(
        u64 syscall_sp,
        const Frame& current,
        u64 begin,
        u64 end,
        u32 mxcsr_mask,
        Read&& read,
        RestoreTarget out,
        const StackPolicy& policy,
        Admit admit
    )
    {
        if (syscall_sp < 8 || !range(syscall_sp - 8, prefix_bytes, begin, end))
        {
            return false;
        }
        std::array<std::byte, restore_bytes> bytes;
        if (!read(syscall_sp - 8, std::span<std::byte>{bytes}))
        {
            return false;
        }
        const u64 uc_flags = get(bytes, 8, 8);
        // XSAVE, compatibility selectors and arbitrary segments are unavailable.
        if (uc_flags & ~u64{6})
        {
            return false;
        }
        const u64 cs = get(bytes, context_offset + 144, 2), ss = get(bytes, context_offset + 150, 2);
        if (cs != user_cs || ((uc_flags & 4) && ss != user_ss))
        {
            return false;
        }
        const u64 pc = get(bytes, context_offset + 128, 8), sp = get(bytes, context_offset + 120, 8);
        if (!range(pc, 1, begin, end) || sp <= begin || sp > end)
        {
            return false;
        }
        const Stack stack{get(bytes, 24, 8), get(bytes, 40, 8), static_cast<u32>(get(bytes, 32, 4))};
        Stack normalized;
        if (!policy(stack, normalized))
        {
            return false;
        }
        const u64 fp_address = get(bytes, context_offset + 184, 8);
        std::array<std::byte, fp_bytes> fp;
        if (fp_address)
        {
            if (!range(fp_address, fp_bytes, begin, end) || !read(fp_address, std::span<std::byte>{fp}))
            {
                return false;
            }
            if (get(fp, 464, 4) != 0)
            {
                return false; // No extended xstate records.
            }
            const u32 permitted = mxcsr_mask ? mxcsr_mask : 0xffbf;
            if (get(fp, 24, 4) & ~u64{permitted})
            {
                return false;
            }
            scrub_fp(fp, permitted);
        }
        else
        {
            fp = reset_fp();
        }
        if (!admit(pc, sp))
        {
            return false;
        }
        // No fallible work remains. Preserve the non-mcontext slots and TLS.
        if (&out.frame != &current)
        {
#ifdef OK_SIGNAL_REGISTER_COPY
            OK_SIGNAL_REGISTER_COPY();
#endif
            out.frame.registers = current.registers;
            out.frame.fs_base = current.fs_base;
            out.frame.gs_base = current.gs_base;
        }
#pragma GCC unroll 15
        for (usize i = 0; i < register_slots.size(); ++i)
        {
            out.frame.registers[register_slots[i]] = get(bytes, context_offset + i * 8, 8);
        }
        out.frame.pc = pc;
        out.frame.sp = sp;
        out.frame.flags =
            (((current.flags & ~restored_flags_mask) | (get(bytes, context_offset + 136, 8) & restored_flags_mask))
             & flags_mask)
            | 0x202;
        out.frame.fp_state = std::bit_cast<decltype(out.frame.fp_state)>(fp);
        out.mask = MaskCodec::sanitize({{get(bytes, mask_offset, 8), 0}});
        out.stack = normalized;
        return true;
    }
};

struct X86SignalFramePolicy
{
    using Frame = X86SignalFrame;

    [[nodiscard]] static constexpr bool supported(const sched::SignalAction& action)
    {
        return action.handler <= 1 || (action.flags & 0x04000000);
    }

    template <typename Write>
    static bool prepare(
        const Frame::Frame& frame,
        sched::SignalMask blocked,
        sched::PendingSignalInfo info,
        const sched::SignalAction& action,
        const sched::SignalAltstack& altstack,
        u64 begin,
        u64 end,
        u32 mxcsr_mask,
        Write&& write,
        Frame::Frame& out,
        u64
    )
    {
        Frame::Placement placement;
        const bool nested = altstack.on_stack(frame.sp);
        // Linux selects the destination after unsigned red-zone adjustment.
        // A valid alternate stack can let a handler repair a damaged saved SP.
        u64 top = frame.sp - 128;
        const bool entering = (action.flags & 0x08000000) && altstack.status(top) == 0;
        if (entering)
        {
            if (altstack.base >= end || altstack.size > end - altstack.base)
            {
                return false;
            }
            top = altstack.base + altstack.size;
        }
        if (!Frame::place_below(top, begin, end, placement)
            || ((nested || entering) && !altstack.physically_contains(placement.address)))
        {
            return false;
        }
        const Frame::Info sender{
            static_cast<i32>(info.signal),
            info.code,
            info.sender_pid,
            info.sender_uid,
            info.child_status,
            info.timer,
            info.overrun,
            info.value
        };
        Frame::Image image;
        if (!Frame::encode_into(
                image,
                frame,
                blocked,
                {altstack.base, altstack.size, altstack.flags},
                sender,
                placement,
                action.restorer,
                mxcsr_mask
            ))
        {
            return false;
        }
        if (!write(placement.fp_address, std::span<const std::byte>{image.fp})
            || !write(placement.address, std::span<const std::byte>{image.prefix}))
        {
            return false;
        }
        out.registers = frame.registers;
        out.fs_base = frame.fs_base;
        out.gs_base = frame.gs_base;
        out.pc = action.handler;
        out.sp = placement.address;
        out.registers[9] = info.signal;                             // RDI.
        out.registers[10] = placement.address + Frame::info_offset; // RSI.
        out.registers[11] = placement.address + 8;                  // RDX: ucontext.
        out.registers[14] = 0;                                      // RAX, including the varargs vector count.
        out.flags = (frame.flags & ~u64{0x100 | 0x400 | 0x10000}) | 0x202;
        out.fp_state = std::bit_cast<decltype(out.fp_state)>(Frame::reset_fp());
        return true;
    }
};

using X86SignalDelivery = SignalDelivery<abi::linux_user::Profile::x86_64, X86SignalFramePolicy>;
} // namespace ok::user::native
