#!/usr/bin/env python3
"""Hosted model of blocking kernel contexts for native modules (GPU plan K1 rows 8 to 11).

Runs tests/host/kernel_tasks_tests.cpp: tasks on ucontext stacks behind the
TaskSwitch concept, start, stop before and after running, wait queues with
lost-wake protection, timed and interruptible waits, non-task waits that drive
the task CPU, sleeping mutexes with contention and ownership refusals,
completions, one-shot timers in deadline order with cancel and re-arm,
ordered and unbound work queues with flush, cancel and delayed work, and RCU
grace periods with callbacks, barriers and a CPU that holds a period open
until it reports or idles. A second build defines OK_HOSTED_LOCK_MODEL and
OK_LOCK_DEBUG and races host threads standing in for CPUs: they complete
what a task waits for, contend for its mutex and read an RCU-protected object
the task replaces and poisons after each grace period. That build also runs
work items at random, first one call at a time against a prediction, then
from three threads at once: queue, queue again from the function, on two
queues, delayed work, cancel, flush, destroy and a module that unloads. More
random runs wait from tasks and from work functions for items that free
themselves or give their storage to a new item, and end with nobody asleep.
--tsan runs the race build under the thread sanitizer. scope=model: no kernel
stack switch, timer interrupt or IPI runs; the in-guest module-tasks test
point is the execution check.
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
    parser.add_argument("--tsan", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="ok-kernel-tasks-") as directory:
        flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
        launcher = []
        builds = [("kernel-tasks", []), ("kernel-tasks-race", ["-DOK_HOSTED_LOCK_MODEL", "-DOK_LOCK_DEBUG"])]
        if args.tsan:
            flags = ["-fsanitize=thread", "-Wno-tsan", "-fno-omit-frame-pointer"]
            launcher = ["setarch", "-R"]
            builds = builds[1:]
        for name, defines in builds:
            output = Path(directory) / name
            subprocess.run([
                *shlex.split(args.cxx), "-std=c++23", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-fno-exceptions", "-pthread", *flags, *defines, f"-I{root / 'include'}",
                str(root / "tests/host/kernel_tasks_tests.cpp"), "-o", str(output)],
                check=True)
            subprocess.run([*launcher, str(output)], check=True)


if __name__ == "__main__":
    main()
