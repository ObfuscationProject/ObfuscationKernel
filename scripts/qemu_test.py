#!/usr/bin/env python3
"""Boot an ObfuscationKernel kernel.bin in QEMU and validate debug output."""

from __future__ import annotations

import argparse
import os
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import domain_peer


QEMU_DEBUG_EXIT_SUCCESS = 33
DEFAULT_QEMU_TIMEOUT_SECONDS = 100.0
VIRTUAL_DISK_SIZE = 16 * 1024 * 1024
# Network cards that QEMU has, by their PCI identity.
DOMAIN_CARDS = {"8086:10d3": "e1000e", "8086:10c9": "igb", "1af4:1041": "virtio-net-pci,disable-legacy=on",
                "1af4:1050": "virtio-gpu-pci"}
BASE_COVERAGE_FIELDS = ("fs", "simplefs", "ext4", "user", "posix", "shell", "modes", "gui")
CAPABILITY_COVERAGE_FIELDS = {
    "display": ("framebuffer", "ramfb", "virtio_gpu"),
    "gpu": ("virtio_gpu",),
    "input": ("keyboard_input", "mouse_input"),
    "bus": ("pci_bus",),
    "usb": ("usb_hid",),
    "net": ("network_loopback",),
}
ALL_COVERAGE_FIELDS = BASE_COVERAGE_FIELDS + tuple(CAPABILITY_COVERAGE_FIELDS)
BOOTABLE_QEMU_ARCHES = ("i386", "x86_64", "aarch64", "arm32", "rv64", "rv32", "loongarch64", "mips", "mips64", "ppc")
BOOTABLE_QEMU_CAPABILITIES = (
    "serial_console", "framebuffer", "keyboard_input", "mouse_input", "pci_bus",
    "virtio_block", "virtio_gpu", "ramfb", "usb_hid", "network_loopback",
)
SERIAL_WINDOW_QEMU_ARCHES = ("mips", "mips64", "ppc")
SERIAL_WINDOW_QEMU_CAPABILITIES = tuple(
    capability for capability in BOOTABLE_QEMU_CAPABILITIES if capability != "ramfb"
)

CAPABILITIES_BY_ARCH = {
    arch: SERIAL_WINDOW_QEMU_CAPABILITIES if arch in SERIAL_WINDOW_QEMU_ARCHES else BOOTABLE_QEMU_CAPABILITIES
    for arch in BOOTABLE_QEMU_ARCHES
}
# Profiles whose kernel must start every QEMU vCPU; the rest report UP.
# The hardware OK_SMP line must precede OK_TEST_PASS: run_until_marker stops
# reading there on every profile without a debug exit device.
SMP32_QEMU_ARCHES = ("i386", "rv32", "arm32")
SMP_QEMU_ARCHES = ("x86_64", "aarch64", "rv64", *SMP32_QEMU_ARCHES)
# Profiles whose OK_SMP line names the TSC synchronization result (tsc=),
# with one OK_TSC_SYNC line per started secondary before it.
TSC_SYNC_QEMU_ARCHES = ("x86_64", "i386")
TSC_SYNC_RESULTS = ("sync", "adjusted", "offset", "unsynced")
# The kernel admits only a verified CPU, so an online one is never unsynced.
TSC_SYNC_VERIFIED = ("sync", "adjusted", "offset")
MAX_QEMU_CPUS = 8
# What OK_SMP_TLB may report on each SMP profile: ASID widths (none: every
# entry flushes the user TLB) and whether x86 PCIDs carry the tags.
SMP_TLB_MODES = {
    **{arch: {("none", "off")} for arch in SMP32_QEMU_ARCHES},
    "x86_64": {("none", "off"), ("12", "on")},
    "aarch64": {("8", "off"), ("16", "off")},
    "rv64": {("none", "off"), *((str(bits), "off") for bits in range(1, 17))},
}


# CPU hotplug lines, checked when present on an SMP profile: the boot test
# point (CPU 1 stopped, sent nothing while parked, restarted and pinged) and
# the smp_hotplug_test knob's cycle count.
HOTPLUG_BOOT_CHECKS = ("stop", "parked_ipi", "restart", "ipi")


class QemuConfigurationError(RuntimeError):
    """Raised before QEMU starts when the requested launch profile is invalid."""


def normalize_arch(arch: str) -> str:
    aliases = {
        "x64": "x86_64",
        "arm": "arm32",
        "arm64": "aarch64",
        "riscv64": "rv64",
        "riscv32": "rv32",
        "loong64": "loongarch64",
        "loongarch": "loongarch64",
        "powerpc": "ppc",
    }
    return aliases.get(arch, arch)


def arch_capabilities(arch: str) -> set[str]:
    return set(CAPABILITIES_BY_ARCH.get(arch, ()))


def required_coverage_fields(arch: str) -> set[str]:
    capabilities = arch_capabilities(arch)
    fields = set(BASE_COVERAGE_FIELDS)
    for field, required_caps in CAPABILITY_COVERAGE_FIELDS.items():
        if any(capability in capabilities for capability in required_caps):
            fields.add(field)
    return fields


def coverage_statuses(arch: str, fields: dict[str, str]) -> dict[str, str]:
    required = required_coverage_fields(arch)
    statuses: dict[str, str] = {}
    for field in ALL_COVERAGE_FIELDS:
        if field in required:
            if field not in fields:
                statuses[field] = "missing"
            elif fields[field] == "1":
                statuses[field] = "pass"
            else:
                statuses[field] = "fail"
            continue
        statuses[field] = "pass" if fields.get(field) == "1" else "skip"
    return statuses


def create_virtual_disk(path: Path) -> None:
    with path.open("wb") as handle:
        handle.truncate(VIRTUAL_DISK_SIZE)


def virtio_disk_args(disk: Path) -> list[str]:
    return [
        "-drive",
        f"file={disk},format=raw,if=none,id=fsdisk",
        "-device",
        "virtio-blk-pci,drive=fsdisk",
    ]


def domain_disk(command: list[str], disk: Path) -> None:
    with disk.open("r+b") as handle:
        handle.write(bytes((i ^ 0xa5) & 255 for i in range(512)))
    start = command.index("virtio-blk-pci,drive=fsdisk") - 3
    command[start:start + 4] = [
        "-m", "512M", "-nic", "none", "-drive", f"file={disk},format=raw,readonly=on,if=none,id=fixture",
        "-device", "virtio-blk-pci,disable-legacy=on,addr=0x6,drive=fixture",
    ]


def domain_card(driver: Path | None) -> tuple[str, str] | None:
    """The PCI identity and QEMU's name of the card that an embedded driver package is for."""
    data = driver.read_bytes() if driver else b""
    if not data.startswith(struct.pack("<I", 0x58454c4c)) or not data[20] & 4:
        return None
    for i in range(int.from_bytes(data[24:28], "little")):
        found = int.from_bytes(data[64 + 16 * i:68 + 16 * i], "little")
        identity = f"{found & 0xffff:04x}:{found >> 16:04x}"
        if identity in DOMAIN_CARDS:
            return identity, DOMAIN_CARDS[identity]
    raise QemuConfigurationError(f"QEMU has no card for {driver}")


def serves_graphics(card: tuple[str, str] | None) -> bool:
    return card is not None and "gpu" in card[1]


def domain_network(arch: str, command: list[str], peer: int, card: tuple[str, str] | None = None) -> None:
    if arch == "aarch64":
        command += ["-global", "virtio-mmio.force-legacy=false", "-nic", "none"]
        device = "virtio-net-device"
    else:
        device = "virtio-net-pci,disable-legacy=on,addr=0x8,romfile="
    if card:
        device = f"{card[1]},addr=0x8,romfile="
    if serves_graphics(card):
        command += ["-device", device, "-device", "edu,addr=0x7,dma_mask=0xffffffff"]
        return
    # Every QEMU build has this backend, unlike user networking. The frames
    # go to the EchoPeer behind that UDP port.
    link = f"dgram,id=domain,local.type=inet,local.host=127.0.0.1,local.port=0,remote.type=inet,remote.host=127.0.0.1,remote.port={peer}"
    command += ["-netdev", link, "-device", device + ",netdev=domain,mac=52:54:00:12:34:56"]
    # The PCI fixture's device. It reaches only 256 MiB unless told otherwise.
    # On the PC its line must not be the one that the block probe needs for itself.
    command += ["-device", "edu,addr=0x7,dma_mask=0xffffffff"]


def domain_passed(arch: str, stdout: str, card: tuple[str, str] | None = None) -> bool:
    expected = [
        "OK_LIBLINUX admission=checked",
        "OK_LIBLINUX spin=retired",
        "OK_LIBLINUX guard=retired",
        "OK_LIBLINUX dma_timeout=reset",
        "OK_LIBLINUX block=pass reads=2 irq=2 timer=1 stop=clean charged=0",
    ] if arch == "x86_64" else []
    if arch in ("x86_64", "aarch64"):
        # Three trials, then registers, interrupts and transfers of a PCI function.
        expected += ["OK_LIBLINUX pci=00:07.0 id=1234:11e8 dma=unprotected", "OK_LIBLINUX pci_end=timeout",
                     "OK_LIBLINUX pci_spin=retired", "OK_LIBLINUX pci_end=fault", "OK_LIBLINUX pci_guard=retired",
                     "OK_LIBLINUX pci_end=fault", "OK_LIBLINUX pci_dma=retired", "OK_LIBLINUX pci_end=stopped",
                     "OK_LIBLINUX pci=pass charged=0"]
        if 'text="line=2 transfers=3 messages=1"' not in stdout:
            return False
        # Both trials end for the reason they provoke, and the domain after them stays up.
        # A driver for a real card takes no part in them.
        expected += [f"OK_LIBLINUX pci=00:08.0 id={card[0]} dma=unprotected"] if card else \
            ["OK_LIBLINUX net_end=timeout", "OK_LIBLINUX net_spin=retired", "OK_LIBLINUX net_end=fault",
             "OK_LIBLINUX net_guard=retired"]
        if serves_graphics(card):
            expected += ["OK_LIBLINUX node=dri/renderD128", "OK_LIBLINUX node=dri/card0",
                         "OK_LIBLINUX graphics=attached", "OK_LIBLINUX screen=offered",
                         "OK_LIBLINUX graphics=live driver=virtio_gpu"]
        else:
            expected += ["OK_LIBLINUX net=attached", "OK_LIBLINUX net=live tx=1 irq=1 timer=1 echoes=128"]
    else:
        expected = ["OK_LIBLINUX refused=unsupported-architecture"]
    lines = [line for line in stdout.splitlines() if line.startswith("OK_LIBLINUX ")]
    return [line.partition(" calls=")[0] for line in lines] == expected


def ramfb_args() -> list[str]:
    return ["-device", "ramfb"]


def virtio_mmio_input_args() -> list[str]:
    return ["-device", "virtio-keyboard-device", "-device", "virtio-mouse-device"]


def virtio_pci_input_args() -> list[str]:
    return ["-device", "virtio-keyboard-pci", "-device", "virtio-mouse-pci"]


def serial_args(arch: str, display: str) -> list[str]:
    if arch in SERIAL_WINDOW_QEMU_ARCHES and display != "none":
        return ["-serial", "vc:80Cx24C", "-serial", "stdio"]
    return ["-serial", "stdio"]


def qemu_command(
    arch: str, qemu: Path, kernel: Path, display: str, debug_exit: bool, disk: Path, cpus: int = 1
) -> list[str]:
    if arch not in BOOTABLE_QEMU_ARCHES:
        raise QemuConfigurationError(f"qemu-system boot is not implemented for {arch} yet")
    if not 1 <= cpus <= MAX_QEMU_CPUS:
        raise QemuConfigurationError(f"qemu -smp must be between 1 and {MAX_QEMU_CPUS}, got {cpus}")
    command = profile_command(arch, str(qemu), kernel, display, debug_exit, disk)
    if cpus > 1:
        if arch == "i386":
            # The native PAE execution backend needs NX and SSE2.
            command += ["-cpu", "max"]
        command += ["-smp", str(cpus)]
    return command


def profile_command(
    arch: str, qemu_path: str, kernel: Path, display: str, debug_exit: bool, disk: Path
) -> list[str]:
    if arch in ("aarch64", "arm32"):
        command = [
            qemu_path,
            "-M",
            "virt",
            "-cpu",
            "cortex-a57" if arch == "aarch64" else "cortex-a15",
            "-m",
            "256M",
            "-kernel",
            str(kernel),
            "-monitor",
            "none",
            "-no-reboot",
            "-display",
            display,
        ]
        command += serial_args(arch, display)
        command += ramfb_args()
        command += virtio_mmio_input_args()
        command += virtio_disk_args(disk)
        return command
    if arch in ("rv64", "rv32"):
        command = [
            qemu_path,
            "-M",
            "virt",
            "-m",
            "256M",
            "-bios",
            "none",
            "-kernel",
            str(kernel),
            "-monitor",
            "none",
            "-no-reboot",
            "-display",
            display,
        ]
        command += serial_args(arch, display)
        command += ramfb_args()
        command += virtio_mmio_input_args()
        command += virtio_disk_args(disk)
        return command
    if arch == "loongarch64":
        command = [
            qemu_path,
            "-M",
            "virt",
            "-m",
            "2G",
            "-kernel",
            str(kernel),
            "-monitor",
            "none",
            "-no-reboot",
            "-display",
            display,
        ]
        command += serial_args(arch, display)
        command += ramfb_args()
        command += virtio_pci_input_args()
        command += virtio_disk_args(disk)
        return command
    if arch in ("mips", "mips64"):
        command = [
            qemu_path,
            "-M",
            "malta",
        ]
        if arch == "mips64":
            command += ["-cpu", "MIPS64R2-generic"]
        command += [
            "-vga",
            "none",
            "-m",
            "256M",
            "-kernel",
            str(kernel),
            "-monitor",
            "none",
            "-no-reboot",
            "-display",
            display,
        ]
        command += serial_args(arch, display)
        command += virtio_disk_args(disk)
        return command
    if arch == "ppc":
        command = [
            qemu_path,
            "-M",
            "ppce500",
            "-m",
            "256M",
            "-kernel",
            str(kernel),
            "-monitor",
            "none",
            "-no-reboot",
            "-display",
            display,
        ]
        command += serial_args(arch, display)
        command += virtio_disk_args(disk)
        return command

    command = [
        qemu_path,
        "-drive",
        f"file={kernel},format=raw,if=ide",
        "-boot",
        "c",
        "-serial",
        "stdio",
        "-monitor",
        "none",
        "-no-reboot",
        "-vga",
        "none",
        "-display",
        display,
    ]
    command += ramfb_args()
    command += virtio_disk_args(disk)
    if debug_exit:
        command += ["-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
    return command


def run_kernel(
    arch: str,
    qemu: Path,
    kernel: Path,
    display: str,
    debug_exit: bool,
    timeout: float | None,
    cpus: int = 1,
    liblinux: bool = False,
    card: tuple[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    with tempfile.TemporaryDirectory(prefix="okernel-qemu-") as tmp:
        runnable_kernel = Path(tmp) / "kernel.bin"
        scratch_disk = Path(tmp) / "fs.img"
        shutil.copyfile(kernel, runnable_kernel)
        create_virtual_disk(scratch_disk)
        command = qemu_command(arch, qemu, runnable_kernel, display, debug_exit, scratch_disk, cpus)
        if liblinux and arch == "x86_64":
            domain_disk(command, scratch_disk)
        if liblinux and arch in ("x86_64", "aarch64") and serves_graphics(card):
            domain_network(arch, command, 0, card)
        elif liblinux and arch in ("x86_64", "aarch64"):
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                peer.bind(("127.0.0.1", 0))
                domain_network(arch, command, peer.getsockname()[1], card)
                echo = domain_peer.EchoPeer(peer)
                echo.start()
                try:
                    result = run_guest(command, debug_exit, timeout)
                finally:
                    echo.stop()
                result.stdout += f"OK_LIBLINUX_PEER echoes={len(echo.verified)} wrong={echo.wrong}\n"
                if (len(echo.verified) < 64 or echo.wrong) and result.returncode in (0, QEMU_DEBUG_EXIT_SUCCESS):
                    result.returncode = 13
                return result
        return run_guest(command, debug_exit, timeout)


def run_guest(command: list[str], debug_exit: bool, timeout: float | None) -> subprocess.CompletedProcess[str]:
    if not debug_exit:
        return run_until_marker(command, timeout)
    return subprocess.run(command, text=True, capture_output=True, check=False, timeout=timeout)


def run_until_marker(command: list[str], timeout: float | None) -> subprocess.CompletedProcess[str]:
    # Never mix select(fd) with buffered readline(): one read can prefetch the
    # final marker while the kernel descriptor is empty for the rest of boot.
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    stdout = bytearray()
    stderr = bytearray()
    assert process.stdout is not None and process.stderr is not None
    streams = {process.stdout: stdout, process.stderr: stderr}
    deadline = None if timeout is None else time.monotonic() + timeout
    parsed = 0
    pass_seen = fail_seen = False
    timed_out = False
    while streams and not (pass_seen or fail_seen):
        if deadline is not None and time.monotonic() >= deadline:
            timed_out = True
            break
        wait = 0.1 if deadline is None else max(0.0, min(0.1, deadline - time.monotonic()))
        ready, _, _ = select.select(list(streams), [], [], wait)
        for stream in ready:
            chunk = os.read(stream.fileno(), 65536)
            if not chunk:
                del streams[stream]
                continue
            streams[stream].extend(chunk)
        while (end := stdout.find(b"\n", parsed)) >= 0:
            line = stdout[parsed:end]
            parsed = end + 1
            pass_seen |= line.startswith(b"OK_TEST_PASS ")
            fail_seen |= line.startswith(b"OK_TEST_FAIL ")

    if process.poll() is None:
        process.terminate()
    try:
        tail_stdout, tail_stderr = process.communicate(timeout=1.0)
    except subprocess.TimeoutExpired:
        process.kill()
        tail_stdout, tail_stderr = process.communicate()
    stdout.extend(tail_stdout or b"")
    stderr.extend(tail_stderr or b"")
    returncode = 0 if pass_seen or fail_seen else (124 if timed_out else process.returncode)
    if pass_seen or fail_seen:
        stderr.clear()
    if not (pass_seen or fail_seen) and returncode == 0:
        returncode = 124
    if returncode == 124:
        stderr.extend(b"qemu marker timeout\n")
    return subprocess.CompletedProcess(command, returncode, stdout.decode(errors="replace"),
                                       stderr.decode(errors="replace"))


def hardware_smp_fields(lines: list[str]) -> dict[str, str] | None:
    for line in reversed(lines):
        if line.startswith("OK_SMP "):
            fields = parse_fields(line)
            if fields.get("scope") == "hardware":
                return fields
    return None


def hardware_tlb_fields(lines: list[str]) -> dict[str, str] | None:
    for line in reversed(lines):
        if line.startswith("OK_SMP_TLB "):
            fields = parse_fields(line)
            if fields.get("scope") == "hardware":
                return fields
    return None


def tsc_sync_problem(lines: list[str], cpus: int, tsc: str, skew_test: bool) -> str | None:
    """Check the per-CPU OK_TSC_SYNC lines behind OK_SMP's tsc= field.

    Under QEMU TCG every vCPU reads one host counter, so each secondary must
    measure in sync. With the x86_tsc_skew_test knob CPU 1 starts skewed and
    must be detected and corrected (offset or adjusted) to a residual within
    the bound the kernel verified, plus its own measurement error.
    """
    reports: dict[int, dict[str, str]] = {}
    for line in lines:
        if line.startswith("OK_TSC_SYNC "):
            fields = parse_fields(line)
            if fields.get("scope") == "hardware" and fields.get("cpu", "").isdigit():
                if int(fields["cpu"]) in reports:
                    return f"cpu {fields['cpu']} reported twice"
                reports[int(fields["cpu"])] = fields
    if sorted(reports) != list(range(1, cpus)):
        return f"expected one OK_TSC_SYNC line for each of cpus 1..{cpus - 1}, got {sorted(reports)}"
    worst = "sync"
    for cpu, fields in sorted(reports.items()):
        result = fields.get("result")
        if result not in TSC_SYNC_VERIFIED:
            return f"cpu {cpu} result={result}"
        if TSC_SYNC_VERIFIED.index(result) > TSC_SYNC_VERIFIED.index(worst):
            worst = result
        try:
            slack, max_error = int(fields["slack"]), int(fields["max_error"])
            offset, error = int(fields["offset"]), int(fields["error"])
            residual, residual_error = int(fields["residual"]), int(fields["residual_error"])
            tolerance = int(fields["tolerance"])
        except (KeyError, ValueError):
            return f"cpu {cpu} lacks its measurement fields"
        skewed = skew_test and cpu == 1
        if skewed:
            if fields.get("skew_test") not in ("tsc", "software"):
                return f"cpu 1 skew_test={fields.get('skew_test')}, expected the knob to have skewed it"
            if result == "sync" or abs(offset) <= error + slack:
                return f"cpu 1 skew went undetected: result={result} offset={offset} error={error}"
        elif result != "sync":
            return f"cpu {cpu} result={result}; every QEMU vCPU reads one counter"
        # The kernel's own acceptance test, recomputed from what it printed.
        if max(error, residual_error) > max_error:
            return f"cpu {cpu} measured with error={error} residual_error={residual_error} above {max_error}"
        if result == "sync" and abs(offset) > error + slack:
            return f"cpu {cpu} sync with offset={offset} beyond error={error} + slack={slack}"
        if result != "sync" and abs(residual) > residual_error + tolerance:
            return f"cpu {cpu} residual={residual} beyond residual_error={residual_error} + tolerance={tolerance}"
    if worst != tsc:
        return f"OK_SMP tsc={tsc} but the worst OK_TSC_SYNC result is {worst}"
    return None


def hotplug_problem(arch: str, lines: list[str], cpus: int) -> tuple[str | None, str]:
    """Check the OK_SMP_HOTPLUG_BOOT and OK_SMP_HOTPLUG lines, when present.

    Returns (problem, summary): the summary names what was checked for the
    OK_QEMU_SMP_TEST line. Only SMP profiles may print them. The boot line
    comes at most once. The knob's line comes with every interrupt report (at
    runtime start, at process retirements, at shutdown), so its counters are
    cumulative: they never decrease, it always names the same CPU, and the
    last one is the verdict.
    """
    boot = [parse_fields(line) for line in lines if line.startswith("OK_SMP_HOTPLUG_BOOT ")]
    cycles = [parse_fields(line) for line in lines if line.startswith("OK_SMP_HOTPLUG ")]
    if not boot and not cycles:
        return None, ""
    if arch not in SMP_QEMU_ARCHES:
        return f"{arch} starts no secondary CPU but printed a hotplug line", ""
    if len(boot) > 1:
        return "OK_SMP_HOTPLUG_BOOT was printed more than once", ""
    summary = ""
    if boot:
        fields = boot[0]
        if fields.get("scope") != "hardware" or fields.get("cpu") != "1":
            return "OK_SMP_HOTPLUG_BOOT must name scope=hardware cpu=1", ""
        failed = [name for name in HOTPLUG_BOOT_CHECKS if fields.get(name) != "pass"]
        if failed:
            return "OK_SMP_HOTPLUG_BOOT failed " + ",".join(failed), ""
        summary += " hotplug_boot=pass"
    if cycles:
        reports = []
        for fields in cycles:
            try:
                reports.append((int(fields["cycles"]), int(fields["failures"]), int(fields["cpu"])))
            except (KeyError, ValueError):
                return "OK_SMP_HOTPLUG lacks cycles, failures or cpu", ""
            if fields.get("scope") != "hardware":
                return "OK_SMP_HOTPLUG must name scope=hardware", ""
        for previous, current in zip(reports, reports[1:]):
            if current[0] < previous[0] or current[1] < previous[1] or current[2] != previous[2]:
                return "OK_SMP_HOTPLUG counters went back or its CPU changed between reports", ""
        count, failures, cpu = reports[-1]
        if count <= 0 or failures != 0 or not 1 <= cpu < cpus:
            return f"OK_SMP_HOTPLUG cycles={count} failures={failures} cpu={cpu}", ""
        summary += f" hotplug_cycles={count}"
    return None, summary


# With every secondary online: a module RCU grace period across all CPUs and
# a kernel window shootdown (IPIs on x86_64, the broadcast invalidation on
# aarch64; rv64 has no window).
SMP_MODULE_SHOOTDOWN = {"x86_64": "ipi", "aarch64": "broadcast", "rv64": "none"}


def smp_module_services_problem(arch: str, lines: list[str], cpus: int) -> str | None:
    found = [line for line in lines if line.startswith("OK_SMP_MODULE_SERVICES ")]
    if not found:
        return "did not report OK_SMP_MODULE_SERVICES"
    fields = parse_fields(found[-1])
    expected = {"scope": "hardware", "cpus": str(cpus), "grace_period": "pass",
                "shootdown": SMP_MODULE_SHOOTDOWN.get(arch, "none"), "flushed": "pass", "pending": "0"}
    wrong = [key for key, value in expected.items() if fields.get(key) != value]
    return "OK_SMP_MODULE_SERVICES did not pass: " + ",".join(wrong) if wrong else None


def smp_rcu_stress_problem(lines: list[str], cpus: int) -> str | None:
    reports = [parse_fields(line) for line in lines if line.startswith("OK_SMP_RCU_STRESS ")]
    if len(reports) != 1:
        return "expected one OK_SMP_RCU_STRESS report"
    fields = reports[0]
    if (fields.get("scope") != "hardware" or fields.get("cpus") != str(cpus)
            or fields.get("result") != "pass"
            or any(not fields.get(key, "").isdecimal() or int(fields[key]) <= minimum
                   for key, minimum in (("grace_periods", 3), ("callbacks", 0), ("longest_us", 0)))):
        return "OK_SMP_RCU_STRESS did not pass"
    return None


def smp_module_files_problem(lines: list[str], cpus: int) -> str | None:
    """Every online CPU raced over one module file table (GPU plan K2, docs/modules/module-files.md)."""
    found = [line for line in lines if line.startswith("OK_SMP_MODULE_FILES ")]
    if not found:
        return "did not report OK_SMP_MODULE_FILES"
    fields = parse_fields(found[-1])
    expected = {"scope": "hardware", "cpus": str(cpus), "race": "pass", "lock_violations": "0"}
    wrong = [key for key, value in expected.items() if fields.get(key) != value]
    if fields.get("files", "0") != fields.get("releases") or int(fields.get("files", "0")) == 0:
        wrong.append("files/releases")
    return "OK_SMP_MODULE_FILES did not pass: " + ",".join(wrong) if wrong else None


def validate_smp(arch: str, lines: list[str], cpus: int, tsc_skew_test: bool = False) -> int:
    fields = hardware_smp_fields(lines)
    if fields is None:
        print(f"debug kernel did not report OK_SMP scope=hardware for -smp {cpus}", file=sys.stderr)
        return 14
    reported = " ".join(f"{key}={fields.get(key, 'missing')}" for key in ("cpus", "online", "ap_start", "ipi"))
    if arch in SMP_QEMU_ARCHES:
        expected = {"cpus": str(cpus), "online": str(cpus), "ipi": "pass"}
    else:
        expected = {"online": "1", "ap_start": "unsupported"}
    if any(fields.get(key) != value for key, value in expected.items()):
        wanted = " ".join(f"{key}={value}" for key, value in expected.items())
        print(f"debug kernel SMP report mismatch for -smp {cpus}: expected {wanted}, got {reported}", file=sys.stderr)
        return 14
    if arch in SMP32_QEMU_ARCHES:
        user = [parse_fields(line) for line in lines if line.startswith("OK_SMP_USER ")]
        expected = {"scope": "hardware", "cpus": str(cpus), "timer": "pass", "shootdown": "pass", "remap": "pass"}
        if user != [expected]:
            print(f"failed secondary user test for -smp {cpus}: {user}", file=sys.stderr)
            return 14
    if arch in SMP_QEMU_ARCHES:
        problem = (smp_module_services_problem(arch, lines, cpus) or smp_module_files_problem(lines, cpus)
                   or smp_rcu_stress_problem(lines, cpus))
        if problem:
            print(f"debug kernel module services for -smp {cpus}: {problem}", file=sys.stderr)
            return 14
    # Both x86 profiles report TSC synchronization once a secondary starts.
    # Arm and RISC-V read one shared counter.
    tsc = fields.get("tsc")
    if (tsc is None and arch in TSC_SYNC_QEMU_ARCHES and int(fields.get("online", "1")) > 1) or (
            tsc is not None and tsc not in TSC_SYNC_VERIFIED):
        print(f"debug kernel SMP report for -smp {cpus} has tsc={tsc or 'missing'}, expected one of "
              f"{','.join(TSC_SYNC_VERIFIED)}", file=sys.stderr)
        return 14
    if arch in TSC_SYNC_QEMU_ARCHES and tsc is not None:
        problem = tsc_sync_problem(lines, cpus, tsc, tsc_skew_test)
        if problem:
            print(f"debug kernel TSC synchronization for -smp {cpus}: {problem}", file=sys.stderr)
            return 14
    reason = f" reason={fields['reason']}" if "reason" in fields else ""
    sync = f" tsc={tsc}" if tsc is not None else ""
    tlb = ""
    if arch in SMP_QEMU_ARCHES:
        tlb_fields = hardware_tlb_fields(lines)
        if tlb_fields is None:
            print(f"debug kernel did not report OK_SMP_TLB scope=hardware for -smp {cpus}", file=sys.stderr)
            return 14
        mode = (tlb_fields.get("asid", "missing"), tlb_fields.get("pcid", "missing"))
        if mode not in SMP_TLB_MODES[arch]:
            print(f"debug kernel TLB report invalid for {arch}: asid={mode[0]} pcid={mode[1]}", file=sys.stderr)
            return 14
        tlb = f" tlb_asid={mode[0]} pcid={mode[1]}"
    problem, hotplug = hotplug_problem(arch, lines, cpus)
    if problem:
        print(f"debug kernel CPU hotplug for -smp {cpus}: {problem}", file=sys.stderr)
        return 14
    print(f"OK_QEMU_SMP_TEST arch={arch} smp={cpus} {reported}{reason}{sync}{tlb}{hotplug}")
    return 0


# The debug kernel's module-loader test point: fixture module images placed,
# relocated and executed in this guest, then every refusal and unload checked.
MODULE_LOADER_PASS_FIELDS = ("shared_state", "code_sync", "execute", "dependency_refusal", "live_refusal", "unresolved_refusal",
                             "abi_refusal", "requires_refusal", "undeclared_refusal", "unload", "reload", "file",
                             "credentials")
# The module-services test point (GPU plan K1 rows 1, 2 and 6): kernel memory
# exports called from a relocated module image in this guest.
MODULE_SERVICES_PASS_FIELDS = ("heap", "pages", "shared_reference", "dma")
# Profiles whose QEMU board does not snoop the CPU caches (ok/arch/dma.hpp).
NONCOHERENT_DMA = ("mips", "mips64")


def module_services_problem(arch: str, lines: list[str]) -> str | None:
    found = [line for line in lines if line.startswith("OK_MODULE_SERVICES ")]
    if not found:
        return "did not report OK_MODULE_SERVICES"
    fields = parse_fields(found[-1])
    if fields.get("scope") != "hardware" or fields.get("arch") != arch:
        return f"reported OK_MODULE_SERVICES for scope={fields.get('scope')} arch={fields.get('arch')}"
    failed = [name for name in MODULE_SERVICES_PASS_FIELDS if fields.get(name) != "pass"]
    coherent = "no" if arch in NONCOHERENT_DMA else "yes"
    lines_ok = (int(fields.get("cache_lines", "0")) > 0) == (coherent == "no")
    if failed or fields.get("frames") != "balanced" or fields.get("coherent") != coherent or not lines_ok:
        return "module services check did not pass: " + ",".join(failed or ["frames/coherence/cache_lines"])
    return None


# The module-mappings test point (GPU plan K1 row 3): vmap and ioremap from a
# relocated module image. Window profiles map through 4 KiB kernel pages
# (ok/arch/kernel_mappings.hpp); the rest give direct aliases and refuse a
# discontiguous page array.
MODULE_MAPPINGS_PASS_FIELDS = ("vmap", "ioremap")
WINDOW_MAPPINGS = {"x86_64": ("wc", "ipi"), "aarch64": ("wc", "broadcast"), "ppc": ("wc", "local")}


def module_mappings_problem(arch: str, lines: list[str]) -> str | None:
    found = [line for line in lines if line.startswith("OK_MODULE_MAPPINGS ")]
    if not found:
        return "did not report OK_MODULE_MAPPINGS"
    fields = parse_fields(found[-1])
    if fields.get("scope") != "hardware" or fields.get("arch") != arch:
        return f"reported OK_MODULE_MAPPINGS for scope={fields.get('scope')} arch={fields.get('arch')}"
    failed = [name for name in MODULE_MAPPINGS_PASS_FIELDS if fields.get(name) != "pass"]
    window = arch in WINDOW_MAPPINGS
    expected = {"translation": "window" if window else "direct",
                "discontiguous": "mapped" if window else "refused",
                "uc": "uncached", "unmapped": "cleared", "frames": "balanced"}
    if window:
        expected["wc"], expected["shootdown"] = WINDOW_MAPPINGS[arch]
    else:
        expected["wc"], expected["shootdown"] = "uncached", "none"
    if arch == "x86_64":
        expected["pat"] = "wc"
    wrong = [key for key, value in expected.items() if fields.get(key) != value]
    if failed or wrong:
        return "module mappings check did not pass: " + ",".join(failed + wrong)
    return None


# The module-tasks test point (GPU plan K1 rows 8 to 11): kernel tasks on
# their own stacks through the profile's context switch, waits, timers, work
# queues and RCU, from a relocated module image.
MODULE_TASKS_PASS_FIELDS = ("tasks", "sleep", "timed_wait", "interruptible", "mutex", "completion", "workqueue",
                            "ordered", "unbound_overlap", "delayed", "timer", "rcu")


def module_tasks_problem(arch: str, lines: list[str]) -> str | None:
    found = [line for line in lines if line.startswith("OK_MODULE_TASKS ")]
    if not found:
        return "did not report OK_MODULE_TASKS"
    fields = parse_fields(found[-1])
    if fields.get("scope") != "hardware" or fields.get("arch") != arch:
        return f"reported OK_MODULE_TASKS for scope={fields.get('scope')} arch={fields.get('arch')}"
    failed = [name for name in MODULE_TASKS_PASS_FIELDS if fields.get(name) != "pass"]
    wrong = [key for key, value in (("canary", "intact"), ("frames", "balanced"), ("refusals", "9"))
             if fields.get(key) != value]
    if int(fields.get("switches", "0")) < 100 or int(fields.get("grace_periods", "0")) < 3:
        wrong.append("switches/grace_periods")
    if failed or wrong:
        return "module tasks check did not pass: " + ",".join(failed + wrong)
    return None


# The module-files test point (GPU plan K2 rows 12, 13, 14 and 16): a module's
# character devices, anonymous files and sysfs device nodes, from a relocated
# module image (docs/modules/module-files.md).
MODULE_FILES_PASS_FIELDS = ("chrdev", "nodes", "open", "ioctl", "read", "poll", "release", "unload_hold", "anon",
                            "fget", "dup", "sysfs")


def module_files_problem(arch: str, lines: list[str]) -> str | None:
    found = [line for line in lines if line.startswith("OK_MODULE_FILES ")]
    if not found:
        return "did not report OK_MODULE_FILES"
    fields = parse_fields(found[-1])
    if fields.get("scope") != "hardware" or fields.get("arch") != arch:
        return f"reported OK_MODULE_FILES for scope={fields.get('scope')} arch={fields.get('arch')}"
    failed = [name for name in MODULE_FILES_PASS_FIELDS if fields.get(name) != "pass"]
    wrong = [key for key, value in (("frames", "balanced"), ("refusals", "14"), ("dynamic_major", "254"),
                                    ("lock_violations", "0"))
             if fields.get(key) != value]
    if failed or wrong:
        return "module files check did not pass: " + ",".join(failed + wrong)
    return None


# The platform power controls boot discovery must find on the QEMU board of
# each profile (src/arch/platform_power.cpp prints OK_POWER_PLATFORM).
POWER_PLATFORM = {
    "i386": ({"acpi-pm1-s5"}, {"acpi-reset-register", "8042"}),
    "x86_64": ({"acpi-pm1-s5"}, {"acpi-reset-register", "8042"}),
    "aarch64": ({"psci-hvc-system-off", "psci-smc-system-off"}, {"psci-hvc-system-reset", "psci-smc-system-reset"}),
    "arm32": ({"psci-hvc-system-off", "psci-smc-system-off"}, {"psci-hvc-system-reset", "psci-smc-system-reset"}),
    "rv64": ({"syscon-poweroff"}, {"syscon-reboot"}),
    "rv32": ({"syscon-poweroff"}, {"syscon-reboot"}),
    "loongarch64": ({"syscon-poweroff"}, {"syscon-reboot"}),
    "mips": ({"malta-piix4-pm-s5"}, {"malta-fpga-softres"}),
    "mips64": ({"malta-piix4-pm-s5"}, {"malta-fpga-softres"}),
    "ppc": ({"e500-gpio-poweroff"}, {"e500-guts-rstcr"}),
}


def power_platform_problem(arch: str, lines: list[str]) -> str | None:
    if arch not in POWER_PLATFORM:
        return None
    found = [line for line in lines if line.startswith("OK_POWER_PLATFORM ")]
    if not found:
        return "did not report OK_POWER_PLATFORM"
    fields = parse_fields(found[-1])
    poweroff, reboot = POWER_PLATFORM[arch]
    if fields.get("poweroff") not in poweroff or fields.get("reboot") not in reboot:
        return "found no platform power controls: " + found[-1].strip()
    return None


# The CMOS clock of the profiles that have one, and where its century comes
# from (discover_realtime_source prints OK_RTC_PLATFORM).
RTC_PLATFORM = {
    "i386": "acpi-fadt",
    "x86_64": "acpi-fadt",
    "mips": "window-1970-2069",
    "mips64": "window-1970-2069",
}
FDT_RTC = {"loongarch64": "ls7a", "ppc": "ds1338"}


def rtc_platform_problem(arch: str, lines: list[str]) -> str | None:
    if arch not in RTC_PLATFORM and arch not in FDT_RTC:
        return None
    marker = None
    for line in lines:
        if line.startswith("OK_TEST_PASS "):
            break
        if line.startswith("OK_RTC_PLATFORM "):
            marker = line
    if marker is None:
        return "did not report OK_RTC_PLATFORM before OK_TEST_PASS"
    fields = parse_fields(marker)
    if arch in FDT_RTC:
        if (fields.get("device") != FDT_RTC[arch] or fields.get("description") != "fdt"
                or fields.get("available") != "1" or not fields.get("epoch_seconds", "").isdigit()):
            return "failed to read the board clock: " + marker.strip()
    elif fields.get("device") != "mc146818" or fields.get("century") != RTC_PLATFORM[arch]:
        return "found no platform clock: " + marker.strip()
    return None


def module_loader_problem(arch: str, lines: list[str]) -> str | None:
    found = [line for line in lines if line.startswith("OK_MODULE_LOADER ")]
    if not found:
        return "did not report OK_MODULE_LOADER"
    fields = parse_fields(found[-1])
    if fields.get("scope") != "hardware" or fields.get("arch") != arch:
        return f"reported OK_MODULE_LOADER for scope={fields.get('scope')} arch={fields.get('arch')}"
    failed = [name for name in MODULE_LOADER_PASS_FIELDS if fields.get(name) != "pass"]
    if failed or fields.get("frames") != "balanced" or int(fields.get("relocations", "0")) == 0:
        return "module loader check did not pass: " + ",".join(failed or ["frames/relocations"])
    # With secondaries online (debug SMP boots): a code publication reached
    # every other online CPU and each synchronized with it.
    for line in lines:
        if line.startswith("OK_SMP_CODE_SYNC "):
            sync = parse_fields(line)
            if sync.get("scope") != "hardware" or sync.get("code_sync") != "pass" or sync.get("pending") != "0":
                return "OK_SMP_CODE_SYNC did not pass: " + line.strip()
    return None


def validate_output(arch: str, output: str, returncode: int, accept_debug_exit: bool, cpus: int = 1,
                    tsc_skew_test: bool = False, missing_secondary: bool = False) -> int:
    lines = output.splitlines()
    fail_lines = [line for line in lines if line.startswith("OK_TEST_FAIL ")]
    if fail_lines:
        print(f"debug kernel reported failure: {fail_lines[-1]}", file=sys.stderr)
        return 13

    if accept_debug_exit and returncode != QEMU_DEBUG_EXIT_SUCCESS:
        if returncode == 124:
            print("qemu timed out before OK_TEST_PASS", file=sys.stderr)
            return 12
        print(f"qemu did not exit through debug-exit success path: returncode={returncode}", file=sys.stderr)
        return returncode if returncode != 0 else 11
    if not accept_debug_exit and returncode != 0:
        if returncode == 124:
            print("qemu timed out before OK_TEST_PASS", file=sys.stderr)
            return 12
        print(f"qemu exited with returncode={returncode}", file=sys.stderr)
        return returncode

    if "OK_MODE debug" not in lines:
        print("kernel did not boot in debug mode", file=sys.stderr)
        return 3
    if not any(line.startswith("OK_DEBUG boot=complete") for line in lines):
        print("debug kernel did not report boot completion", file=sys.stderr)
        return 4

    pass_lines = [line for line in lines if line.startswith("OK_TEST_PASS ")]
    if not pass_lines:
        print("debug kernel did not report OK_TEST_PASS", file=sys.stderr)
        return 5

    fields = parse_fields(pass_lines[-1])
    if fields.get("arch") != arch:
        print(f"debug kernel arch mismatch: expected {arch}, got {fields.get('arch')}", file=sys.stderr)
        return 6
    if int(fields.get("debug_test_points", "0")) == 0:
        print("debug kernel did not run debug test points", file=sys.stderr)
        return 7

    if not any("OK_PCI config=virtio-blk bar=assigned master=off" in line for line in lines):
        print("debug kernel did not discover the PCI test disk", file=sys.stderr)
        return 14
    problem = (module_loader_problem(arch, lines) or module_services_problem(arch, lines) or
               module_mappings_problem(arch, lines) or module_tasks_problem(arch, lines) or
               module_files_problem(arch, lines))
    if problem:
        print(f"debug kernel {problem}", file=sys.stderr)
        return 14
    problem = power_platform_problem(arch, lines) or rtc_platform_problem(arch, lines)
    if problem:
        print(f"debug kernel {problem}", file=sys.stderr)
        return 15

    coverage = coverage_statuses(arch, fields)
    required = required_coverage_fields(arch)
    for field in ALL_COVERAGE_FIELDS:
        if field not in required:
            if coverage[field] == "skip":
                print(f"OK_QEMU_SKIP arch={arch} coverage={field} reason=missing_capability")
            continue
        if coverage[field] == "missing":
            print(f"debug kernel did not report required coverage field: {field}", file=sys.stderr)
            return 8
        if coverage[field] == "fail":
            print(f"debug kernel did not pass required coverage field: {field}", file=sys.stderr)
            return 8

    if fields.get("display") == "1" and int(fields.get("display_checksum", "0")) == 0:
        print("display driver did not produce a framebuffer checksum", file=sys.stderr)
        return 9
    if fields.get("display") == "1" and not any(line.startswith("OK_DISPLAY_TEXT ") for line in lines):
        print("display driver did not report boot text", file=sys.stderr)
        return 10
    print(f"OK_QEMU_NET_TEST arch={arch} udp=pass tcp=pass")
    hardware = hardware_smp_fields(lines) or {}
    if missing_secondary:
        expected = {"cpus": "2", "online": "1", "ipi": "fail", "reason": "secondary-start-failed"}
        if (cpus != 2 or arch not in SMP_QEMU_ARCHES or
                any(hardware.get(k) != v for k, v in expected.items()) or
                any(line.startswith(("OK_SMP_HOTPLUG_BOOT ", "OK_SMP_USER ")) for line in lines) or
                smp_rcu_stress_problem(lines, 1)):
            print(f"expected one absent secondary, got {hardware}", file=sys.stderr)
            return 14
        print(f"OK_QEMU_SMP_TIMEOUT arch={arch} online=1")
        return 0
    if cpus > 1:
        return validate_smp(arch, lines, cpus, tsc_skew_test)
    if arch in SMP32_QEMU_ARCHES and (not hardware or hardware.get("reason") == "profile-up"):
        return 0
    if arch in SMP_QEMU_ARCHES and (problem := smp_rcu_stress_problem(lines, cpus)):
        print(f"debug kernel {problem}", file=sys.stderr)
        return 14
    return 0


def write_summary(
    kernel: Path, arch: str, output: str, qemu_returncode: int, validation_code: int, cpus: int = 1
) -> None:
    summary = kernel.parent / "qemu-test-summary.txt"
    lines = output.splitlines()
    pass_lines = [line for line in lines if line.startswith("OK_TEST_PASS ")]
    fields = parse_fields(pass_lines[-1]) if pass_lines else {}
    roadmap_markers = [
        "OK_MODULES",
        "OK_VM",
        "OK_PROC",
        "OK_ELF",
        "OK_USERLAND",
        "OK_VFS",
        "OK_DEVFS",
        "OK_PIPE",
        "OK_TTY",
        "OK_LINUX_ABI",
        "OK_LINUX_SYSCALLS",
        "OK_DRIVER_ABI",
        "OK_GUI",
        "OK_MODULE_METADATA",
        "OK_MODULE_LOADER",
        "OK_MODULE_SERVICES",
        "OK_MODULE_MAPPINGS",
        "OK_MODULE_TASKS",
        "OK_MODULE_FILES",
        "OK_NETDEV",
        "OK_SOCK",
        "OK_BLOCK",
        "OK_EXT4_READONLY",
        "OK_SMP",
        "OK_SMP_TLB",
        "OK_IRQ",
        "OK_PREEMPT",
        "OK_TEST_FAIL",
    ]
    marker_status = {
        marker: any(line.startswith(marker + " ") for line in lines)
        for marker in roadmap_markers
    }
    marker_scopes = {
        marker: next((parse_fields(line).get("scope", "unspecified")
                      for line in reversed(lines) if line.startswith(marker + " ")), "absent")
        for marker in roadmap_markers
    }
    marker_scope_lists = {
        marker: ",".join(dict.fromkeys(parse_fields(line).get("scope", "unspecified")
                                       for line in lines if line.startswith(marker + " "))) or "absent"
        for marker in roadmap_markers
    }
    smp_hardware = hardware_smp_fields(lines)
    smp_tlb = hardware_tlb_fields(lines)
    coverage = coverage_statuses(arch, fields)
    with summary.open("w", encoding="utf-8") as handle:
        handle.write(f"arch={arch}\n")
        handle.write(f"kernel={kernel}\n")
        handle.write(f"qemu_returncode={qemu_returncode}\n")
        handle.write(f"validation_code={validation_code}\n")
        handle.write(f"capabilities={','.join(CAPABILITIES_BY_ARCH.get(arch, ()))}\n")
        handle.write(f"smp.cpus={cpus}\n")
        handle.write(f"ok_mode={'OK_MODE debug' in lines}\n")
        handle.write(f"boot_complete={any(line.startswith('OK_DEBUG boot=complete') for line in lines)}\n")
        handle.write(f"ok_test_pass={bool(pass_lines)}\n")
        if fields:
            for key in sorted(fields):
                handle.write(f"field.{key}={fields[key]}\n")
        for field in ALL_COVERAGE_FIELDS:
            handle.write(f"coverage.{field}={coverage[field]}\n")
            if coverage[field] == "skip":
                handle.write(f"skip.{field}=missing_capability\n")
        for marker, present in marker_status.items():
            handle.write(f"marker.{marker}={'present' if present else 'missing'}\n")
            handle.write(f"scope.{marker}={marker_scopes[marker]}\n")
            handle.write(f"scopes.{marker}={marker_scope_lists[marker]}\n")
        handle.write(f"marker.OK_SMP_HARDWARE={'present' if smp_hardware is not None else 'missing'}\n")
        for key in sorted(smp_hardware or {}):
            handle.write(f"smp.hardware.{key}={smp_hardware[key]}\n")
        for key in sorted(smp_tlb or {}):
            handle.write(f"smp.tlb.{key}={smp_tlb[key]}\n")
        for marker, prefix in (("OK_SMP_HOTPLUG_BOOT", "smp.hotplug_boot"), ("OK_SMP_HOTPLUG", "smp.hotplug"),
                               ("OK_SMP_CODE_SYNC", "smp.code_sync"), ("OK_MODULE_LOADER", "module_loader"),
                               ("OK_MODULE_SERVICES", "module_services"),
                               ("OK_MODULE_MAPPINGS", "module_mappings"),
                               ("OK_MODULE_TASKS", "module_tasks"),
                               ("OK_MODULE_FILES", "module_files")):
            fields = next((parse_fields(line) for line in reversed(lines) if line.startswith(marker + " ")), {})
            for key in sorted(fields):
                handle.write(f"{prefix}.{key}={fields[key]}\n")


def parse_fields(line: str) -> dict[str, str]:
    fields: dict[str, str] = {}
    for token in line.strip().split()[1:]:
        if "=" in token:
            key, value = token.split("=", 1)
            fields[key] = value
    return fields


def smp_cpu_count(value: str) -> int:
    try:
        cpus = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid CPU count: {value}") from None
    if not 1 <= cpus <= MAX_QEMU_CPUS:
        raise argparse.ArgumentTypeError(f"CPU count must be between 1 and {MAX_QEMU_CPUS}")
    return cpus


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", required=True)
    parser.add_argument("--kernel", required=True, type=Path, help="Path to the compiled kernel.bin")
    parser.add_argument("--qemu", required=True, type=Path, help="SysToolchain QEMU executable")
    parser.add_argument("--display", default="none")
    parser.add_argument("--no-debug-exit", action="store_true")
    parser.add_argument("--liblinux", action="store_true", help="require the opt-in driver domain fixtures")
    parser.add_argument("--liblinux-driver", type=Path, help="the driver that the kernel embeds instead of a fixture")
    parser.add_argument("--timeout", type=float, default=DEFAULT_QEMU_TIMEOUT_SECONDS)
    parser.add_argument("--smp", type=smp_cpu_count, default=1,
                        help=f"QEMU vCPU count (1..{MAX_QEMU_CPUS}); above 1 requires the hardware OK_SMP marker")
    parser.add_argument("--missing-secondary", action="store_true", help="expect CPU 1 startup timeout on -smp 2")
    parser.add_argument("--tsc-skew-test", action="store_true",
                        help="the x86_64 kernel was built with x86_tsc_skew_test: CPU 1 must be found skewed "
                             "and corrected")
    args = parser.parse_args()

    arch = normalize_arch(args.arch)
    kernel = args.kernel.resolve()
    qemu = args.qemu.resolve()
    if not kernel.exists():
        print(f"kernel image does not exist: {kernel}", file=sys.stderr)
        return 2
    if not qemu.is_file():
        print(f"SysToolchain QEMU executable does not exist: {qemu}", file=sys.stderr)
        return 2

    use_debug_exit = not args.no_debug_exit and arch in ("i386", "x86_64")
    if args.display != "none" and arch in SERIAL_WINDOW_QEMU_ARCHES:
        print(
            f"QEMU_DISPLAY_FALLBACK arch={arch} display=serial-vc reason=machine_has_no_fw_cfg_ramfb",
            file=sys.stderr,
        )
    try:
        card = domain_card(args.liblinux_driver)
        result = run_kernel(arch, qemu, kernel, args.display, use_debug_exit, args.timeout, args.smp, args.liblinux,
                            card)
    except QemuConfigurationError as error:
        print(str(error), file=sys.stderr)
        write_summary(kernel, arch, "", 127, 11, args.smp)
        return 11
    except subprocess.TimeoutExpired as error:
        stdout = error.stdout or ""
        stderr = error.stderr or ""
        if isinstance(stdout, bytes):
            stdout = stdout.decode(errors="replace")
        if isinstance(stderr, bytes):
            stderr = stderr.decode(errors="replace")
        if stdout:
            print(stdout, end="")
        if stderr:
            print(stderr, end="", file=sys.stderr)
        print("qemu timed out before OK_TEST_PASS", file=sys.stderr)
        write_summary(kernel, arch, stdout, 124, 12, args.smp)
        return 12
    if result.stdout:
        print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr)
    validation_code = validate_output(arch, result.stdout, result.returncode, use_debug_exit, args.smp,
                                      args.tsc_skew_test, args.missing_secondary)
    if args.liblinux and not domain_passed(arch, result.stdout, card):
        print("missing or unexpected liblinux boot result", file=sys.stderr)
        validation_code = validation_code or 13
    write_summary(kernel, arch, result.stdout, result.returncode, validation_code, args.smp)
    return validation_code


if __name__ == "__main__":
    raise SystemExit(main())
