#!/usr/bin/env python3
"""Hosted model test of the network service gate and the transmit backlog against the link poller (smp-scaling WP7a).

Host threads stand in for CPUs on the real locks (OK_HOSTED_LOCK_MODEL) with the lock-order checks
(OK_LOCK_DEBUG): two senders offer datagrams as Kernel::transmit_datagram does and a third CPU polls as
Kernel::poll_network does. Eight threads exchange loopback data and close four TCP pairs.
Model coverage only: no NIC, driver, AP, IPI or guest executes.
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
    with tempfile.TemporaryDirectory(prefix="ok-net-service-gate-") as directory:
        output = Path(directory) / "net-service-gate"
        # A sanitizer report must fail the run, not just print.
        flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-fno-omit-frame-pointer"] if args.sanitize else []
        subprocess.run([
            *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
            "-fno-exceptions", "-pthread", *flags, "-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG",
            f"-I{root / 'include'}", f"-I{root / 'src'}",
            str(root / "tests/host/net_service_gate_tests.cpp"), str(root / "src/arch/x86_64/ops.cpp"),
            str(root / "src/net/native_udp.cpp"), "-o", str(output)], check=True)
        subprocess.run([str(output)], check=True)


if __name__ == "__main__":
    main()
