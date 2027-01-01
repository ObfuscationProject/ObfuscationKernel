#!/usr/bin/env python3
"""Hosted RCU model with real ranked locks and simulated CPUs. No AP startup or hardware trap delivery."""
import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def check_entry(root):
    """Source ordering at the assembly boundaries. No hardware execution."""
    def ordered(source, *steps):
        code = (root / "src/arch" / source).read_text()
        for step in steps:
            _, found, code = code.partition(step)
            if not found:
                raise RuntimeError(f"{source}: missing or out-of-order {step}")

    ordered("x86_common/start.hpp", "void follow_tsc_sync(", "CpuState::starting", "channel.answer.store(",
            "ok::arch::smp::follow_tsc_sync(cpu)", "ok_smp_secondary_main(cpu)")
    ordered("x86_common/start.hpp", "Status start(", "send_icr(hardware_id, delivery_init_assert)",
            "send_icr(hardware_id, delivery_init_deassert)", "delay_ns(10'000'000)",
            "execution::x86::prepare_cpu(", "send_icr(hardware_id, delivery_startup")
    regs = "r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx".split()
    ordered("x86_64/execution.S", "ok_x86_execution_enter:",
            *(f"mov {8*i}(%rax), %{reg}" for i, reg in enumerate(regs)), "mov 112(%rax), %rax",
            "ok_x86_syscall_entry:", "swapgs", "%gs:CPU_USER_RSP", "mov %gs:CPU_STACK_TOP, %rsp",
            "push %rax", "mov %gs:CPU_ACTIVE_FRAME, %rax",
            *(f"mov %{reg}, {8*i}(%rax)" for i, reg in enumerate(regs)),
            "mov (%rsp), %rdx", "mov %rdx, 112(%rax)", "mov %rcx, FRAME_PC", "mov %r11, FRAME_FLAGS",
            "mov %gs:CPU_USER_RSP, %rdx", "mov %rdx, FRAME_SP", "movl $1, (%rdx)", "fxsave64 FRAME_FP",
            "fxrstor64 %gs:CPU_KERNEL_FP", "wrmsr", "mov %rsp, %rdi", "call ok_x86_execution_syscall",
            "jmp .Lresume_kernel")
    ordered("x86_64/execution.cpp", "void ok_x86_execution_syscall(", "rcu_resume()",
            "last_trap = {TrapKind::syscall, 256, 0, 0, capture}")
    ordered("x86_64/execution.S", "ok_x86_trap_common:", "swapgs", "ok_x86_trap_user:",
            "%gs:CPU_ACTIVE_FRAME", "call ok_x86_execution_trap")
    ordered("x86_64/execution.cpp", "void ok_x86_execution_trap(", "rcu_resume()",
            "vector != 256 && !complete_local(vector)", "complete_irq(vector, interrupt::TimerWake::user)")
    ordered("x86_64/execution.cpp", "void ok_x86_execution_kernel_trap(", "if (platform_vector(vector))",
            "rcu_resume()", "complete_irq(vector, interrupt::TimerWake::idle)", "rcu_resume()", "complete_local(vector)")
    ordered("../interrupt/platform_irq.cpp", "bool wait_here(", "while (!self.woken.load(",
            "rcu_enter(smp::RcuMode::idle)", "halt_until_interrupt(idle)", "rcu_resume()", "if (!halted)")
    ordered("../core/kernel_main.cpp", "idle_window.begin()", "kernel_timer_deadline()", "kernel_tasks_pending()",
            "idle_window.valid()", "idle_until_interrupt(target)", "idle_window.end()")
    ordered("../user/runtime/smp.cpp", "enter_unlocked(", "account_user_mode(Entry::begin)", "begin_user(",
            "rcu_enter(smp::RcuMode::user)", "fp.enter(", "hw::enter_owned(", "defined(OK_ARCH_SMP_START)",
            "if (entered && !trap)", "rcu_resume()", "end_user(cpu)",
            "repeat_immediate(", "account_user_mode(trap ? Entry::trapped : Entry::refused, last_trap)")
    ordered("aarch64/execution.S", "ok_arm_user_trap:", "mrs x1, tpidr_el1",
            "ldr x1, [x1, #CPU_ACTIVE_FRAME]", "bl ok_arm_execution_trap")
    ordered("aarch64/execution.cpp", "void ok_arm_execution_trap(", "rcu_resume()", "GicV2::claim()")
    ordered("rv64/execution.S", "ok_rv64_native_trap:", "bnez t0, ok_rv64_native_kernel_fault",
            "ld tp, 112(sp)", "csrw mtvec, t0", "csrw mie, t0", "csrw mstatus, t0", "ret")
    ordered("rv64/execution.cpp", "ok_rv64_enter_native(&frame", "rcu_resume()", "complete_irq(trap, cpu)")
    ordered("i386/execution.S", "ok_i386_trap_common:", "mov %ax, %gs", "fxsave FRAME_FP", "call ok_i386_execution_trap")
    ordered("i386/execution.cpp", "void ok_i386_execution_trap(", "rcu_resume()", "complete_irq(")
    ordered("rv32/execution.S", "csrw satp, t0", "sfence.vma zero, zero", "lw tp, 56(sp)", "ret")
    ordered("rv32/execution.cpp", "ok_rv32_enter_native(&frame", "rcu_resume()", "complete_irq(trap)")
    ordered("arm32/execution.S", "ok_arm32_capture:", "add r12, sp, #56", "ok_arm32_return:", "clrex", "c8, c7, 0", "isb")
    ordered("arm32/execution.cpp", "ok_arm32_enter_native(&frame", "rcu_resume()", "complete_irq(trap)")
    for path in ("arm_common/start.hpp", "riscv_common/start.hpp"):
        ordered(path, "void wait_local()", "wfi", "rcu_resume()", "receive_ipi()")


def check_link(root, out, cxx, flags):
    """Build real kernel objects, then exercise mixed callers on simulated CPUs."""
    common = [*cxx, "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
              "-fno-exceptions", "-ffunction-sections", "-fdata-sections", "-DOK_ARCH_TARGET_X86_64",
              f"-I{root / 'include'}"]
    kernel = ["-DOK_KERNEL_FREESTANDING", "-ffreestanding", "-fno-pie"]
    smp = ["-DOK_ARCH_SMP_START"]
    nm = subprocess.check_output([*cxx, "-print-prog-name=nm"], text=True).strip()

    def build(name, source, *options):
        obj = out / (name + ".o")
        subprocess.run([*common, *kernel, *options, "-c", root / source, "-o", obj], check=True)
        return subprocess.check_output([nm, "-C", obj], text=True)

    core = build("core", "src/core/module_tasks.cpp", *smp)
    exports = build("exports", "src/core/module_exports.cpp", *smp)
    clients = {
        "image": build("image", "src/core/kernel_main.cpp"),
        "boot": build("boot", "tests/host/rcu_client.cpp", "-DOK_TEST_BOOT_CLIENT"),
        "sdk": build("sdk", "tests/host/rcu_client.cpp"),
        "module": build("module", "tests/host/rcu_client.cpp", "-DOK_NATIVE_MODULE_BUILD"),
    }
    for name, symbols in clients.items():
        if any(token in symbols for token in ("RcuPlatform", "rcu_state", "BasicRcu<", "RcuState<")):
            raise RuntimeError(f"{name} instantiated the kernel domain")
        hooks = {"image": ["detail::rcu_enter", "detail::rcu_resume"],
                 "boot": ["detail::rcu_enter", "detail::rcu_resume"],
                 "sdk": ["rcu_guard_enter", "rcu_guard_valid", "rcu_guard_leave"],
                 "module": ["detail::rcu_check", "detail::rcu_checkpoint", "rcu_guard_enter", "rcu_guard_leave"]}
        for hook in hooks[name]:
            symbol = f"ok::smp::{hook}("
            if " U " + symbol not in symbols or " T " + symbol not in core:
                raise RuntimeError(f"{name} must import the kernel's {symbol}")
            if name in ("sdk", "module") and " U " + symbol not in exports:
                raise RuntimeError(f"missing module export for {symbol}")

    # Only the hosted case reaches into private loader records to inject fini tables.
    deps = ["src/core/module_loader.cpp", "src/arch/x86_64/ops.cpp",
            *[f"src/memory/{unit}.cpp" for unit in ("memory", "slab", "module_memory", "kernel_mappings")]]
    subprocess.run([*common, *flags, *smp, "-pthread", "-DOK_LOCK_DEBUG", "-fno-access-control", "-no-pie",
                    root / "tests/host/rcu_link_tests.cpp", *(root / path for path in deps),
                    *(out / (name + ".o") for name in ("boot", "sdk", "module")),
                    # The program is the kernel image here: a site outside it belongs to a module.
                    "-Wl,--defsym=_kernel_start=__executable_start,--defsym=_kernel_file_end=_end",
                    "-Wl,--gc-sections", "-o", out / "link"], check=True)
    subprocess.run([out / "link"], check=True, timeout=30)
    subprocess.run([*common, "-DOK_KERNEL_FREESTANDING", root / "tests/host/rcu_trap_tests.cpp",
                    root / "src/arch/x86_64/execution.S", "-no-pie", "-Wl,--gc-sections", "-o", out / "traps"], check=True)
    subprocess.run([out / "traps"], check=True, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-fno-omit-frame-pointer"] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix="ok-rcu-") as directory:
        check_entry(root)
        check_link(root, Path(directory), shlex.split(args.cxx), flags)
        for name, defines in (("up", []), ("smp", ["-DOK_HOSTED_LOCK_MODEL"]),
                              ("debug", ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG"])):
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-fno-exceptions", "-pthread", *flags, *defines, f"-I{root / 'include'}",
                str(root / "tests/host/rcu_tests.cpp"), str(root / "src/arch/x86_64/ops.cpp"),
                str(root / "src/interrupt/platform_irq.cpp"), str(root / "src/interrupt/interrupt.cpp"),
                "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()
