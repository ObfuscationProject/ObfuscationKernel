#!/usr/bin/env python3
"""Hosted models of module files (GPU plan K2 rows 12 to 16; docs/modules/module-files.md).

1. tests/host/module_files_tests.cpp: the module file table alone (regions, majors,
   nodes, file references and the one release, stale and forged handles, unload
   holds, the sysfs view), plus a race build (OK_HOSTED_LOCK_MODEL, OK_LOCK_DEBUG)
   with host threads standing in for CPUs.
2. tests/host/module_files_runtime_tests.cpp: the actual Linux bootstrap and
   native runtime with a hosted user-copy backend: opens of /dev/dri nodes in both
   personalities, ioctl with user copies, read/write with a parked read, poll and
   epoll, anonymous files with fget, dup, SCM_RIGHTS, close and exit. Mapping
   fork and rollback, descriptor reuse, seat retirement and /dev/windows waits.
   Queue watches with a producer on another hosted CPU.
3. tests/host/module_mappings_tests.cpp: driver-backed user mappings (row 15)
   with a recording page-table backend -- faults in two processes, a zap that
   clears both, a fault racing a zap, munmap trims and splits, fork, exit and exec
   closing each mapping once, mprotect, the uniprocessor backends' page cache --
   plus a race build with host threads faulting, zapping and unmapping.
4. tests/host/module_file_signal_tests.cpp: signals interrupting module file
   calls in the actual runtime with the signal runtime and syscall origins: a
   parked read interrupted (EINTR, SA_RESTART restart through step()), the
   module's wake racing the signal, in-place completion, mutex and wait-queue
   waits inside ioctl (-ERESTARTSYS restarts or fails with EINTR, the mutex's
   EINTR), blocked signals and uninterruptible waits that hold, a native
   process's pending exit, and the module_call restart family on ten profiles.

scope=model: no CPU trap, no page table, no module image; the in-guest
module-files test point and the ObfuscationOS userland gate are the execution
checks.
"""
import argparse
import re
import os
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    cxx = shlex.split(args.cxx)
    flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
    warnings = ["-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror"]
    with tempfile.TemporaryDirectory(prefix="ok-module-files-") as directory:
        race = ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG", "-pthread"]
        for name, source, defines in (("module-files", "module_files_tests.cpp", []),
                                      ("module-files-race", "module_files_tests.cpp", race),
                                      ("module-mappings", "module_mappings_tests.cpp", []),
                                      ("module-mappings-race", "module_mappings_tests.cpp", race)):
            output = Path(directory) / name
            subprocess.run([*cxx, *warnings, "-fno-exceptions", *flags, *defines, f"-I{root / 'include'}",
                            str(root / "tests/host" / source), "-o", str(output)], check=True)
            subprocess.run([str(output)], check=True)
        sources = [root / "tests/host/module_files_runtime_tests.cpp"]
        for part in ("core", "rescue", "driver", "fs", "gui", "interrupt", "ipc", "memory",
                     "net", "posix", "sched", "smp", "syscall", "user"):
            sources.extend(path for path in sorted((root / "src" / part).rglob("*.cpp"))
                           if path.name not in ("entry.cpp", "kernel_main.cpp", "runtime.cpp")
                           and path.parent.name != "runtime")
        sources.extend(root / path for path in ("src/arch/arch.cpp", "src/arch/terminal_power.cpp",
                                                "src/arch/x86_64/ops.cpp"))
        runtime = Path(directory) / "module-files-runtime"
        subprocess.run([*cxx, *warnings, "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", *flags,
                        "-DOK_ARCH_TARGET_X86_64", "-I", str(root / "include"),
                        *(str(path) for path in sources), *sorted((root / "src/window").glob("*.cpp")),
                        str(root / "src/audio/node.cpp"), str(root / "src/user/runtime/event_queue.cpp"),
                        "-pthread", "-o", str(runtime)], check=True)
        subprocess.run([str(runtime)], check=True)
        # The signal model compiles the same units with the signal runtime.
        signals = Path(directory) / "module-file-signals"
        signal_sources = [root / "tests/host/module_file_signal_tests.cpp", *sources[1:]]
        subprocess.run([*cxx, *warnings, "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", *flags,
                        "-DOK_ARCH_TARGET_X86_64", "-I", str(root / "include"),
                        *(str(path) for path in signal_sources), "-o", str(signals)], check=True)
        output = subprocess.run([str(signals)], check=True, stdout=subprocess.PIPE, text=True).stdout
        print(output, end="")
        if not re.search(r"^MODULE_FILE_SIGNALS_RUNTIME_PASS linux_calls=[0-9]+ profiles=10 parked_read=1 restart=1 "
                         r"race=1 completion=1 mutex=1 queue=1 native_exit=1 interrupted=[0-9]+ hosted=1 guest=0$",
                         output, re.M):
            raise SystemExit("module file signal model: missing its exact success marker")


if __name__ == "__main__":
    main()
