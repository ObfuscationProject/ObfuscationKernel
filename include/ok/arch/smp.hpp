#pragma once

#include "ok/boot/cpu_topology.hpp"
#include "ok/core/types.hpp"
#include "ok/smp/smp.hpp"

#include <string_view>

// Secondary-CPU operations of the configured architecture. Each profile links
// exactly one implementation (src/arch/<arch>/smp.cpp, or src/arch/smp_stub.cpp
// for profiles that run UP), like the execution backend.
namespace ok::arch::smp
{

// Fills `map` from the firmware's description of this machine's CPUs. A
// machine the profile cannot start secondaries on leaves one CPU and sets
// `up_reason`.
Status discover(boot::CpuTopologyMap& map);
// The method name printed in the OK_SMP line, e.g. "sipi".
[[nodiscard]] std::string_view start_method_name(const boot::CpuTopologyMap& map) noexcept;
// The boot CPU's part of bring-up, after execution::initialize(): enable the
// local interrupt controller interface used for IPIs. A refusal leaves the
// machine with one CPU; its message is the OK_SMP line's reason= token.
Status prepare_boot_cpu(const boot::CpuTopologyMap& map);
// This CPU's identity as the firmware tables name it (APIC id, MPIDR affinity,
// hart id), read from its own registers.
[[nodiscard]] u64 current_hardware_id() noexcept;
// Called by launch_secondary with the record in starting. The target
// reaches ok_smp_secondary_main(cpu) on [stack_lower, stack_top) and
// waits for the requester's decision before local setup.
Status start(ok::smp::CpuId cpu, u64 hardware_id, uptr stack_lower, uptr stack_top);
// On the secondary after it claims admission, before joining RCU.
void setup_local(ok::smp::CpuId cpu) noexcept;
// How the started CPUs' clock counters agree with the boot CPU's, for the
// OK_SMP line's tsc= field (x86_64: sync, adjusted or offset, the worst over
// the online secondaries; start() fails for a CPU it could not verify), or
// empty where every CPU reads one counter or no secondary is online.
[[nodiscard]] std::string_view clock_sync_name() noexcept;
// Raise the IPI line of `cpu`; the reasons are already in its record.
void send_ipi(ok::smp::CpuId cpu, u64 hardware_id) noexcept;
// Secondary idle accepts IPIs and routed lines. CPU 0 services deadlines.
void wait_local() noexcept;

// Hotplug, on profiles that start secondaries (OK_ARCH_SMP_START).
// On the CPU leaving, holding nothing: stop its local timer and turn off its
// interrupt controller interface, so no tick or IPI is taken any more.
void stop_local() noexcept;
// On that CPU once its state reads offline: leave the kernel for good without
// touching its stack again. start() starts it again.
[[noreturn]] void park_self(ok::smp::CpuId cpu) noexcept;
// On the requesting CPU: `cpu` no longer runs (or never ran) and its stack and
// start block may be reused: x86 its cleared release flag, aarch64 PSCI AFFINITY_INFO
// OFF, rv64 its cleared start mailbox entry.
[[nodiscard]] bool parked(ok::smp::CpuId cpu, u64 hardware_id) noexcept;
// On the requesting CPU, on a start error or cancellation before joining, send
// it back to a parked state where the architecture can stop another CPU (x86:
// INIT, after which parked() is true and start() may run again). aarch64 and
// rv64 cannot; a late target parks itself.
void abandon(ok::smp::CpuId cpu, u64 hardware_id) noexcept;
// On the requesting CPU: why the latest start() of `cpu` failed, as a report
// token (x86_64: "tsc-absent", "tsc-silent", "tsc-loose", "tsc-refused" or
// "tsc-uncorrected" for its clock handshake); empty when it did not fail or
// the architecture names no reason.
[[nodiscard]] std::string_view start_failure(ok::smp::CpuId cpu) noexcept;

} // namespace ok::arch::smp
