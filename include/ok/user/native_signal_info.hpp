#pragma once

#include "ok/sched/pending_signals.hpp"
#include "ok/user/job_control_signals.hpp"
#include "ok/user/native_signal_mask.hpp"

namespace ok::user::native
{

// Linux 128-byte siginfo wire record. Admission and user copy remain the
// caller's transactions; encoding is static, target-endian, and pointer-free.
template <abi::linux_user::Profile Profile>
struct SignalInfoCodec
{
    using Abi = abi::linux_user::Codec<Profile>;
    using Mask = SignalMaskCodec<Profile>;
    static constexpr usize bytes = 128;
    static constexpr u32 maximum_signal = Mask::mips ? 128 : 64;
    static constexpr usize code_offset = Mask::mips ? 4 : 8;
    static constexpr usize pid_offset = Abi::profile.word_bytes == 8 ? 16 : 12;
    static constexpr usize uid_offset = pid_offset + 4, status_offset = pid_offset + 8;
    // Linux _timer: si_tid, si_overrun, then the word-sized si_value.
    static constexpr usize overrun_offset = pid_offset + 4, value_offset = pid_offset + 8;
    static constexpr i32 timer_code = sched::PendingSignalInfo::timer_code(maximum_signal);
    static constexpr u32 alarm_signal = 14;
    static constexpr u32 cpu_limit = job::translate(job::generic, job::linux_numbering<Profile>, 24);
    static constexpr u32 virtual_alarm = job::translate(job::generic, job::linux_numbering<Profile>, 26);
    static constexpr u32 profiling_alarm = job::translate(job::generic, job::linux_numbering<Profile>, 27);
    static constexpr usize utime_offset = Abi::profile.word_bytes == 8 ? 32 : 24;
    static constexpr usize stime_offset = utime_offset + Abi::profile.word_bytes;

    static constexpr usize error_offset = Mask::mips ? 8 : 4;

    static constexpr sched::PendingSignalInfo queued(const std::array<std::byte, bytes>& data, u32 signal)
    {
        const auto read = [&](usize start, usize width = 4)
        {
            u64 value = 0;
            for (usize i = 0; i < width; ++i)
            {
                value =
                    (value << 8) | std::to_integer<u64>(data[start + (Abi::profile.big_endian ? i : width - 1 - i)]);
            }
            return value;
        };
        const auto code = static_cast<i32>(read(code_offset)), error = static_cast<i32>(read(error_offset));
        sched::PendingSignalInfo
            info{signal, -1, static_cast<u32>(read(pid_offset)), static_cast<u32>(read(uid_offset))};
        info.value = read(value_offset, Abi::profile.word_bytes);
        if (code != -1 || error)
        {
            info.code = sched::PendingSignalInfo::supplied;
            info.timer = code;
            info.overrun = error;
        }
        return info;
    }

    // The synchronous delivery path uses the value word for si_addr.
    template <typename Info>
    [[nodiscard]] static constexpr bool fault(const Info& info)
    {
        const auto signal = static_cast<u32>(info.signal);
        const auto code = info.code;
        return !info.sender_pid && !info.sender_uid && !info.child_status && !info.timer && !info.overrun && code > 0
               && ((signal == 4 && code <= 8) || (signal == 5 && code <= 4)
                   || (signal == 8 && (code <= 8 || code == 14)) || (signal == 11 && code <= 2)
                   || (signal == (Mask::mips ? 10u : 7u) && code <= 3));
    }

    template <typename Info>
    [[nodiscard]] static constexpr bool valid(const Info& info)
    {
        const sched::PendingSignalInfo value{
            static_cast<u32>(info.signal),
            info.code,
            info.sender_pid,
            info.sender_uid,
            info.child_status,
            info.timer,
            info.overrun,
            info.value
        };
        return value.valid(maximum_signal) || fault(info);
    }

    // Terminal, hangup and orphan signals the kernel sends as SI_KERNEL, in
    // this profile's numbering.
    [[nodiscard]] static constexpr bool kernel_terminal_signal(u32 signal)
    {
        constexpr const auto& n = job::linux_numbering<Profile>;
        return signal == n.hup || signal == n.interrupt || signal == n.quit || signal == n.tstp || signal == n.ttin
               || signal == n.ttou || signal == n.cont || signal == n.window;
    }

    // Preserve existing frame-specific SI_KERNEL admission. Synchronous wait
    // accepts every valid zero-payload SI_KERNEL record, not just FPE. An
    // ITIMER_REAL expiry is SIGALRM sent as SI_KERNEL (Linux it_real_fn).
    template <bool AllowKernelFpe = false, typename Info>
    [[nodiscard]] static constexpr bool frame_valid(const Info& info)
    {
        return valid(info)
               && (info.code != 128 || (AllowKernelFpe && info.signal == 8) || info.signal == 5
                   || static_cast<u32>(info.signal) == alarm_signal || info.signal == virtual_alarm
                   || info.signal == profiling_alarm || info.signal == cpu_limit
                   || kernel_terminal_signal(static_cast<u32>(info.signal)));
    }

    template <typename Info>
    [[nodiscard]] static constexpr bool encode(const Info& info, std::array<std::byte, bytes>& out)
    {
        if (!valid(info))
        {
            return false;
        }
        std::array<std::byte, bytes> next{};
        auto put = [&](usize at, u32 value)
        {
            for (usize i = 0; i < 4; ++i)
            {
                next[at + i] = static_cast<std::byte>(value >> (8 * (Abi::profile.big_endian ? 3 - i : i)));
            }
        };
        put(0, static_cast<u32>(info.signal));
        const bool supplied = info.code == sched::PendingSignalInfo::supplied;
        put(code_offset, static_cast<u32>(supplied ? info.timer : info.code));
        if (supplied)
        {
            put(error_offset, static_cast<u32>(info.overrun));
        }
        if (fault(info))
        {
            constexpr usize word = Abi::profile.word_bytes;
            for (usize i = 0; i < word; ++i)
            {
                next[pid_offset + i] =
                    static_cast<std::byte>(info.value >> (8 * (Abi::profile.big_endian ? word - 1 - i : i)));
            }
            out = next;
            return true;
        }
        const bool sender_value =
            info.code == -1 || supplied || info.code == sched::PendingSignalInfo::message_code(maximum_signal);
        if (info.code == timer_code || sender_value)
        {
            if (sender_value)
            {
                put(pid_offset, info.sender_pid);
                put(uid_offset, info.sender_uid);
            }
            else
            {
                put(pid_offset, static_cast<u32>(info.timer));
                put(overrun_offset, static_cast<u32>(info.overrun));
            }
            // The sigevent value word round-trips in target byte order.
            constexpr usize word = Abi::profile.word_bytes;
            for (usize i = 0; i < word; ++i)
            {
                next[value_offset + i] =
                    static_cast<std::byte>(info.value >> (8 * (Abi::profile.big_endian ? word - 1 - i : i)));
            }
            out = next;
            return true;
        }
        put(pid_offset, info.sender_pid);
        put(uid_offset, info.sender_uid);
        if (info.code == 1 || info.code == 2 || info.code == 5 || info.code == 6)
        {
            put(status_offset, static_cast<u32>(info.child_status));
        }
        // True user/system CPU accounting is not implemented by this private
        // prerequisite. Clock fields, unused union bytes and errno stay zero.
        out = next;
        return true;
    }

    template <typename Info, usize N>
    [[nodiscard]] static constexpr bool encode_into(const Info& info, std::array<std::byte, N>& out, usize offset)
    {
        if (offset > N || N - offset < bytes)
        {
            return false;
        }
        std::array<std::byte, bytes> next{};
        if (!encode(info, next))
        {
            return false;
        }
        if consteval
        {
            for (usize i = 0; i < bytes; ++i)
            {
                out[offset + i] = next[i];
            }
        }
        else
        {
            __builtin_memcpy(out.data() + offset, next.data(), bytes);
        }
        return true;
    }
};

} // namespace ok::user::native
