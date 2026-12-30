#!/usr/bin/env python3
"""No tracked file names a developer's own directories.

The release tool refuses a source archive with such a path, which is late to
learn of it: every image records the commit that the archive holds.
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PRIVATE = re.compile(rb"/home/[\w.-]+/\.(?:cache|local|config)\b|/media/data\d|/Users/[\w.-]+/|\btab-work\b")


def main() -> int:
    own = [os.fsencode(ROOT), os.fsencode(Path.home()) + b"/"]
    found = 0
    for name in subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode().split("\0"):
        path = ROOT / name
        if not name or path == Path(__file__).resolve() or path.is_symlink() or not path.is_file():
            continue
        for number, line in enumerate(path.read_bytes().split(b"\n"), 1):
            if PRIVATE.search(line) or any(directory in line for directory in own):
                print(f"{name}:{number}: {line[:160].decode(errors='replace')}")
                found += 1
    print(f"OK_SOURCE_PATHS result={'fail' if found else 'pass'} found={found}")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
