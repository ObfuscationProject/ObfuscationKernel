#!/usr/bin/env python3
"""Hosted models of pathname UNIX sockets on the real scheduler, VFS and POSIX
sources: socket nodes and their references, endpoint ownership, the listener
queue and what a full one tells a connect, and the ten-profile system call
adapter. They are models and give no hardware evidence; blocking, signals and
CPUs are covered by ObfuscationOS scripts/test_unix_waits.py."""
import argparse

from hosted_models import run_suites

SUITES = ("vfs_socket_path_tests.cpp", "unix_path_owner_tests.cpp", "unix_pathname_syscall_tests.cpp")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    run_suites(SUITES, cxx=args.cxx, sanitize=args.sanitize)


if __name__ == "__main__":
    main()
