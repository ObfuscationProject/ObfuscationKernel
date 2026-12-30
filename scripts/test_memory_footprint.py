"""Run the diagnostic disk and surface storage model on host-backed frames."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=os.environ.get("CXX", "g++"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    sources = [
        "src/memory/memory.cpp", "src/memory/physical_map.cpp", "src/memory/slab.cpp",
        "src/driver/block.cpp", "src/driver/display.cpp", "src/fs/simplefs.cpp",
        "src/gui/gui.cpp", "tests/host/memory_footprint.cpp",
    ]
    with tempfile.TemporaryDirectory(prefix="ok-footprint-") as directory:
        output = Path(directory) / "footprint"
        subprocess.run([
            *shlex.split(args.cxx), "-std=c++23", "-O1", "-fno-exceptions", "-Wall", "-Wextra",
            "-Werror", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
            "-Iinclude", *sources, "-o", output,
        ], cwd=root, check=True)
        subprocess.run([output], check=True)


if __name__ == "__main__":
    main()
