#pragma once

#include "ok/smp/bringup.hpp"
#include "ok/smp/rcu.hpp"

namespace ok::smp::detail
{
inline bool change_state(CpuRecord& record, CpuState from, CpuState to)
{
    auto expected = static_cast<u8>(from);
    return record.state.compare_exchange_strong(expected, static_cast<u8>(to), std::memory_order_acq_rel);
}

inline void retire_participant(CpuRecord& record)
{
    if (!rcu_depart())
    {
        record.state.store(static_cast<u8>(CpuState::halted), std::memory_order_release);
        __builtin_trap();
    }
}

[[nodiscard]] inline bool admit_secondary(CpuRecord& record, CpuId cpu, u64 hardware)
{
    if (!change_state(record, CpuState::starting, CpuState::joining))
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

// Only a CPU still in starting can be reset remotely. Once joining, it
// might hold the coordinator lock.
inline CpuState finish_start(CpuRecord& record)
{
    if (change_state(record, CpuState::starting, CpuState::offline))
    {
        return CpuState::offline;
    }
    change_state(record, CpuState::joining, CpuState::halted);
    return static_cast<CpuState>(record.state.load(std::memory_order_acquire));
}
} // namespace ok::smp::detail
