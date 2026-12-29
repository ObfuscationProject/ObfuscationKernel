#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/core/kernel.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::linux_bootstrap
{
template <abi::linux_user::Profile Profile>
i64 scheduling(
    Kernel& kernel,
    sched::ProcessControlBlock& caller,
    const arch::execution::AddressSpace& space,
    abi::linux_user::Operation op,
    const arch::execution::UserFrame& frame
)
{
    namespace lu = abi::linux_user;
    using O = lu::Operation;
    using Codec = lu::Codec<Profile>;
    using Policy = sched::SharingPolicy;
    // At most four register arguments, including o32.
    const auto call = lu::NativeBridge<Profile>::decode_call(frame, 4);
    if (!call)
    {
        return -14;
    }
    const auto& a = call.value().arguments;
    const auto realtime = [](u32 p) { return p == 1 || p == 2; };
    const auto fair = [](u32 p) { return p == 0 || p == 3 || p == 5; };
    const u32 first = static_cast<u32>(a[0]);
    if (op == O::sched_get_priority_min || op == O::sched_get_priority_max)
    {
        return realtime(first) ? (op == O::sched_get_priority_max ? 99 : 1) : fair(first) || first == 6 ? 0 : -22;
    }
    const bool get_attr = op == O::sched_getattr, set_attr = op == O::sched_setattr;
    const bool set_param = op == O::sched_setparam, set_policy = op == O::sched_setscheduler;
    const bool setting = set_policy || set_param || set_attr;
    const uptr pointer = static_cast<uptr>(a[set_policy ? 2 : 1]);
    const u32 size = static_cast<u32>(a[2]);
    if (static_cast<i32>(first) < 0 || ((setting || get_attr || op == O::sched_getparam) && !pointer)
        || (get_attr && (size < 48 || size > arch::execution::page_size || static_cast<u32>(a[3])))
        || (set_attr && size))
    {
        return -22;
    }

    // sched_param is one int. sched_attr uses fixed-width fields on all ABIs.
    std::array<u8, 56> bytes{};
    auto read = [&](usize offset, usize length = 4)
    {
        u64 value = 0;
        for (usize i = 0; i < length; ++i)
        {
            value = (value << 8) | bytes[offset + (Codec::profile.big_endian ? i : length - 1 - i)];
        }
        return value;
    };
    auto write = [&](usize offset, u64 value, usize length = 4)
    {
        for (usize i = 0; i < length; ++i)
        {
            bytes[offset + (Codec::profile.big_endian ? length - 1 - i : i)] = static_cast<u8>(value >> (8 * i));
        }
    };
    auto copy = [&](usize count) { return uaccess::copy_to_user(space, pointer, bytes.data(), count).ok(); };
    constexpr u32 reset_bit = 0x40000000;
    u32 policy = static_cast<u32>(a[1]) & ~reset_bit;
    bool reset = a[1] & reset_bit;
    i32 nice{};
    u32 priority{};
    if (setting)
    {
        if (!uaccess::copy_from_user(space, bytes.data(), pointer, 4))
        {
            return -14;
        }
        priority = static_cast<u32>(read(0));
        if (set_attr)
        {
            const usize length = priority ? priority : 48;
            if (length < 48 || length > bytes.size())
            {
                write(0, bytes.size());
                return copy(4) ? -7 : -14;
            }
            if (!uaccess::copy_from_user(space, bytes.data(), pointer, length))
            {
                return -14;
            }
            policy = static_cast<u32>(read(4));
            if (read(8, 8) & ~u64{1})
            {
                return -22;
            }
            reset = read(8, 8) & 1;
            nice = static_cast<i32>(read(16));
            nice = nice < -20 ? -20 : nice > 19 ? 19 : nice;
            priority = static_cast<u32>(read(20));
            if (policy == 6)
            {
                const auto runtime = read(24, 8), deadline = read(32, 8), period = read(40, 8);
                return priority || runtime < 1024 || runtime > deadline || (period && period < deadline) ? -22 : -1;
            }
            if (fair(policy) && read(24, 8) && read(24, 8) != sched::fair_granule_ns)
            {
                return -22;
            }
        }
    }
    auto& scheduler = kernel.scheduler();
    auto* target = first ? scheduler.find_thread_by_tid(first) : scheduler.current_thread();
    if (!target)
    {
        return -3;
    }
    const auto tid = target->tid;
    auto pin = scheduler.pin(target->owner);
    if (!pin)
    {
        return -3;
    }
    {
        const sched::TaskGuard hold{*pin.slot()};
        if (pin->departed() || target->slot_state != sched::ThreadSlotState::live || target->tid != tid)
        {
            return -3;
        }
        if (!setting || set_param)
        {
            policy = static_cast<u32>(target->sharing);
            reset = target->reset_on_fork;
        }
        if (setting)
        {
            if (realtime(policy))
            {
                // No real-time class or bandwidth reservation exists.
                return priority >= 1 && priority <= 99 ? -1 : -22;
            }
            if (!fair(policy) || priority)
            {
                return -22;
            }
            const u32 uid = caller.credentials().euid;
            if (uid
                && ((uid != pin->credentials().uid && uid != pin->credentials().euid)
                    || (target->reset_on_fork && !reset) || (set_attr && nice < target->nice)
                    || (target->sharing == Policy::idle && policy != static_cast<u32>(Policy::idle))))
            {
                return -1;
            }
            target->sharing = static_cast<Policy>(policy);
            target->reset_on_fork = reset;
            if (set_attr)
            {
                target->nice = static_cast<i8>(nice);
            }
            return 0;
        }
        nice = target->nice;
    }
    if (op == O::sched_getscheduler)
    {
        return policy | (reset ? reset_bit : 0);
    }
    if (op == O::sched_getparam)
    {
        return copy(4) ? 0 : -14;
    }
    if (get_attr)
    {
        const usize count = size < bytes.size() ? size : bytes.size();
        write(0, count);
        write(4, policy);
        write(8, reset, 8);
        write(16, static_cast<u32>(nice));
        write(24, sched::fair_granule_ns, 8);
        write(52, 1024);
        return copy(count) ? 0 : -14;
    }
    const auto format =
        op == O::sched_rr_get_interval_time64 ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;
    const usize length = Codec::timespec_size(format);
    if (!Codec::encode_timespec({bytes.data(), length}, format, {0, 10000000}))
    {
        return -75;
    }
    return copy(length) ? 0 : -14;
}
} // namespace ok::user::linux_bootstrap
