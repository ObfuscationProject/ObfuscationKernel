#pragma once

#include "ok/arch/smp.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/rcu.hpp"
#include "ok/smp/return_work.hpp"

namespace ok::smp::detail
{
inline bool change_state(CpuRecord& record, CpuState from, CpuState to)
{
    auto expected = static_cast<u8>(from);
    return record.state.compare_exchange_strong(expected, static_cast<u8>(to), std::memory_order_acq_rel);
}

inline u32 request_park(CpuId cpu)
{
    auto& record = cpu_record(cpu);
    record.state.store(static_cast<u8>(CpuState::stopping), std::memory_order_release);
    // The target may consume the kick while still spinning for the kernel lock.
    return_work[cpu].post_before_wake();
    const auto generation = record.user_generation.load(std::memory_order_acquire);
    send_ipi(cpu, ipi_kick | ipi_reschedule);
    return generation;
}

inline void retire_participant(CpuRecord& record)
{
    if (!rcu_depart())
    {
        record.state.store(static_cast<u8>(CpuState::halted), std::memory_order_release);
        __builtin_trap();
    }
}

[[nodiscard]] inline bool claim_secondary(CpuRecord& record, CpuId cpu)
{
    while (record.state.load(std::memory_order_acquire) == static_cast<u8>(CpuState::starting))
    {
        arch::ArchOperations::spin_pause();
    }
    if (!change_state(record, CpuState::admitted, CpuState::joining))
    {
        return false;
    }
    arch::smp::setup_local(cpu);
    return true;
}

[[nodiscard]] inline bool admit_secondary(CpuRecord& record, CpuId cpu, u64 hardware)
{
    if (!claim_secondary(record, cpu))
    {
        return false;
    }
    record.reported_id.store(static_cast<uptr>(hardware), std::memory_order_release);
    if (hardware != record.hardware_id || cpu != current_cpu() || !rcu_join())
    {
        change_state(record, CpuState::joining, CpuState::halted);
        return false;
    }
    if (!change_state(record, CpuState::joining, CpuState::online))
    {
        // The requester timed out during join. Only this CPU may undo it.
        retire_participant(record);
        return false;
    }
    return true;
}

// Once joining, the target might hold the coordinator lock.
inline CpuState finish_start(CpuRecord& record)
{
    if (change_state(record, CpuState::starting, CpuState::offline)
        || change_state(record, CpuState::admitted, CpuState::offline))
    {
        return CpuState::offline;
    }
    change_state(record, CpuState::joining, CpuState::halted);
    return static_cast<CpuState>(record.state.load(std::memory_order_acquire));
}

inline bool finish_admission(CpuId cpu)
{
    auto& record = cpu_record(cpu);
    const auto state = finish_start(record);
    if (state == CpuState::offline)
    {
        arch::smp::abandon(cpu, record.hardware_id);
    }
    return state == CpuState::online;
}

inline Status launch_secondary(CpuId cpu)
{
    auto& record = cpu_record(cpu);
    record.state.store(static_cast<u8>(CpuState::starting), std::memory_order_release);
    // Withhold the hardware release but exercise admission and its real timeout.
#if defined(OK_SMP_MISSING_TEST) && defined(OK_ENABLE_TEST_POINTS)
    const bool withheld = cpu == 1;
#else
    constexpr bool withheld = false;
#endif
    auto status = withheld ? Status{} : arch::smp::start(cpu, record.hardware_id, record.stack_lower, record.stack_top);
    if (status)
    {
        record.state.store(static_cast<u8>(CpuState::admitted), std::memory_order_release);
    }
    else
    {
        finish_admission(cpu);
    }
    return status;
}

} // namespace ok::smp::detail
