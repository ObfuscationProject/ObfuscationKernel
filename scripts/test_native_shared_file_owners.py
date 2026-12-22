#!/usr/bin/env python3
"""Hosted models of who owns a shared memory file (memfd): descriptors,
duplicates, fork, seals and mappings through the POSIX service, and files in
flight over UNIX sockets as SCM_RIGHTS, with the queue's cycles and copy
faults for all ten message codecs. Real frames from the kernel's allocator, no
page tables: models only, no guest or hardware evidence."""
import argparse

from hosted_models import run_suites

SUITES = ("native_shared_file_posix_tests.cpp", "native_shared_file_rights_tests.cpp")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx", default="g++")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    run_suites(SUITES, cxx=args.cxx, sanitize=args.sanitize)


if __name__ == "__main__":
    main()
