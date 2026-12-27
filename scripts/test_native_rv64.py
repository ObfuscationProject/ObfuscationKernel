#!/usr/bin/env python3
"""Build an isolated RV64 U-mode/Sv39/CLINT two-hart hardware probe without changing xmake."""
from __future__ import annotations
import argparse
from pathlib import Path
import subprocess

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain", type=Path)
    parser.add_argument("--qemu", default="qemu-system-riscv64")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    toolchain = args.toolchain or root / "toolchains/riscv64-elf"
    compiler = toolchain.resolve() / "bin/riscv64-elf-g++"
    output = args.output or root / "build/native-tests/rv64"
    output.mkdir(parents=True, exist_ok=True)
    common = ["-mcmodel=medany", "-msmall-data-limit=0"]
    cxx = ["-std=c++23", "-O2", "-ffreestanding", "-fno-builtin", "-fno-exceptions", "-fno-stack-protector", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-I", str(root / "include"),
           "-DOK_ISOLATED_EXECUTION_PROBE", "-DOK_ARCH_TARGET_RV64", "-DOK_KERNEL_FREESTANDING", "-DOK_NATIVE_PROBE_HOOKS"]
    objects = []
    sources = [("boot", "src/arch/rv64/boot.S"), ("handoff", "src/boot/raw_handoff.cpp"), ("execution", "src/arch/rv64/execution.cpp"), ("ops", "src/arch/rv64/ops.cpp"), ("smp", "src/arch/rv64/smp.cpp"), ("fdt", "src/boot/fdt.cpp"), ("irq", "src/interrupt/platform_irq.cpp"), ("clock", "src/arch/clock.cpp"), ("code", "src/arch/code_publication.cpp"), ("bridge", "src/arch/rv64/execution.S"), ("user", "tests/native/rv64_execution_user.S"), ("test", "tests/native/rv64_execution_test.cpp")]
    for name, source in sources:
        target = output / f"{name}.o"
        subprocess.run([str(compiler), *common, *(cxx if source.endswith(".cpp") else []), "-c", str(root / source), "-o", str(target)], check=True)
        objects.append(str(target))
    elf = output / "probe.elf"
    subprocess.run([str(compiler), *common, "-nostdlib", "-static", "-Wl,--build-id=none", "-Wl,-T," + str(root / "src/arch/rv64/linker.ld"), *objects, "-lgcc", "-o", str(elf)], check=True)
    command = [args.qemu, "-machine", "virt", "-m", "128M", "-smp", "2", "-bios", "none", "-kernel", str(elf), "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot"]
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired as error:
        # A kernel fault halts its hart with a report (OK_RV64_KERNEL_FAULT):
        # keep what the probe printed.
        partial = error.stdout or ""
        partial = partial.decode(errors="replace") if isinstance(partial, bytes) else partial
        (output / "serial.log").write_text(partial)
        print(partial, end="")
        raise RuntimeError("RV64 native hardware probe timed out") from error
    serial = result.stdout + result.stderr
    (output / "serial.log").write_text(serial)
    print(serial, end="")
    if result.returncode != 0 or "RV64_NATIVE_PASS scope=hardware" not in serial or \
            "RV64_NATIVE tlb_asid=" not in serial or \
            "RV64_NATIVE free_poll_serve=pass" not in serial or \
            "RV64_NATIVE copy_retired=pass" not in serial:
        raise RuntimeError(f"RV64 native hardware probe failed: QEMU exit {result.returncode}")
    # The fault-report variant: the same probe with a breakpoint taken in
    # M-mode first. The kernel's fault vector must print its report (cause 3,
    # breakpoint, on hart 0) and halt the hart; QEMU keeps running.
    fault_object = output / "test-fault.o"
    subprocess.run([str(compiler), *common, *cxx, "-DOK_RV64_PROBE_KERNEL_FAULT", "-c",
                    str(root / "tests/native/rv64_execution_test.cpp"), "-o", str(fault_object)], check=True)
    fault_elf = output / "probe-fault.elf"
    subprocess.run([str(compiler), *common, "-nostdlib", "-static", "-Wl,--build-id=none",
                    "-Wl,-T," + str(root / "src/arch/rv64/linker.ld"),
                    *[o for o in objects if not o.endswith("/test.o")], str(fault_object), "-lgcc", "-o", str(fault_elf)],
                   check=True)
    fault_command = [*command[:command.index("-kernel") + 1], str(fault_elf), *command[command.index("-kernel") + 2:]]
    try:
        fault_run = subprocess.run(fault_command, capture_output=True, timeout=8)
        fault_serial = (fault_run.stdout + fault_run.stderr).decode(errors="replace")
    except subprocess.TimeoutExpired as expired:
        fault_serial = ((expired.stdout or b"") + (expired.stderr or b"")).decode(errors="replace")
    (output / "serial-fault.log").write_text(fault_serial)
    print(fault_serial, end="")
    if "OK_RV64_KERNEL_FAULT hart=0x0000000000000000 cause=0x0000000000000003" not in fault_serial or \
            "kernel fault returned" in fault_serial:
        raise RuntimeError("RV64 kernel fault vector did not report the breakpoint")
    print("RV64_NATIVE kernel_fault_report=pass")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
