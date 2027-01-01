#pragma once

#include "ok/arch/execution.hpp"
#include "ok/core/kernel.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/rcu.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
Status activate_pool(Kernel*);
} // namespace runtime_detail
} // namespace ok::user::native

namespace ok::test::smp32
{
namespace hw = arch::execution;
using hw::page_size, hw::user_begin;

// Each secondary runs the same read loop, first until its local timer
// interrupts it and then until CPU 0 replaces the page under the load.
// Only the new backing lets the loop reach the system call instruction.
extern "C" const u8 ok_smp32_loop[];
alignas(page_size) inline u32 old_page[page_size / sizeof(u32)]{};
alignas(page_size) inline u32 new_page[page_size / sizeof(u32)]{};
inline hw::AddressSpace space{};
inline constinit std::atomic<u32> requested{}, preempted{}, returned{}, done{};
inline constinit std::atomic<bool> changed{};

inline bool work(smp::CpuId cpu)
{
    const u32 bit = 1u << cpu;
    if (!(requested.load(std::memory_order_acquire) & bit) || (done.load(std::memory_order_relaxed) & bit))
    {
        return false;
    }
    const auto before = smp::cpu_record(cpu).local_ticks.load(std::memory_order_relaxed);
    bool tick = false;
    for (unsigned attempt = 0; attempt < 256; ++attempt)
    {
        auto frame = hw::initial_frame(user_begin, hw::user_end - 16);
        // Byte 160 is in XMM0, f20 or d20. Keep a different value live on
        // every CPU across each preemption and the final syscall.
        const auto cookie = static_cast<u8>((attempt * 17 + cpu) | 0x80);
        frame.fp_state[160] = cookie;
        smp::begin_user(space.root);
        if (!smp::rcu_enter(smp::RcuMode::user))
        {
            smp::end_user();
            break;
        }
        const auto result = hw::enter(space, frame);
        if (!result)
        {
            smp::rcu_resume();
        }
        smp::end_user();
        if (!result || frame.fp_state[160] != cookie)
        {
            break;
        }
        const auto kind = result.value().kind;
        if (kind == hw::TrapKind::timer && smp::cpu_record(cpu).local_ticks.load(std::memory_order_relaxed) != before)
        {
            tick = true;
            preempted.fetch_or(bit, std::memory_order_release);
        }
        else if (kind == hw::TrapKind::syscall)
        {
            if (tick)
            {
                returned.fetch_or(bit, std::memory_order_release);
            }
            break;
        }
        else if (kind == hw::TrapKind::page_fault)
        {
            // A break-before-make gap may have interrupted the load.
            while (!changed.load(std::memory_order_acquire))
            {
                smp::rcu_checkpoint();
                arch::ArchOperations::spin_pause();
            }
        }
        else if (kind != hw::TrapKind::interrupt)
        {
            break;
        }
    }
    done.fetch_or(bit, std::memory_order_release);
    return true;
}

inline Status run(Kernel& kernel, auto wait, auto emit, auto number)
{
    const auto targets = smp::online_mask() & ~1u;
    if (!targets)
    {
        return {};
    }
    if (auto status = user::native::activate_pool(&kernel); !status)
    {
        return status;
    }
    new_page[0] = 1;
    hw::PageMapping pages[]{
        {user_begin, reinterpret_cast<uptr>(ok_smp32_loop), hw::page_read | hw::page_execute},
        {user_begin + page_size, reinterpret_cast<uptr>(old_page), hw::page_read}
    };
    auto created = hw::create_space(pages);
    if (!created)
    {
        return created.status();
    }
    space = created.value();
    const auto before = smp::cpu_record(0).shootdowns.load(std::memory_order_relaxed);
    requested.store(targets, std::memory_order_release);
    for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
    {
        if (targets & (1u << cpu))
        {
            smp::send_ipi(cpu, smp::ipi_kick);
        }
    }
    const bool ready = wait(
        [&]
        {
            if (preempted.load(std::memory_order_acquire) != targets)
            {
                return false;
            }
            for (smp::CpuId cpu = 1; cpu < smp::max_cpus; ++cpu)
            {
                if ((targets & (1u << cpu))
                    && (smp::cpu_record(cpu).user_generation.load(std::memory_order_acquire) & 1))
                {
                    return true;
                }
            }
            return false;
        }
    );
    pages[1].physical_address = reinterpret_cast<uptr>(new_page);
    auto status = hw::remap(space, pages[1]);
    changed.store(true, std::memory_order_release);
    if (!wait([&] { return done.load(std::memory_order_acquire) == targets; }))
    {
        return Status::fault("secondary user loop timed out");
    }
    const bool drained = smp::cpu_record(0).shootdowns.load(std::memory_order_relaxed) != before;
    const bool read = returned.load(std::memory_order_acquire) == targets;
    emit("OK_SMP_USER scope=hardware cpus=");
    number(smp::cpu_count(targets) + 1);
    emit(ready ? " timer=pass" : " timer=fail");
    emit(drained ? " shootdown=pass" : " shootdown=fail");
    emit(read ? " remap=pass\n" : " remap=fail\n");
    if (auto released = hw::destroy_space(space); !released)
    {
        return released;
    }
    if (auto released = hw::release_idle_tables(); !released)
    {
        return released;
    }
    return status && ready && drained && read ? Status{} : Status::fault("secondary translation test failed");
}
} // namespace ok::test::smp32
