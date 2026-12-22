"""Build several hosted model programs from one set of real kernel sources."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# The scheduler, VFS and POSIX service with what they link against.
POSIX_RUNTIME = (
    "src/fs/ext4_recovery.cpp", "src/memory/memory.cpp", "src/net/native_udp.cpp", "src/sched/scheduler.cpp",
    "src/sched/descriptions.cpp", "src/sched/process.cpp", "src/posix/posix.cpp", "src/posix/fd.cpp",
    "src/posix/path.cpp", "src/posix/process.cpp", "src/fs/vfs.cpp", "src/driver/driver.cpp", "src/smp/smp.cpp",
    "src/arch/arch.cpp", "src/arch/x86_64/ops.cpp", "src/syscall/linux.cpp", "tests/host/ext4_realtime_model.cpp")


def run_suites(suites, *, sources=POSIX_RUNTIME, cxx="g++", sanitize=False) -> None:
    """Compile each source once, link every tests/host/ suite with them and run it."""
    flags = ["-std=c++23", "-O2", "-Wall", "-Wextra", "-Werror", "-fno-exceptions", "-fno-pie", "-ffunction-sections",
             "-fdata-sections", "-DOK_ARCH_TARGET_X86_64", f"-I{ROOT / 'include'}"]
    link = ["-no-pie", "-Wl,--gc-sections"]
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        link += ["-fsanitize=address,undefined"]
    with tempfile.TemporaryDirectory(prefix="ok-hosted-models-") as directory:
        output = Path(directory)

        def compiled(source: str) -> Path:
            target = output / (source.replace("/", "_") + ".o")
            subprocess.run([cxx, *flags, "-c", str(ROOT / source), "-o", str(target)], check=True)
            return target

        with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
            runtime = list(pool.map(compiled, sources))
            objects = list(pool.map(compiled, (f"tests/host/{suite}" for suite in suites)))
        for suite in objects:
            program = output / suite.stem
            subprocess.run([cxx, str(suite), *map(str, runtime), *link, "-Wl,--no-as-needed", "-l:libext2fs.so.2",
                            "-lpthread", "-o", str(program)], check=True)
            subprocess.run([str(program)], check=True, timeout=300, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
