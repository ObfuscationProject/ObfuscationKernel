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

# Kernel::boot and the hosted runtime, linked with section collection. The
# fixture includes the runtime units itself. Add the selected arch's ops.cpp.
NATIVE_RUNTIME = (
    "src/core/kernel.cpp", "src/core/kernel_syscalls.cpp", "src/core/module.cpp", "src/core/module_exports.cpp",
    "src/core/module_file.cpp", "src/core/module_loader.cpp", "src/core/module_services.cpp",
    "src/core/module_tasks.cpp", "src/core/procfs_source.cpp", "src/rescue/file_manager.cpp",
    "src/rescue/shell.cpp", "src/rescue/task_manager.cpp", "src/driver/block.cpp", "src/driver/bus_input.cpp",
    "src/driver/display.cpp", "src/driver/display_seat.cpp", "src/driver/driver.cpp", "src/fs/devfs.cpp",
    "src/fs/ext4_fs.cpp", "src/fs/procfs.cpp", "src/fs/simplefs.cpp", "src/fs/vfs.cpp", "src/gui/desktop.cpp",
    "src/gui/gui.cpp", "src/interrupt/interrupt.cpp", "src/interrupt/platform_irq.cpp",
    "src/memory/kernel_mappings.cpp", "src/memory/memory.cpp", "src/memory/module_memory.cpp",
    "src/memory/physical_map.cpp", "src/memory/slab.cpp", "src/net/native_udp.cpp", "src/net/net.cpp",
    "src/posix/entropy.cpp", "src/posix/fd.cpp", "src/posix/path.cpp", "src/posix/posix.cpp",
    "src/posix/process.cpp", "src/sched/descriptions.cpp", "src/sched/process.cpp", "src/sched/scheduler.cpp",
    "src/smp/hotplug.cpp", "src/smp/smp.cpp", "src/syscall/linux.cpp", "src/syscall/syscall.cpp",
    "src/user/user.cpp", "src/arch/arch.cpp")
# The entry dispatcher also reaches power actions and CPU hotplug statistics.
NATIVE_DISPATCH = (*NATIVE_RUNTIME, "src/core/native_shutdown.cpp", "src/smp/bringup.cpp", "src/arch/terminal_power.cpp")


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
