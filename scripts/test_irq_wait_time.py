#!/usr/bin/env python3
"""Hosted model test for IrqRouter, WaitQueue, CalibratedClock and IntervalTimer (feat/irq-wait-time).

Model coverage only: no interrupt controller, device or hardware timer executes.
"""
import argparse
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
    with tempfile.TemporaryDirectory(prefix="ok-irq-wait-time-") as directory:
        output = Path(directory) / "irq-wait-time"
        # A legacy raw installation must not be visible in a driver build.
        probe = b"""#include "ok/interrupt/platform.hpp"
namespace ok::interrupt {
template<class T> concept Raw = requires(T line, IrqHandler handler) {
    bind_platform_irq(line, IrqTrigger::level, handler, nullptr);
};
template<class T> concept RawRemoval = requires(T line, IrqHandler handler) {
    unbind_platform_irq(line, handler, nullptr);
};
static_assert(!Raw<IrqLine> && !RawRemoval<IrqLine>);
static_assert(requires(DeviceIrq<DeviceWait::entropy>& irq) {
    bind_device_irq(irq, 1, IrqTrigger::level);
    poll_device_irq(irq, IrqPoll{});
});
static_assert(requires(EventSequence& event, u64 deadline) {
    signal_event(event);
    wait_for_event(event, event.observe(), deadline, 1);
    wait_for_event(event, event.observe(), deadline, software_event);
});
}
"""
        subprocess.run([*shlex.split(args.cxx), "-std=c++23", "-DOK_NATIVE_MODULE_BUILD",
                        f"-I{root / 'include'}", "-x", "c++", "-fsyntax-only", "-"],
                       input=probe, check=True)
        # A sanitizer report must fail the run, not just print.
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-fno-omit-frame-pointer"] if args.sanitize else []
        subprocess.run([
            *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
            "-fno-exceptions", "-DOK_IRQ_WAIT_TIME_MODEL", *flags, f"-I{root / 'include'}", f"-I{root / 'src'}",
            str(root / "tests/host/irq_wait_time_tests.cpp"), str(root / "src/interrupt/interrupt.cpp"),
            str(root / "src/interrupt/platform_irq.cpp"), str(root / "src/arch/pci_config.cpp"),
            "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()
