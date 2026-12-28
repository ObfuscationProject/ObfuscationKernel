#!/usr/bin/env python3
"""Test native VM transactions with a hosted, fault-injectable execution backend.

Built once per architecture profile (OK_ARCH_TARGET_<ARCH>; --arch selects some), each with and
without copy-on-write fork. Hosted model only: no guest, hardware or SMP execution.

Each build compiles the whole native runtime as one translation unit (about a minute with the
sanitizers), so the twenty builds run --jobs at a time (default: up to four, the host's CPUs).
"""
import argparse
import concurrent.futures
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

ARCHES = ("i386", "x86_64", "aarch64", "arm32", "rv64", "rv32", "loongarch64", "mips", "mips64", "ppc")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--arch", default="all",
                        help="all, or a comma-separated list of: " + ", ".join(ARCHES))
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    args = parser.parse_args()
    if args.jobs < 1:
        raise ValueError("jobs must be positive")
    arches = ARCHES if args.arch == "all" else tuple(args.arch.split(","))
    if not arches or any(arch not in ARCHES for arch in arches) or len(set(arches)) != len(arches):
        raise ValueError(f"--arch must be all or distinct profiles of {', '.join(ARCHES)}")
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-native-vm-") as directory:
        # The included runtime also contains unrelated virtual-device call sites;
        # their vptr metadata would retain driver RTTI after section collection.
        flags = ["-fsanitize=address,undefined", "-fno-sanitize=vptr",
                 "-fno-omit-frame-pointer"] if args.sanitize else []
        environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1")
        # Copy-on-write fork is the default build; native_cow_fork=n keeps eager copies.
        def build_and_run(arch, name, defines):
            output = Path(directory) / f"{name}-{arch}"
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-DOK_ENABLE_TEST_POINTS", "-fno-exceptions", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", *flags,
                f"-DOK_ARCH_TARGET_{arch.upper()}", *defines, f"-I{root / 'include'}",
                str(root / "tests/host/native_vm_tests.cpp"), str(root / "src/sched/process.cpp"),
                str(root / "src/memory/memory.cpp"), "-o", str(output),
            ], check=True)
            runs = [subprocess.run([str(output), *extra], env=environment, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True)
                    for extra in ([], ["--modeled-qualified-pool"], ["--large-revocation"])]
            return runs

        variants = (("native-vm", ["-DOK_NATIVE_COW_FORK"]), ("native-vm-eager", []))
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = {arch: [pool.submit(build_and_run, arch, name, defines) for name, defines in variants]
                       for arch in arches}
            failed = False
            # Reported in profile order, each run's own output kept together.
            for arch in arches:
                for future in futures[arch]:
                    for run in future.result():
                        print(run.stdout, end="", flush=True)
                        if run.returncode:
                            print(f"FAIL {arch}: {' '.join(run.args)} exited {run.returncode}", flush=True)
                            failed = True
                if not failed:
                    print(f"PASS {arch} hosted native VM transactions", flush=True)
            if failed:
                raise SystemExit(1)

if __name__ == "__main__":
    main()
