#pragma once

// The kernel task context switch per profile (GPU plan rows 8 to 11,
// ok/sched/kernel_tasks.hpp), selected at build time: an assembly routine
// that saves the callee-saved registers of the profile's ABI on the current
// stack, stores the stack pointer, loads another and restores from it
// (src/arch/task_switch.cpp).
//
//   profile      saved                                   frame bytes
//   x86_64       rbp rbx r12-r15, return address          56
//   i386         ebp ebx esi edi, return address          20
//   aarch64      x19-x30 (-mgeneral-regs-only: no FP)     96
//   arm32        r3-r11 lr (soft-float)                   40
//   rv64         ra s0-s11, fs0-fs11 (hard-float ABI)     208
//   rv32         ra s0-s11, fs0-fs11 (double ABI)         160
//   loongarch64  ra fp s0-s8, fs0-fs7                     160
//   mips         s0-s7 fp ra gp, $f20-$f30 (even, FR=0)   96
//   mips64       s0-s7 fp ra gp, $f24-$f31                160
//   ppc          r14-r31 lr cr (soft-float, no SPE)       96
//
// A new task's frame returns into a trampoline that calls start(argument).

#include "ok/core/types.hpp"
#include "ok/sched/kernel_tasks.hpp"

namespace ok::arch
{

#if defined(OK_KERNEL_FREESTANDING)
struct KernelTaskSwitch
{
    static void prepare(sched::TaskContext &to, uptr top, void (*start)(void *), void *argument);
    static void switch_to(sched::TaskContext &from, sched::TaskContext &to);
};
static_assert(sched::TaskSwitch<KernelTaskSwitch>);

// Lets kernel code on this CPU use the floating-point registers the switch
// saves (RISC-V mstatus.FS, which M-mode boot leaves off). The other
// hard-float profiles enable their unit at boot.
void enable_task_floating_point() noexcept;
#endif

} // namespace ok::arch
