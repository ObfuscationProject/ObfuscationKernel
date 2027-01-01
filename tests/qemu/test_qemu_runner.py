#!/usr/bin/env python3
"""Unit tests for the baseline QEMU validation harness."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import re
import sys
import tempfile
import unittest
from pathlib import Path


PROJECT_ROOT = Path(__file__).resolve().parents[2]
QEMU_TEST = PROJECT_ROOT / "scripts" / "qemu_test.py"

spec = importlib.util.spec_from_file_location("qemu_test", QEMU_TEST)
assert spec is not None and spec.loader is not None
qemu_test = importlib.util.module_from_spec(spec)
spec.loader.exec_module(qemu_test)


def systoolchain_qemu(arch: str) -> Path:
    names = {
        "i386": "qemu-system-i386",
        "x86_64": "qemu-system-x86_64",
        "aarch64": "qemu-system-aarch64",
        "arm32": "qemu-system-arm",
        "rv64": "qemu-system-riscv64",
        "rv32": "qemu-system-riscv32",
        "loongarch64": "qemu-system-loongarch64",
        "mips": "qemu-system-mips",
        "mips64": "qemu-system-mips64",
        "ppc": "qemu-system-ppc",
    }
    return Path("/xmake/packages/s/systoolchain/0.1.0/bin") / names[arch]


# Frozen copy of the builder before the -smp lane; default commands must not drift from it.
def single_cpu_qemu_command(arch: str, qemu: Path, kernel: Path, display: str, debug_exit: bool, disk: Path) -> list[str]:
    if arch not in qemu_test.BOOTABLE_QEMU_ARCHES:
        raise qemu_test.QemuConfigurationError(f"qemu-system boot is not implemented for {arch} yet")
    qemu_path = str(qemu)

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
        command += qemu_test.serial_args(arch, display)
        command += qemu_test.ramfb_args()
        command += qemu_test.virtio_mmio_input_args()
        command += qemu_test.virtio_disk_args(disk)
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
        command += qemu_test.serial_args(arch, display)
        command += qemu_test.ramfb_args()
        command += qemu_test.virtio_mmio_input_args()
        command += qemu_test.virtio_disk_args(disk)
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
        command += qemu_test.serial_args(arch, display)
        command += qemu_test.ramfb_args()
        command += qemu_test.virtio_pci_input_args()
        command += qemu_test.virtio_disk_args(disk)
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
        command += qemu_test.serial_args(arch, display)
        command += qemu_test.virtio_disk_args(disk)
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
        command += qemu_test.serial_args(arch, display)
        command += qemu_test.virtio_disk_args(disk)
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
    command += qemu_test.ramfb_args()
    command += qemu_test.virtio_disk_args(disk)
    if debug_exit:
        command += ["-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"]
    return command


_DEFAULT_TLB = object()


def make_smp_output(arch: str, smp_line: str | None, tlb_line: "str | None | object" = _DEFAULT_TLB) -> str:
    """Boot output with an OK_SMP line; SMP profiles get their QEMU TLB line unless one (or None) is given."""
    if tlb_line is _DEFAULT_TLB:
        tlb_line = QEMU_TLB_LINES.get(arch)
    match = re.search(r"\bcpus=(\d+)", smp_line or "")
    output = make_output(arch, cpus=int(match[1]) if match else 1)
    if arch in qemu_test.SMP32_QEMU_ARCHES and match and int(match[1]) > 1:
        output += f"OK_SMP_USER scope=hardware cpus={match[1]} timer=pass shootdown=pass remap=pass\n"
    output += "OK_SMP scope=model topology=pass per_cpu=pass ap_start=unsupported\n"
    return output + "".join(line + "\n" for line in (smp_line, tlb_line, smp_module_line(arch, smp_line),
                                                     smp_files_line(arch, smp_line)) if line)


SMP_MODULE_SHOOTDOWN = {**dict.fromkeys(qemu_test.SMP32_QEMU_ARCHES, "none"), "x86_64": "ipi", "aarch64": "broadcast", "rv64": "none"}


def smp_files_line(arch: str, smp_line: str | None, **overrides: str) -> str | None:
    """The OK_SMP_MODULE_FILES line an SMP profile prints after bring-up, for the CPU count of `smp_line`."""
    match = re.search(r"\bcpus=(\d+)", smp_line or "")
    if arch not in SMP_MODULE_SHOOTDOWN or not match:
        return None
    fields = {"scope": "hardware", "cpus": match.group(1), "rounds": "400", "files": "1201", "releases": "1201",
              "lock_violations": "0", "race": "pass", **overrides}
    return "OK_SMP_MODULE_FILES " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def smp_module_line(arch: str, smp_line: str | None, **overrides: str) -> str | None:
    """The OK_SMP_MODULE_SERVICES line an SMP profile prints after bring-up, for the CPU count of `smp_line`."""
    match = re.search(r"\bcpus=(\d+)", smp_line or "")
    if arch not in SMP_MODULE_SHOOTDOWN or not match:
        return None
    fields = {"scope": "hardware", "cpus": match.group(1), "grace_period": "pass",
              "shootdown": SMP_MODULE_SHOOTDOWN[arch], "flushed": "pass", "pending": "0", **overrides}
    return "OK_SMP_MODULE_SERVICES " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


# The TLB line each SMP profile prints under its QEMU CPU model.
QEMU_TLB_LINES = {
    **dict.fromkeys(qemu_test.SMP32_QEMU_ARCHES, "OK_SMP_TLB scope=hardware asid=none pcid=off"),
    "x86_64": "OK_SMP_TLB scope=hardware asid=none pcid=off",
    "aarch64": "OK_SMP_TLB scope=hardware asid=16 pcid=off",
    "rv64": "OK_SMP_TLB scope=hardware asid=16 pcid=off",
}

def tsc_line(cpu: int, result: str = "sync", offset: int = 165, error: int = 552, residual: int | None = None,
             residual_error: int | None = None, tolerance: int | None = None, skew: str | None = None) -> str:
    """An x86_64 OK_TSC_SYNC line as the kernel prints it (cycles; 100 ns slack, 50 us bound at ~3 GHz)."""
    skew_field = f" skew_test={skew}" if skew is not None else ""
    residual = offset if residual is None else residual
    residual_error = error if residual_error is None else residual_error
    tolerance = 301 if tolerance is None else tolerance
    return (f"OK_TSC_SYNC scope=hardware cpu={cpu} result={result} invariant=0 tsc_adjust=0{skew_field} slack=301 "
            f"max_error=150001 offset={offset} error={error} adjusted=0 software={offset if result == 'offset' else 0} "
            f"residual={residual} residual_error={residual_error} tolerance={tolerance}\n")


def tsc_lines(secondaries: int) -> str:
    return "".join(tsc_line(cpu) for cpu in range(1, secondaries + 1))


def module_loader_line(arch: str, **overrides: str) -> str:
    fields = {"scope": "hardware", "arch": arch, "modules": "2", "relocations": "80", "stubs": "0",
              "imports": "13", "base": "0x4883000", "shared_state": "pass", "code_sync": "pass", "online_cpus": "1", "execute": "pass", "dependency_refusal": "pass",
              "live_refusal": "pass", "unresolved_refusal": "pass", "abi_refusal": "pass",
              "requires_refusal": "pass", "undeclared_refusal": "pass", "unload": "pass",
              "reload": "pass", "file": "pass", "credentials": "pass", "frames": "balanced", **overrides}
    return "OK_MODULE_LOADER " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def module_services_line(arch: str, **overrides: str) -> str:
    coherent = arch not in ("mips", "mips64")
    fields = {"scope": "hardware", "arch": arch, "heap": "pass", "heap_objects": "9", "pages": "pass",
              "page_runs": "4", "shared_reference": "pass", "dma": "pass", "dma_maps": "3",
              "coherent": "yes" if coherent else "no", "cache_lines": "0" if coherent else "416",
              "refusals": "26", "frames": "balanced", **overrides}
    return "OK_MODULE_SERVICES " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def module_mappings_line(arch: str, **overrides: str) -> str:
    window = {"x86_64": "ipi", "aarch64": "broadcast", "ppc": "local"}
    fields = {"scope": "hardware", "arch": arch, "translation": "window" if arch in window else "direct",
              "vmap": "pass", "vmaps": "5" if arch in window else "4",
              "discontiguous": "mapped" if arch in window else "refused", "ioremap": "pass", "ioremaps": "3",
              "wc": "wc" if arch in window else "uncached", "uc": "uncached", "vmap_wc": "wc",
              "shootdown": window.get(arch, "none"), "pat": "wc" if arch == "x86_64" else "",
              "window_pages": "16384", "refusals": "14", "unmapped": "cleared", "frames": "balanced", **overrides}
    return "OK_MODULE_MAPPINGS " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def module_tasks_line(arch: str, **overrides: str) -> str:
    fields = {"scope": "hardware", "arch": arch, "tasks": "pass", "created": "9", "switches": "179",
              "sleep": "pass", "sleep_ms": "20", "timed_wait": "pass", "interruptible": "pass", "mutex": "pass",
              "contentions": "1", "completion": "pass", "workqueue": "pass", "ordered": "pass",
              "unbound_overlap": "pass", "delayed": "pass", "timer": "pass", "rcu": "pass", "grace_periods": "3",
              "refusals": "9", "canary": "intact", "frames": "balanced", **overrides}
    return "OK_MODULE_TASKS " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def module_files_line(arch: str, **overrides: str) -> str:
    fields = {"scope": "hardware", "arch": arch, "chrdev": "pass", "nodes": "pass", "open": "pass", "ioctl": "pass",
              "read": "pass", "poll": "pass", "release": "pass", "unload_hold": "pass", "anon": "pass",
              "fget": "pass", "dup": "pass", "sysfs": "pass", "dynamic_major": "254", "refusals": "14",
              "lock_violations": "0", "frames": "balanced", **overrides}
    return "OK_MODULE_FILES " + " ".join(f"{key}={value}" for key, value in fields.items() if value != "")


def power_platform_line(arch: str) -> str:
    if arch not in qemu_test.POWER_PLATFORM:
        return ""
    poweroff, reboot = (sorted(names)[0] for names in qemu_test.POWER_PLATFORM[arch])
    return f"OK_POWER_PLATFORM poweroff={poweroff} reboot={reboot}"


def rtc_platform_line(arch: str) -> str:
    if arch in ("loongarch64", "ppc"):
        device = "ls7a" if arch == "loongarch64" else "ds1338"
        return f"OK_RTC_PLATFORM device={device} description=fdt available=1 epoch_seconds=1709210096"
    if arch not in qemu_test.RTC_PLATFORM:
        return ""
    return f"OK_RTC_PLATFORM device=mc146818 century={qemu_test.RTC_PLATFORM[arch]}"


def make_output(arch: str, fields: dict[str, str] | None = None, include_display_text: bool = True,
                module_loader: str | None = None, module_services: str | None = None,
                module_mappings: str | None = None, module_tasks: str | None = None,
                power_platform: str | None = None, module_files: str | None = None,
                rtc_platform: str | None = None, cpus: int = 1) -> str:
    merged = {
        "arch": arch,
        "debug_test_points": "9",
        "fs": "1",
        "simplefs": "1",
        "ext4": "1",
        "user": "1",
        "display": "1",
        "gpu": "1",
        "input": "1",
        "posix": "1",
        "bus": "1",
        "usb": "1",
        "net": "1",
        "shell": "1",
        "modes": "1",
        "gui": "1",
        "display_checksum": "1234",
    }
    if fields:
        for key, value in fields.items():
            if value == "":
                merged.pop(key, None)
            else:
                merged[key] = value
    pass_line = "OK_TEST_PASS " + " ".join(f"{key}={value}" for key, value in merged.items())
    lines = [
        "OK_MODE debug",
        "OK_PCI config=virtio-blk bar=assigned master=off",
        "OK_DEBUG boot=complete",
        "OK_MODULES count=12 failed=0",
    ]
    if module_loader != "":
        lines.append(module_loader if module_loader is not None else module_loader_line(arch))
    if module_services != "":
        lines.append(module_services if module_services is not None else module_services_line(arch))
    if module_mappings != "":
        lines.append(module_mappings if module_mappings is not None else module_mappings_line(arch))
    if module_tasks != "":
        lines.append(module_tasks if module_tasks is not None else module_tasks_line(arch))
    if module_files != "":
        lines.append(module_files if module_files is not None else module_files_line(arch))
    power_platform = power_platform if power_platform is not None else power_platform_line(arch)
    if power_platform != "":
        lines.append(power_platform)
    rtc_platform = rtc_platform if rtc_platform is not None else rtc_platform_line(arch)
    if rtc_platform != "":
        lines.append(rtc_platform)
    if arch in qemu_test.SMP_QEMU_ARCHES:
        lines.append(f"OK_SMP_RCU_STRESS scope=hardware cpus={cpus} grace_periods=8 callbacks=252 "
                     "longest_us=120 result=pass")
    if include_display_text:
        lines.append("OK_DISPLAY_TEXT booted")
    lines.append(pass_line)
    return "\n".join(lines) + "\n"


class QemuRunnerValidationTests(unittest.TestCase):
    def test_module_loader_marker_is_required(self) -> None:
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output("rv64", make_output("rv64", module_loader=""), 0, False)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_MODULE_LOADER", stderr.getvalue())

    def test_power_platform_marker_must_name_the_board_controls(self) -> None:
        for arch in qemu_test.POWER_PLATFORM:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(qemu_test.validate_output(arch, make_output(arch), 0, False), 0)
        for line in ("", "OK_POWER_PLATFORM poweroff=none reboot=none reason=no-device-tree",
                     "OK_POWER_PLATFORM poweroff=syscon-poweroff reboot=none",
                     "OK_POWER_PLATFORM poweroff=acpi-pm1-s5 reboot=syscon-reboot"):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output("rv64", make_output("rv64", power_platform=line), 0, False)
            self.assertEqual(code, 15, line)

    def test_rtc_platform_marker_must_name_the_clock_and_its_century(self) -> None:
        for arch, line in (("x86_64", ""), ("x86_64", "OK_RTC_PLATFORM device=none"),
                           ("i386", "OK_RTC_PLATFORM device=mc146818 century=window-1970-2069"),
                           ("mips", "OK_RTC_PLATFORM device=mc146818 century=acpi-fadt"), ("mips64", "")):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                code = qemu_test.validate_output(arch, make_output(arch, rtc_platform=line), 0, False)
            self.assertEqual(code, 15, line)

    def test_fdt_clock_must_be_discovered_and_read(self) -> None:
        for arch, other in (("loongarch64", "ppc"), ("ppc", "loongarch64")):
            success = rtc_platform_line(arch)
            for line in ("", rtc_platform_line(other), success.replace("fdt", "fixed"), success.split(" epoch_")[0],
                         success.replace("available=1", "available=0 reason=stopped")):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    code = qemu_test.validate_output(arch, make_output(arch, rtc_platform=line), 0, False)
                self.assertEqual(code, 15, line)

    def test_clock_must_precede_the_first_pass(self) -> None:
        for arch in ("loongarch64", "ppc", "x86_64"):
            success = rtc_platform_line(arch) + "\n"
            failure = "OK_RTC_PLATFORM device=none available=0\n"
            missing = make_output(arch, rtc_platform="")
            late = missing + success
            with self.subTest(arch=arch):
                self.assertEqual(self.validate(arch, late)[0], 15)
                self.assertEqual(self.validate(arch, late + missing)[0], 15)
                self.assertEqual(self.validate(arch, make_output(arch, rtc_platform=failure) + success)[0], 15)
                self.assertEqual(self.validate(arch, make_output(arch) + failure)[0], 0)

    def test_module_loader_marker_must_pass_every_check_on_this_profile(self) -> None:
        for line in (module_loader_line("rv64", live_refusal="fail"), module_loader_line("rv64", frames="leaked"),
                     module_loader_line("rv64", shared_state=""), module_loader_line("rv64", credentials=""),
                     module_loader_line("rv64", credentials="fail"),
                     module_loader_line("rv64", scope="model"), module_loader_line("aarch64"),
                     module_loader_line("rv64", relocations="0")):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output("rv64", make_output("rv64", module_loader=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_module_services_marker_is_required(self) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output("rv64", make_output("rv64", module_services=""), 0, False)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_MODULE_SERVICES", stderr.getvalue())

    def test_module_services_marker_must_pass_and_match_the_profile_coherence(self) -> None:
        for arch in ("rv64", "mips"):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(qemu_test.validate_output(arch, make_output(arch), 0, False), 0, arch)
        for arch, line in (("rv64", module_services_line("rv64", dma="fail")),
                           ("rv64", module_services_line("rv64", frames="leaked")),
                           ("rv64", module_services_line("rv64", shared_reference="")),
                           ("rv64", module_services_line("rv64", scope="model")),
                           ("rv64", module_services_line("aarch64")),
                           ("rv64", module_services_line("rv64", coherent="no")),
                           ("rv64", module_services_line("rv64", cache_lines="8")),
                           ("mips", module_services_line("mips", cache_lines="0")),
                           ("mips64", module_services_line("mips64", coherent="yes"))):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output(arch, make_output(arch, module_services=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_module_mappings_marker_is_required(self) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output("rv64", make_output("rv64", module_mappings=""), 0, False)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_MODULE_MAPPINGS", stderr.getvalue())

    def test_module_mappings_marker_must_match_the_profile_translation(self) -> None:
        for arch in ("x86_64", "aarch64", "ppc", "rv64", "mips"):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(qemu_test.validate_output(arch, make_output(arch), 0, False), 0, arch)
        for arch, line in (("x86_64", module_mappings_line("x86_64", vmap="fail")),
                           ("x86_64", module_mappings_line("x86_64", pat="")),
                           ("x86_64", module_mappings_line("x86_64", shootdown="local")),
                           ("aarch64", module_mappings_line("aarch64", wc="uncached")),
                           ("ppc", module_mappings_line("ppc", translation="direct")),
                           ("rv64", module_mappings_line("rv64", discontiguous="mapped")),
                           ("rv64", module_mappings_line("rv64", frames="leaked")),
                           ("rv64", module_mappings_line("rv64", unmapped="")),
                           ("rv64", module_mappings_line("rv64", scope="model")),
                           ("rv64", module_mappings_line("mips"))):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output(arch, make_output(arch, module_mappings=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_module_tasks_marker_is_required(self) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output("mips", make_output("mips", module_tasks=""), 0, False)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_MODULE_TASKS", stderr.getvalue())

    def test_module_tasks_marker_must_pass_every_check(self) -> None:
        for line in (module_tasks_line("ppc", rcu="fail"), module_tasks_line("ppc", canary="smashed"),
                     module_tasks_line("ppc", timer=""), module_tasks_line("ppc", switches="12"),
                     module_tasks_line("ppc", grace_periods="1"), module_tasks_line("ppc", refusals="8"),
                     module_tasks_line("ppc", scope="model"), module_tasks_line("mips")):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output("ppc", make_output("ppc", module_tasks=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_module_files_marker_is_required(self) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output("loongarch64", make_output("loongarch64", module_files=""), 0, False)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_MODULE_FILES", stderr.getvalue())

    def test_module_files_marker_must_pass_every_check(self) -> None:
        for line in (module_files_line("arm32", sysfs="fail"), module_files_line("arm32", release=""),
                     module_files_line("arm32", refusals="13"), module_files_line("arm32", frames="leaked"),
                     module_files_line("arm32", dynamic_major="240"), module_files_line("arm32", scope="model"),
                     module_files_line("arm32", lock_violations="1"), module_files_line("arm32", lock_violations=""),
                     module_files_line("rv32")):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output("arm32", make_output("arm32", module_files=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_module_loader_marker_requires_the_import_contract_refusals(self) -> None:
        for line in (module_loader_line("rv64", requires_refusal=""),
                     module_loader_line("rv64", undeclared_refusal="fail")):
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                code = qemu_test.validate_output("rv64", make_output("rv64", module_loader=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_smp_code_sync_line_must_pass_when_printed(self) -> None:
        good = "OK_SMP_CODE_SYNC scope=hardware cpus=4 pending=0 code_sync=pass"
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(qemu_test.validate_output(
                "rv64", make_output("rv64", module_loader=module_loader_line("rv64") + "\n" + good), 0, False), 0)
        for line in (module_loader_line("rv64", code_sync="pending"),
                     module_loader_line("rv64") + "\nOK_SMP_CODE_SYNC scope=hardware cpus=4 pending=4 code_sync=fail",
                     module_loader_line("rv64") + "\nOK_SMP_CODE_SYNC scope=hardware cpus=4 pending=2 code_sync=pass"):
            stderr = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr):
                code = qemu_test.validate_output("rv64", make_output("rv64", module_loader=line), 0, False)
            self.assertEqual(code, 14, line)

    def test_marker_in_single_burst_is_consumed_before_child_exits(self) -> None:
        result = qemu_test.run_until_marker([sys.executable, "-c",
            "import os,time;os.write(1,b'boot line\\nOK_TEST_PASS arch=arm32\\n');time.sleep(5)"], 0.3)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("OK_TEST_PASS arch=arm32\n", result.stdout)

    def test_partial_marker_does_not_block_timeout_or_count_as_success(self) -> None:
        result = qemu_test.run_until_marker([sys.executable, "-c",
            "import os,time;os.write(1,b'OK_TEST_PASS arch=arm32');time.sleep(5)"], 0.2)
        self.assertEqual(result.returncode, 124)
        self.assertEqual(result.stdout, "OK_TEST_PASS arch=arm32")

    def test_split_fail_marker_is_reassembled(self) -> None:
        result = qemu_test.run_until_marker([sys.executable, "-c",
            "import os,time;os.write(1,b'OK_TEST_FA');time.sleep(.03);"
            "os.write(1,b'IL code=11\\n');time.sleep(5)"], 0.3)
        self.assertEqual(result.returncode, 0)
        self.assertIn("OK_TEST_FAIL code=11\n", result.stdout)

    def test_stderr_pressure_does_not_block_stdout_marker(self) -> None:
        result = qemu_test.run_until_marker([sys.executable, "-c",
            "import os,time;os.write(2,b'x'*131072);"
            "os.write(1,b'OK_TEST_PASS arch=arm32\\n');time.sleep(5)"], 0.5)
        self.assertEqual(result.returncode, 0, result.stderr[-200:])
        self.assertIn("OK_TEST_PASS arch=arm32\n", result.stdout)

    def validate(self, arch: str, output: str, returncode: int = 0, debug_exit: bool = False) -> tuple[int, str, str]:
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output(arch, output, returncode, debug_exit)
        return code, stdout.getvalue(), stderr.getvalue()

    def test_x86_64_requires_full_capability_coverage(self) -> None:
        output = make_output("x86_64")
        code, stdout, stderr = self.validate("x86_64", output)
        self.assertEqual(code, 0, stderr)
        self.assertIn("OK_QEMU_NET_TEST arch=x86_64", stdout)

    def test_bootable_arches_require_the_same_capability_coverage(self) -> None:
        expected = qemu_test.required_coverage_fields("x86_64")
        for arch in qemu_test.BOOTABLE_QEMU_ARCHES:
            with self.subTest(arch=arch):
                self.assertEqual(qemu_test.required_coverage_fields(arch), expected)

    def test_malta_and_ppce500_profiles_do_not_claim_ramfb(self) -> None:
        for arch in ("mips", "mips64", "ppc"):
            with self.subTest(arch=arch):
                self.assertNotIn("ramfb", qemu_test.CAPABILITIES_BY_ARCH[arch])
                self.assertIn("framebuffer", qemu_test.CAPABILITIES_BY_ARCH[arch])

    def test_missing_required_coverage_field_fails_clearly(self) -> None:
        output = make_output("arm32", {"usb": ""})
        code, _, stderr = self.validate("arm32", output)
        self.assertEqual(code, 8)
        self.assertIn("required coverage field: usb", stderr)

    def test_absent_capability_coverage_is_reported_as_skip(self) -> None:
        output = make_output(
            "profile-only",
            {"display": "", "gpu": "", "input": "", "bus": "", "usb": "", "net": ""},
            include_display_text=False,
        )
        code, stdout, stderr = self.validate("profile-only", output)
        self.assertEqual(code, 0, stderr)
        self.assertIn("OK_QEMU_SKIP arch=profile-only coverage=gpu reason=missing_capability", stdout)
        self.assertIn("OK_QEMU_SKIP arch=profile-only coverage=input reason=missing_capability", stdout)
        self.assertIn("OK_QEMU_SKIP arch=profile-only coverage=bus reason=missing_capability", stdout)
        self.assertIn("OK_QEMU_SKIP arch=profile-only coverage=usb reason=missing_capability", stdout)

    def test_wrong_arch_marker_fails(self) -> None:
        output = make_output("rv64")
        code, _, stderr = self.validate("x86_64", output)
        self.assertEqual(code, 6)
        self.assertIn("arch mismatch", stderr)

    def test_timeout_has_dedicated_reason(self) -> None:
        code, _, stderr = self.validate("x86_64", "", returncode=124)
        self.assertEqual(code, 12)
        self.assertIn("timed out before OK_TEST_PASS", stderr)

    def test_kernel_test_fail_has_dedicated_reason_before_debug_exit_code(self) -> None:
        output = "\n".join(
            [
                "OK_MODE debug",
                "OK_DEBUG boot=complete",
                "OK_TEST_FAIL code=11 message=kernel scheduler tick did not dispatch work on secondary CPUs",
            ]
        )
        code, _, stderr = self.validate("i386", output, returncode=35, debug_exit=True)
        self.assertEqual(code, 13)
        self.assertIn("OK_TEST_FAIL code=11", stderr)

    def test_summary_records_coverage_status_and_roadmap_markers(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.bin"
            kernel.write_bytes(b"ok")
            output = make_output(
                "profile-only",
                {"display": "", "gpu": "", "input": "", "bus": "", "usb": "", "net": ""},
                include_display_text=False,
            )
            qemu_test.write_summary(kernel, "profile-only", output, 0, 0)
            summary = (kernel.parent / "qemu-test-summary.txt").read_text(encoding="utf-8")
        self.assertIn("coverage.gpu=skip", summary)
        self.assertIn("skip.gpu=missing_capability", summary)
        self.assertIn("coverage.display=skip", summary)
        self.assertIn("marker.OK_MODULES=present", summary)

    def test_summary_preserves_model_scope_without_claiming_hardware_execution(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.bin"
            kernel.write_bytes(b"ok")
            output = make_output("x86_64") + "OK_SMP scope=model topology=pass\n"
            qemu_test.write_summary(kernel, "x86_64", output, 0, 0)
            summary = (kernel.parent / "qemu-test-summary.txt").read_text(encoding="utf-8")
        self.assertIn("scope.OK_SMP=model", summary)
        self.assertIn("scope.OK_MODULES=unspecified", summary)
        self.assertIn("scope.OK_IRQ=absent", summary)

    def validate_smp(self, arch: str, output: str, cpus: int, tsc_skew_test: bool = False) -> tuple[int, str, str]:
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = qemu_test.validate_output(arch, output, 0, False, cpus, tsc_skew_test)
        return code, stdout.getvalue(), stderr.getvalue()

    def test_single_cpu_run_ignores_missing_hardware_smp_marker(self) -> None:
        for arch in qemu_test.BOOTABLE_QEMU_ARCHES:
            with self.subTest(arch=arch):
                code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, None), 1)
                self.assertEqual(code, 0, stderr)
                self.assertNotIn("OK_QEMU_SMP_TEST", stdout)

    def test_rcu_stress_requires_one_passing_report_for_the_cpu_count(self) -> None:
        for arch in qemu_test.SMP_QEMU_ARCHES:
            for cpus in (1, 4):
                line = f"OK_SMP scope=hardware cpus={cpus} online={cpus} ap_start=psci ipi=pass"
                if cpus > 1 and arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                    line = tsc_lines(cpus - 1) + line + " tsc=sync"
                good = make_smp_output(arch, line)
                code, _, stderr = self.validate_smp(arch, good, cpus)
                self.assertEqual(code, 0, stderr)
                report = next(row for row in good.splitlines() if row.startswith("OK_SMP_RCU_STRESS "))
                for broken in ("", report + "\n" + report, report.replace(f"cpus={cpus}", "cpus=2"),
                               report.replace("result=pass", "result=fail"), report.replace("hardware", "model"),
                               report.replace("grace_periods=8", "grace_periods=3"),
                               report.replace("callbacks=252", "callbacks=0"),
                               report.replace("longest_us=120", "longest_us=0")):
                    with self.subTest(arch=arch, cpus=cpus, broken=broken):
                        code, _, stderr = self.validate_smp(arch, good.replace(report, broken), cpus)
                        self.assertEqual(code, 14, stderr)
                        self.assertIn("OK_SMP_RCU_STRESS", stderr)

    def test_smp_profiles_require_the_module_grace_period_and_shootdown(self) -> None:
        for arch in qemu_test.SMP_QEMU_ARCHES:
            line = "OK_SMP scope=hardware cpus=2 online=2 ap_start=psci ipi=pass"
            if arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                line = tsc_lines(1) + line + " tsc=sync"
            good = make_smp_output(arch, line, QEMU_TLB_LINES[arch])
            for broken in ("", smp_module_line(arch, line, grace_period="fail"),
                           smp_module_line(arch, line, pending="2"), smp_module_line(arch, line, flushed="fail"),
                           smp_module_line(arch, line, shootdown="local"), smp_module_line(arch, line, cpus="1")):
                with self.subTest(arch=arch, broken=broken):
                    output = good.replace(smp_module_line(arch, line) + "\n", broken + "\n" if broken else "")
                    code, _, stderr = self.validate_smp(arch, output, 2)
                    self.assertEqual(code, 14, stderr)
                    self.assertIn("OK_SMP_MODULE_SERVICES", stderr)

    def test_smp_profiles_require_the_module_files_race(self) -> None:
        for arch in qemu_test.SMP_QEMU_ARCHES:
            line = "OK_SMP scope=hardware cpus=2 online=2 ap_start=psci ipi=pass"
            if arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                line = tsc_lines(1) + line + " tsc=sync"
            good = make_smp_output(arch, line, QEMU_TLB_LINES[arch])
            for broken in ("", smp_files_line(arch, line, race="fail"), smp_files_line(arch, line, releases="1200"),
                           smp_files_line(arch, line, lock_violations="1"), smp_files_line(arch, line, cpus="1"),
                           smp_files_line(arch, line, files="0", releases="0")):
                with self.subTest(arch=arch, broken=broken):
                    output = good.replace(smp_files_line(arch, line) + "\n", broken + "\n" if broken else "")
                    code, _, stderr = self.validate_smp(arch, output, 2)
                    self.assertEqual(code, 14, stderr)
                    self.assertIn("OK_SMP_MODULE_FILES", stderr)

    def test_smp_profiles_require_every_cpu_online_with_ipi(self) -> None:
        for arch in qemu_test.SMP_QEMU_ARCHES:
            with self.subTest(arch=arch):
                line = "OK_SMP scope=hardware cpus=4 online=4 ap_start=psci ipi=pass"
                if arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                    line = tsc_lines(3) + line + " tsc=sync"
                code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, line, QEMU_TLB_LINES[arch]), 4)
                self.assertEqual(code, 0, stderr)
                self.assertIn(f"OK_QEMU_SMP_TEST arch={arch} smp=4 cpus=4 online=4", stdout)
                fields = QEMU_TLB_LINES[arch].split()[2:]
                self.assertIn(f"tlb_{fields[0]} {fields[1]}", stdout)

    def test_secondary_user_execution_and_start_timeout(self) -> None:
        for arch in qemu_test.SMP32_QEMU_ARCHES:
            line = "OK_SMP scope=hardware cpus=2 online=2 ap_start=sipi ipi=pass"
            if arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                line = tsc_lines(1) + line + " tsc=sync"
            good = make_smp_output(arch, line)
            for field in ("timer", "shootdown", "remap"):
                broken = good.replace(f"{field}=pass", f"{field}=fail")
                self.assertEqual(self.validate_smp(arch, broken, 2)[0], 14)
            timeout = make_output(arch) + ("OK_SMP scope=hardware cpus=2 online=1 ap_start=sipi ipi=fail "
                                           "reason=secondary-start-failed\n")
            self.assertEqual(qemu_test.validate_output(arch, timeout, 0, False, 2, missing_secondary=True), 0)
            self.assertEqual(self.validate_smp(arch, timeout, 2)[0], 14)
            self.assertEqual(qemu_test.validate_output(arch, good, 0, False, 2, missing_secondary=True), 14)

    def test_smp_profiles_require_a_consistent_tlb_report(self) -> None:
        base = "OK_SMP scope=hardware cpus=2 online=2 ap_start=sipi ipi=pass"
        accepted = {
            **dict.fromkeys(qemu_test.SMP32_QEMU_ARCHES, ("asid=none pcid=off",)),
            "x86_64": ("asid=none pcid=off", "asid=12 pcid=on"),
            "aarch64": ("asid=8 pcid=off", "asid=16 pcid=off"),
            "rv64": ("asid=none pcid=off", "asid=9 pcid=off", "asid=16 pcid=off"),
        }
        rejected = {
            **dict.fromkeys(qemu_test.SMP32_QEMU_ARCHES, ("asid=1 pcid=off", "asid=none pcid=on")),
            "x86_64": ("asid=none pcid=on", "asid=12 pcid=off", "asid=16 pcid=off", "pcid=off", "asid=none"),
            "aarch64": ("asid=none pcid=off", "asid=12 pcid=on", "asid=16 pcid=on", "asid=16"),
            "rv64": ("asid=17 pcid=off", "asid=16 pcid=on", "asid=0 pcid=off", "pcid=off"),
        }
        for arch in qemu_test.SMP_QEMU_ARCHES:
            line = tsc_lines(1) + base + " tsc=sync" if arch in qemu_test.TSC_SYNC_QEMU_ARCHES else base
            for mode in accepted[arch]:
                with self.subTest(arch=arch, mode=mode):
                    output = make_smp_output(arch, line, f"OK_SMP_TLB scope=hardware {mode}")
                    code, stdout, stderr = self.validate_smp(arch, output, 2)
                    self.assertEqual(code, 0, stderr)
                    self.assertIn(f"tlb_{mode}", stdout)
            for mode in rejected[arch]:
                with self.subTest(arch=arch, mode=mode):
                    output = make_smp_output(arch, line, f"OK_SMP_TLB scope=hardware {mode}")
                    code, stdout, stderr = self.validate_smp(arch, output, 2)
                    self.assertEqual(code, 14)
                    self.assertIn("TLB report invalid", stderr)
                    self.assertNotIn("OK_QEMU_SMP_TEST", stdout)
            with self.subTest(arch=arch, mode="missing"):
                for tlb in (None, "OK_SMP_TLB scope=model asid=16 pcid=off"):
                    code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, line, tlb), 2)
                    self.assertEqual(code, 14)
                    self.assertIn("did not report OK_SMP_TLB scope=hardware for -smp 2", stderr)
                    self.assertNotIn("OK_QEMU_SMP_TEST", stdout)

    def test_x86_64_smp_report_names_its_tsc_synchronization(self) -> None:
        self.assertEqual(qemu_test.TSC_SYNC_QEMU_ARCHES, ("x86_64", "i386"))
        base = "OK_SMP scope=hardware cpus=2 online=2 ap_start=sipi ipi=pass"
        code, stdout, stderr = self.validate_smp("x86_64", make_smp_output("x86_64", tsc_lines(1) + base + " tsc=sync"),
                                                 2)
        self.assertEqual(code, 0, stderr)
        self.assertIn("OK_QEMU_SMP_TEST arch=x86_64 smp=2 cpus=2 online=2 ap_start=sipi ipi=pass tsc=sync", stdout)
        # Missing or unknown, an unsynced CPU (never admitted, so never online),
        # or a correction where every QEMU vCPU reads one counter.
        for line in (base, f"{base} tsc=", f"{base} tsc=skewed", f"{base} tsc=unsynced", f"{base} tsc=offset"):
            with self.subTest(line=line):
                output = make_smp_output("x86_64", tsc_lines(1) + line)
                code, stdout, stderr = self.validate_smp("x86_64", output, 2)
                self.assertEqual(code, 14)
                self.assertIn("tsc", stderr)
                self.assertNotIn("OK_QEMU_SMP_TEST", stdout)

    def test_x86_64_tsc_lines_must_back_the_smp_field(self) -> None:
        smp = "OK_SMP scope=hardware cpus=3 online=3 ap_start=sipi ipi=pass tsc=sync"
        broken = {
            "missing cpu": tsc_line(1),
            "duplicate cpu": tsc_line(1) + tsc_line(1) + tsc_line(2),
            "unsynced cpu": tsc_line(1) + tsc_line(2, result="unsynced"),
            "corrected cpu": tsc_line(1) + tsc_line(2, result="offset", offset=-90_000, residual=10),
            "sync beyond bound": tsc_line(1) + tsc_line(2, offset=900, error=500),
            "too wide": tsc_line(1) + tsc_line(2, error=200_000),
            "no fields": tsc_line(1) + "OK_TSC_SYNC scope=hardware cpu=2 result=sync\n",
        }
        for name, lines in broken.items():
            with self.subTest(name=name):
                code, stdout, stderr = self.validate_smp("x86_64", make_smp_output("x86_64", lines + smp), 3)
                self.assertEqual(code, 14, stdout)
                self.assertIn("TSC synchronization", stderr)
        code, _, stderr = self.validate_smp("x86_64", make_smp_output("x86_64", tsc_lines(2) + smp), 3)
        self.assertEqual(code, 0, stderr)
        # The model-scope line of a hosted run is not a hardware report.
        model = "OK_TSC_SYNC scope=model estimator=pass decisions=pass sweep=pass\n"
        code, _, stderr = self.validate_smp("x86_64", make_smp_output("x86_64", model + tsc_lines(2) + smp), 3)
        self.assertEqual(code, 0, stderr)

    def test_x86_64_skew_knob_requires_a_detected_and_corrected_cpu(self) -> None:
        smp = "OK_SMP scope=hardware cpus=4 online=4 ap_start=sipi ipi=pass tsc={}"
        corrected = tsc_line(1, result="offset", skew="software", offset=-25_090_269_788, error=778, residual=-279,
                             residual_error=596, tolerance=1079)
        others = tsc_line(2, skew="none") + tsc_line(3, skew="none")
        code, stdout, stderr = self.validate_smp(
            "x86_64", make_smp_output("x86_64", corrected + others + smp.format("offset")), 4, True)
        self.assertEqual(code, 0, stderr)
        self.assertIn("tsc=offset", stdout)
        adjusted = corrected.replace("result=offset", "result=adjusted").replace("skew_test=software", "skew_test=tsc")
        code, _, stderr = self.validate_smp(
            "x86_64", make_smp_output("x86_64", adjusted + others + smp.format("adjusted")), 4, True)
        self.assertEqual(code, 0, stderr)
        broken = {
            "undetected": (tsc_line(1, skew="software") + others, "sync"),
            "knob absent": (tsc_line(1) + tsc_line(2) + tsc_line(3), "sync"),
            "knob did not run": (corrected.replace("skew_test=software", "skew_test=none") + others, "offset"),
            "residual too large": (corrected.replace("residual=-279", "residual=-5000") + others, "offset"),
            "summary disagrees": (corrected + others, "sync"),
            "other cpu corrected": (corrected + tsc_line(2, result="offset", skew="none", offset=-90_000, residual=3)
                                    + tsc_line(3, skew="none"), "offset"),
        }
        for name, (lines, summary) in broken.items():
            with self.subTest(name=name):
                code, _, stderr = self.validate_smp(
                    "x86_64", make_smp_output("x86_64", lines + smp.format(summary)), 4, True)
                self.assertEqual(code, 14, name)
                self.assertIn("TSC synchronization", stderr)
        # Without the knob the same corrected CPU fails: QEMU vCPUs share one counter.
        code, _, _ = self.validate_smp("x86_64", make_smp_output("x86_64", corrected + others + smp.format("offset")), 4)
        self.assertEqual(code, 14)

    def test_tsc_field_is_optional_on_shared_counter_profiles(self) -> None:
        for arch in ("aarch64", "rv64"):
            line = "OK_SMP scope=hardware cpus=2 online=2 ap_start=psci ipi=pass"
            with self.subTest(arch=arch):
                code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, line), 2)
                self.assertEqual(code, 0, stderr)
                self.assertNotIn("tsc=", stdout)
                code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, line + " tsc=sync"), 2)
                self.assertEqual(code, 0, stderr)
                self.assertIn("tsc=sync", stdout)
                for value in ("bogus", "unsynced"):
                    code, _, _ = self.validate_smp(arch, make_smp_output(arch, f"{line} tsc={value}"), 2)
                    self.assertEqual(code, 14)

    def test_smp_profiles_reject_partial_bringup_or_failed_ipi(self) -> None:
        rejected = (
            "OK_SMP scope=hardware cpus=2 online=1 ap_start=sipi ipi=pass",
            "OK_SMP scope=hardware cpus=1 online=1 ap_start=sipi ipi=pass",
            "OK_SMP scope=hardware cpus=2 online=2 ap_start=sipi ipi=fail",
            "OK_SMP scope=hardware cpus=2 online=2 ap_start=sipi",
            "OK_SMP scope=model cpus=2 online=2 ap_start=sipi ipi=pass",
            "OK_SMP scope=hardware cpus=1 online=1 ap_start=unsupported ipi=unsupported reason=no_ap_start",
        )
        for arch in qemu_test.SMP_QEMU_ARCHES:
            for line in rejected:
                with self.subTest(arch=arch, line=line):
                    code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, line, QEMU_TLB_LINES[arch]), 2)
                    self.assertEqual(code, 14)
                    self.assertIn("-smp 2", stderr)
                    self.assertNotIn("OK_QEMU_SMP_TEST", stdout)

    def test_hotplug_lines_are_checked_when_present(self) -> None:
        boot = "OK_SMP_HOTPLUG_BOOT scope=hardware cpu=1 stop=pass parked_ipi=pass restart=pass ipi=pass"
        cycles = "OK_SMP_HOTPLUG scope=hardware cycles=12 failures=0 cpu=3"
        for arch in qemu_test.SMP_QEMU_ARCHES:
            line = "OK_SMP scope=hardware cpus=4 online=4 ap_start=psci ipi=pass"
            if arch in qemu_test.TSC_SYNC_QEMU_ARCHES:
                line = tsc_lines(3) + line + " tsc=sync"
            base = make_smp_output(arch, line, QEMU_TLB_LINES[arch])
            with self.subTest(arch=arch, case="absent"):
                code, stdout, stderr = self.validate_smp(arch, base, 4)
                self.assertEqual(code, 0, stderr)
                self.assertNotIn("hotplug", stdout)
            with self.subTest(arch=arch, case="both"):
                code, stdout, stderr = self.validate_smp(arch, base + boot + "\n" + cycles + "\n", 4)
                self.assertEqual(code, 0, stderr)
                self.assertIn("hotplug_boot=pass hotplug_cycles=12", stdout)
            with self.subTest(arch=arch, case="repeated"):
                # The real shape: every interrupt report repeats the line, the
                # first at runtime start before any cycle; the last decides.
                repeated = "\n".join((cycles.replace("cycles=12", "cycles=0"),
                                       cycles.replace("cycles=12", "cycles=5"), cycles, cycles))
                code, stdout, stderr = self.validate_smp(arch, base + boot + "\n" + repeated + "\n", 4)
                self.assertEqual(code, 0, stderr)
                self.assertIn("hotplug_boot=pass hotplug_cycles=12", stdout)
            rejected = (
                boot.replace("restart=pass", "restart=fail"),
                boot.replace("ipi=pass", "ipi=fail"),
                boot.replace("parked_ipi=pass", "parked_ipi=fail"),
                boot.replace(" stop=pass", ""),
                boot.replace("cpu=1", "cpu=2"),
                boot.replace("scope=hardware", "scope=model"),
                boot + "\n" + boot,
                cycles.replace("cycles=12", "cycles=0"),
                cycles.replace("failures=0", "failures=1"),
                cycles.replace("cpu=3", "cpu=0"),
                cycles.replace("cpu=3", "cpu=4"),
                cycles.replace(" failures=0", ""),
                # Only the last report counts, and counters never go back.
                cycles + "\n" + cycles.replace("cycles=12", "cycles=0"),
                cycles.replace("failures=0", "failures=1") + "\n" + cycles,
                cycles + "\n" + cycles.replace("cycles=12", "cycles=13").replace("cpu=3", "cpu=2"),
                cycles + "\n" + cycles.replace("scope=hardware", "scope=model"),
            )
            for extra in rejected:
                with self.subTest(arch=arch, extra=extra):
                    code, stdout, stderr = self.validate_smp(arch, base + extra + "\n", 4)
                    self.assertEqual(code, 14)
                    self.assertIn("CPU hotplug for -smp 4", stderr)
                    self.assertNotIn("OK_QEMU_SMP_TEST", stdout)
        # A UP profile never stops a CPU.
        honest = "OK_SMP scope=hardware cpus=2 online=1 ap_start=unsupported ipi=unsupported reason=no_ap_start"
        code, _, stderr = self.validate_smp("mips", make_smp_output("mips", honest) + boot + "\n", 2)
        self.assertEqual(code, 14)
        self.assertIn("starts no secondary CPU", stderr)

    def test_summary_records_hotplug_fields(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.bin"
            kernel.write_bytes(b"ok")
            output = make_smp_output("rv64", "OK_SMP scope=hardware cpus=2 online=2 ap_start=clint-msip ipi=pass",
                                     QEMU_TLB_LINES["rv64"])
            output += "OK_SMP_HOTPLUG_BOOT scope=hardware cpu=1 stop=pass parked_ipi=pass restart=pass ipi=pass\n"
            qemu_test.write_summary(kernel, "rv64", output, 0, 0, 2)
            summary = (kernel.parent / "qemu-test-summary.txt").read_text(encoding="utf-8").splitlines()
        self.assertIn("smp.hotplug_boot.restart=pass", summary)
        self.assertIn("smp.hotplug_boot.cpu=1", summary)
        self.assertFalse(any(line.startswith("smp.hotplug.") for line in summary))

    def test_smp_run_without_hardware_marker_names_the_marker(self) -> None:
        code, _, stderr = self.validate_smp("x86_64", make_smp_output("x86_64", None), 2)
        self.assertEqual(code, 14)
        self.assertIn("did not report OK_SMP scope=hardware for -smp 2", stderr)

    def test_up_profiles_must_report_up_honestly(self) -> None:
        up_arches = [arch for arch in qemu_test.BOOTABLE_QEMU_ARCHES if arch not in qemu_test.SMP_QEMU_ARCHES]
        self.assertEqual(len(up_arches), 7 - len(qemu_test.SMP32_QEMU_ARCHES))
        honest = "OK_SMP scope=hardware cpus=2 online=1 ap_start=unsupported ipi=unsupported reason=no_ap_start"
        claimed = (
            "OK_SMP scope=hardware cpus=2 online=2 ap_start=psci ipi=pass",
            "OK_SMP scope=hardware cpus=2 online=1 ap_start=sbi ipi=unsupported reason=no_ap_start",
            "OK_SMP scope=model cpus=1 online=1 ap_start=unsupported ipi=unsupported reason=no_ap_start",
        )
        for arch in up_arches:
            with self.subTest(arch=arch):
                code, stdout, stderr = self.validate_smp(arch, make_smp_output(arch, honest), 2)
                self.assertEqual(code, 0, stderr)
                self.assertIn(f"OK_QEMU_SMP_TEST arch={arch} smp=2", stdout)
                self.assertIn("reason=no_ap_start", stdout)
                self.assertNotIn("tlb_asid", stdout)
            for line in claimed:
                with self.subTest(arch=arch, line=line):
                    code, _, _ = self.validate_smp(arch, make_smp_output(arch, line), 2)
                    self.assertEqual(code, 14)

    def test_summary_records_cpu_count_and_both_smp_scopes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.bin"
            kernel.write_bytes(b"ok")
            output = make_smp_output("aarch64", "OK_SMP scope=hardware cpus=2 online=2 ap_start=psci ipi=pass",
                                     QEMU_TLB_LINES["aarch64"])
            qemu_test.write_summary(kernel, "aarch64", output, 0, 0, 2)
            summary = (kernel.parent / "qemu-test-summary.txt").read_text(encoding="utf-8").splitlines()
        self.assertIn("smp.cpus=2", summary)
        self.assertIn("marker.OK_SMP_TLB=present", summary)
        self.assertIn("smp.tlb.asid=16", summary)
        self.assertIn("smp.tlb.pcid=off", summary)
        self.assertIn("marker.OK_SMP=present", summary)
        self.assertIn("scopes.OK_SMP=model,hardware", summary)
        self.assertIn("marker.OK_SMP_HARDWARE=present", summary)
        self.assertIn("smp.hardware.online=2", summary)
        self.assertIn("smp.hardware.ap_start=psci", summary)

    def test_summary_defaults_to_one_cpu_without_hardware_smp(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "kernel.bin"
            kernel.write_bytes(b"ok")
            qemu_test.write_summary(kernel, "x86_64", make_smp_output("x86_64", None, None), 0, 0)
            summary = (kernel.parent / "qemu-test-summary.txt").read_text(encoding="utf-8").splitlines()
        self.assertIn("smp.cpus=1", summary)
        self.assertIn("scope.OK_SMP=model", summary)
        self.assertIn("scopes.OK_SMP=model", summary)
        self.assertIn("scopes.OK_IRQ=absent", summary)
        self.assertIn("marker.OK_SMP_HARDWARE=missing", summary)
        self.assertIn("marker.OK_SMP_TLB=missing", summary)
        self.assertFalse(any(line.startswith(("smp.hardware.", "smp.tlb.")) for line in summary))

    def test_default_qemu_command_matches_single_cpu_builder(self) -> None:
        for arch in qemu_test.BOOTABLE_QEMU_ARCHES:
            for display in ("none", "sdl"):
                for debug_exit in (False, True):
                    with self.subTest(arch=arch, display=display, debug_exit=debug_exit):
                        args = (arch, systoolchain_qemu(arch), Path("kernel.bin"), display, debug_exit,
                                Path("disk.img"))
                        expected = single_cpu_qemu_command(*args)
                        self.assertEqual(qemu_test.qemu_command(*args), expected)
                        self.assertEqual(qemu_test.qemu_command(*args, 1), expected)
                        self.assertNotIn("-smp", expected)

    def test_qemu_command_appends_smp_only_above_one_cpu(self) -> None:
        for arch in qemu_test.BOOTABLE_QEMU_ARCHES:
            with self.subTest(arch=arch):
                args = (arch, systoolchain_qemu(arch), Path("kernel.bin"), "none", arch in ("i386", "x86_64"),
                        Path("disk.img"))
                command = qemu_test.qemu_command(*args, 4)
                model = ["-cpu", "max"] if arch == "i386" else []
                self.assertEqual(command, single_cpu_qemu_command(*args) + model + ["-smp", "4"])

    def test_qemu_command_rejects_unsupported_cpu_counts(self) -> None:
        for cpus in (0, -1, qemu_test.MAX_QEMU_CPUS + 1):
            with self.subTest(cpus=cpus), self.assertRaises(qemu_test.QemuConfigurationError):
                qemu_test.qemu_command("x86_64", systoolchain_qemu("x86_64"), Path("kernel.bin"), "none", True,
                                       Path("disk.img"), cpus)

    def test_smp_cli_option_accepts_one_through_eight(self) -> None:
        self.assertEqual(qemu_test.smp_cpu_count("1"), 1)
        self.assertEqual(qemu_test.smp_cpu_count("8"), 8)
        for value in ("0", "9", "two"):
            with self.subTest(value=value), self.assertRaises(qemu_test.argparse.ArgumentTypeError):
                qemu_test.smp_cpu_count(value)

    def test_qemu_command_uses_explicit_systoolchain_executable(self) -> None:
        qemu = systoolchain_qemu("x86_64")
        command = qemu_test.qemu_command(
            "x86_64", qemu, Path("kernel.bin"), "none", True, Path("disk.img")
        )
        self.assertEqual(command[0], str(qemu))

    def test_qemu_command_attaches_real_virtio_disk_image(self) -> None:
        command = qemu_test.qemu_command(
            "x86_64", systoolchain_qemu("x86_64"), Path("kernel.bin"), "none", True, Path("disk.img")
        )
        self.assertIn("-drive", command)
        self.assertIn("file=disk.img,format=raw,if=none,id=fsdisk", command)
        self.assertIn("-device", command)
        self.assertIn("virtio-blk-pci,drive=fsdisk", command)
        self.assertIn("ramfb", command)

    def test_qemu_command_attaches_ramfb_and_input_for_virt_targets(self) -> None:
        command = qemu_test.qemu_command(
            "arm32", systoolchain_qemu("arm32"), Path("kernel.bin"), "none", False, Path("disk.img")
        )
        self.assertIn("ramfb", command)
        self.assertIn("virtio-keyboard-device", command)
        self.assertIn("virtio-mouse-device", command)

    def test_qemu_command_boots_new_system_targets_with_kernel_loader(self) -> None:
        arches = ("loongarch64", "mips", "mips64", "ppc")
        for arch in arches:
            with self.subTest(arch=arch):
                command = qemu_test.qemu_command(
                    arch, systoolchain_qemu(arch), Path("kernel.bin"), "none", False, Path("disk.img")
                )
                self.assertIn("-kernel", command)
                self.assertIn("kernel.bin", command)
                self.assertIn("virtio-blk-pci,drive=fsdisk", command)
                if arch == "mips64":
                    self.assertIn("MIPS64R2-generic", command)

    def test_mips_window_display_uses_serial_console_instead_of_guest_vga(self) -> None:
        command = qemu_test.qemu_command(
            "mips", systoolchain_qemu("mips"), Path("kernel.bin"), "sdl", False, Path("disk.img")
        )
        self.assertIn("vc:80Cx24C", command)
        self.assertIn("stdio", command)
        self.assertNotIn("ramfb", command)
        self.assertEqual(command[command.index("-vga") + 1], "none")

    def test_mips64_window_display_uses_serial_console_instead_of_ramfb(self) -> None:
        command = qemu_test.qemu_command(
            "mips64", systoolchain_qemu("mips64"), Path("kernel.bin"), "sdl", False, Path("disk.img")
        )
        self.assertIn("vc:80Cx24C", command)
        self.assertIn("stdio", command)
        self.assertNotIn("ramfb", command)
        self.assertEqual(command[command.index("-vga") + 1], "none")

    def test_ppc_window_display_uses_serial_console(self) -> None:
        command = qemu_test.qemu_command(
            "ppc", systoolchain_qemu("ppc"), Path("kernel.bin"), "sdl", False, Path("disk.img")
        )
        self.assertIn("vc:80Cx24C", command)
        self.assertIn("stdio", command)
        self.assertNotIn("ramfb", command)


if __name__ == "__main__":
    unittest.main()
