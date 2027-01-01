#!/usr/bin/env python3
"""Build a static probe and compare two x86_64 guests. No network or KVM.

The environment names the inputs: OK_BENCH_OS, an ObfuscationOS checkout;
OK_BENCH_TOOLS, the bin directory of the x86_64-elf toolchain; OK_BENCH_MUSL,
musl-1.2.5.tar.gz; OK_BENCH_LINUX, the Linux image."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
import bios_image

HERE = Path(__file__).resolve().parent
OS, BIN, ARCHIVE, LINUX = (Path(os.environ.get(f"OK_BENCH_{name}", f"set-OK_BENCH_{name}"))
                           for name in ("OS", "TOOLS", "MUSL", "LINUX"))


def cases(array):
    body = (HERE / "bench.c").read_text().split(f"struct test {array}[] = {{", 1)[1].split("};", 1)[0]
    return dict(re.findall(r'\{"(\w+)", \w+, (\d+)\}', body))


CASES = cases("tests")
COMMON = cases("common")
ROW = re.compile(r"OKBENCH name=(\w+) status=(ok|unsupported|error) ops=(\d+) runs=5 "
                 r"median_ns=(\d+) min_ns=(\d+) max_ns=(\d+) errno=(\d+)")


def verify(path, digest):
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError(f"unexpected digest for {path}")


def tool(name):
    return BIN / ("x86_64-elf-" + name)


def build_musl(work):
    verify(ARCHIVE, "a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4")
    subprocess.run(["tar", "-xzf", ARCHIVE], cwd=work, check=True)
    with (work / "musl.log").open("wb") as log:
        for command in [
            ["./configure", "--target=x86_64-elf", "--disable-shared", "--disable-wrapper", "--prefix=/usr",
             f"CC={tool('gcc')}", f"AR={tool('ar')}", f"RANLIB={tool('ranlib')}", "CFLAGS=-m64 -mno-red-zone -O2"],
            ["make", "-j2"], ["make", "-j2", "install", f"DESTDIR={work / 'musl'}"]
        ]:
            subprocess.run(command, cwd=work / "musl-1.2.5", stdout=log, stderr=subprocess.STDOUT, check=True)
    return work / "musl/usr"


def build(work, musl, trace=False):
    lib = musl / "lib"
    program = work / "init"
    builtin = subprocess.check_output([tool("gcc"), "-print-file-name=include"], text=True).strip()
    subprocess.run([tool("gcc"), "-O2", "-Wall", "-Wextra", "-Werror", "-mno-red-zone", "-fno-pie",
                    "-fno-stack-protector", "-nostdinc", "-isystem", musl / "include", "-isystem", builtin, "-nostdlib", "-static",
                    "-Wl,-T," + str(OS / "tests/musl/bootstrap.ld"), "-Wl,--defsym,USER_BASE=0x40000000",
                    "-Wl,-z,max-page-size=4096,-z,noexecstack", "-s", lib / "crt1.o", lib / "crti.o",
                    *(["-DOK_BENCH_TRACE"] if trace else []), HERE / "bench.c", "-Wl,--start-group", lib / "libc.a", "-lgcc", "-Wl,--end-group",
                    lib / "crtn.o", "-o", program], cwd=work, check=True)
    elf = bytearray(program.read_bytes())
    if elf[:7] != b"\x7fELF\x02\x01\x01" or elf[16:20] != b"\x02\0\x3e\0":
        raise ValueError("expected x86_64 ET_EXEC")
    elf[7] = 3  # The native loader selects the Linux personality from EI_OSABI.
    program.write_bytes(elf)
    return bytes(elf)


def common_files(work, prefix):
    lib = prefix / "lib"
    loader = work / "ld-musl-x86_64.so.1"
    subprocess.run([tool("strip"), "-o", loader, lib / "libc.so"], check=True)
    files = [(name, 0o40755, b"") for name in ("proc", "work/src", "work/src/include", "work/src/include/project", "lib")]
    files.extend([("work/src/include/project/header", 0o100644, b"x"), ("lib/" + loader.name, 0o100755, loader.read_bytes())])
    for name in ("static", "dynamic"):
        flags = (["-static", "-Wl,-T," + str(OS / "tests/musl/bootstrap.ld"), "-Wl,--defsym,USER_BASE=0x40000000"]
                 if name == "static" else ["-Wl,-Ttext-segment=0x40000000,--dynamic-linker=/lib/" + loader.name])
        program = work / name
        subprocess.run([tool("gcc"), "-O2", "-mno-red-zone", "-fno-pie", "-nostdlib", "-no-pie",
                        "-Wl,-z,max-page-size=4096,-z,noexecstack", "-s", *flags,
                        lib / "crt1.o", lib / "crti.o", HERE / "child.c",
                        lib / ("libc.a" if name == "static" else "libc.so"), "-lgcc", lib / "crtn.o",
                        "-o", program], cwd=work, check=True)
        elf = bytearray(program.read_bytes())
        elf[7] = 3
        program.write_bytes(elf)
        files.append((name, 0o100755, bytes(elf)))
    return files


def initramfs(elf, selection, files=()):
    archive = bytearray()
    records = [("dev", 0o40755, b"", 0, 0), ("dev/console", 0o20600, b"", 5, 1),
               ("work", 0o40755, b"", 0, 0), ("selection", 0o100644, selection, 0, 0),
               ("init", 0o100755, elf, 0, 0), *((name, mode, data, 0, 0) for name, mode, data in files),
               ("TRAILER!!!", 0, b"", 0, 0)]
    for ino, (name, mode, data, major, minor) in enumerate(records, 1):
        fields = (ino, mode, 0, 0, 1, 0, len(data), 0, 0, major, minor, len(name)+1, 0)
        archive += b"070701" + b"".join(b"%08x" % field for field in fields)
        archive += name.encode() + b"\0"
        archive += bytes(-len(archive) % 4)
        archive += data
        archive += bytes(-len(archive) % 4)
    return archive


def boot_archive(elf, selection, files=()):
    blob = bytearray(struct.pack("<4sIII", b"OKAR", 1, 3 + len(files), 0))
    for name, mode, data in [(b"/work", 0o40755, b""), (b"/selection", 0o100644, selection),
                             (b"/init", 0o100755, elf), *((b"/" + name.encode(), mode, data) for name, mode, data in files)]:
        blob += struct.pack("<4I", len(name), len(data), mode, 0) + name + data
        blob += bytes(-len(blob) % 8)
    return blob


def link_sdk(work, sdk, devfs=False):
    spec = json.loads((sdk / "manifest.json").read_text())
    if spec["arch"] != "x86_64" or spec["triple"] != "x86_64-elf":
        raise ValueError("use an x86_64 kernel SDK")
    (work / "entropy.bin").write_bytes(os.urandom(4096))
    (work / "archive.inc").write_text('.incbin "boot.okar"\n')
    flags = ["-D" + define for define in spec["defines"]]
    if devfs:
        flags.append("-DOK_BENCH_DEVFS")
    boot = OS / "modules/boot"
    for source in (boot / "archive.cpp", HERE / "fixture.cpp", boot / "archive.S"):
        options = spec["asflags"] if source.suffix == ".S" else ["-std=c++23", "-O2", *spec["cxxflags"]]
        subprocess.run([tool("g++"), *options, *flags, "-I", sdk / "include", "-I", work,
                        '-DOK_BOOT_ARCHIVE_INCLUDE="archive.inc"', "-c", source, "-o", source.name + ".o"],
                       cwd=work, check=True)
    subprocess.run([tool("g++"), *spec["ldflags"], "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none,-z,max-page-size=4096",
                    "-Wl,-T," + str(sdk / "boot/linker.ld"), "archive.cpp.o", "archive.S.o", "fixture.cpp.o",
                    "-Wl,--start-group,--whole-archive", sdk / "lib/libokernel_boot.a", "-Wl,--no-whole-archive",
                    sdk / "lib/libokernel.a", "-lgcc", "-Wl,--end-group", "-o", "kernel.elf"], cwd=work, check=True)
    subprocess.run([tool("objcopy"), "-O", "binary", "kernel.elf", "payload"], cwd=work, check=True)
    sector = (sdk / "boot/boot16.bin").read_bytes()
    payload = (work / "payload").read_bytes()
    capacity = spec["bios_payload_bytes"]
    if bios_image.capacity(sector) != capacity:
        raise ValueError("invalid BIOS sector or payload extent")
    (work / "kernel.bin").write_bytes(bios_image.assemble(sector, payload))
    return spec["mode"]


def commands(args):
    common = [str(args.qemu), "-machine", "pc", "-cpu", args.cpu, "-smp", str(args.cpus),
              "-m", str(args.memory), "-display", "none", "-vga", "none", "-nic", "none",
              "-no-reboot", "-monitor", "none", "-serial", "stdio"]
    if args.mode == "icount":
        common += ["-accel", "tcg,thread=single", "-icount", "shift=0,align=off,sleep=off"]
    else:
        common += ["-accel", "tcg,thread=multi"]
    return {"ok": common + ["-drive", "file=kernel.bin,format=raw,if=ide,snapshot=on", "-boot", "c"],
            "linux": common + ["-kernel", str(LINUX), "-initrd", "init.cpio", "-append",
                               "console=ttyS0,115200 quiet loglevel=3 rdinit=/init rootfstype=tmpfs nokaslr"]}


def guest(work, name, command, timeout):
    log = work / (name + ".log")
    end = time.monotonic() + timeout
    output = bytearray()
    with log.open("wb") as stream, subprocess.Popen(command, cwd=work, stdin=subprocess.DEVNULL,
                                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        try:
            while time.monotonic() < end:
                if not select.select([proc.stdout], [], [], max(0, end - time.monotonic()))[0]:
                    break
                block = os.read(proc.stdout.fileno(), 8192)
                if not block:
                    break
                stream.write(block)
                stream.flush()
                output += block
                if b"OKBENCH_DONE" in output:
                    return output.decode(errors="replace")
        finally:
            proc.kill()
    raise RuntimeError(f"{name} missing completion marker, see {log}")


def parse(output, selection):
    suite = COMMON if selection == "common" else CASES
    expected = list(suite) if selection in ("all", "common") else [selection]
    rows = {}
    for line in output.splitlines():
        if "OKBENCH " not in line:
            continue
        match = ROW.fullmatch(line[line.index("OKBENCH "):])
        if not match:
            raise ValueError("invalid benchmark line " + line)
        name, status, count, median, low, high, error = match.groups()
        if name in rows or suite.get(name) != count:
            raise ValueError("unexpected case or iteration count " + name)
        if status == "ok":
            if error != "0" or not 0 < int(low) <= int(median) <= int(high):
                raise ValueError("invalid timing " + name)
            rows[name] = tuple(int(value) / int(count) for value in (median, low, high))
        else:
            if "0" == error or any(int(x) for x in (median, low, high)):
                raise ValueError("invalid failure " + name)
            rows[name] = f"{status} ({error})"
    if list(rows) != expected:
        raise ValueError(f"expected {expected}, got {list(rows)}")
    return rows


def counted(path, rows):
    batches = path.read_text().split("case\n")
    if batches.pop(0) or len(batches) != len(rows):
        raise ValueError("unexpected number of traced cases")
    for (name, result), batch in zip(rows.items(), batches):
        if isinstance(result, str):
            continue
        counts = [int(value) for value in batch.splitlines()]
        if len(counts) != 6 or min(counts) <= 0:
            raise ValueError("invalid trace for " + name)
        values = sorted(count / int(COMMON[name]) for count in counts[1:])
        rows[name] = values[2], values[0], values[-1]


def table(mode, left, right):
    unit = "virtual ns/op (approximate guest instructions while busy)" if mode == "icount" else "guest ns/op"
    if mode == "count":
        unit = "guest instruction callbacks/op"
    lines = [f"Median [min, max] in {unit}", "", "| Case | ObfuscationKernel | Linux | OK/Linux |",
             "|---|---:|---:|---:|"]

    def cell(value):
        if isinstance(value, str):
            return value
        return "%.2f [%.2f, %.2f]" % value

    for name, a in left.items():
        b = right[name]
        ratio = "—" if isinstance(a, str) or isinstance(b, str) else f"{a[0]/b[0]:.2f}"
        lines.append(f"| {name} | {cell(a)} | {cell(b)} | {ratio} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", required=True, type=Path, help="fresh directory under TMPDIR")
    parser.add_argument("--sdk", type=Path)
    parser.add_argument("--musl", type=Path, help="reuse installed x86_64 musl prefix (contains lib and include)")
    parser.add_argument("--qemu", type=Path, default=BIN / "qemu-system-x86_64")
    parser.add_argument("--cpu", default="max")
    parser.add_argument("--memory", type=int, default=512, help="MiB")
    parser.add_argument("--cpus", type=int, choices=range(1, 17), default=1)
    parser.add_argument("--mode", choices=["time", "icount"], default="time")
    parser.add_argument("--case", choices=["all", "common", *CASES], default="all")
    parser.add_argument("--shared-musl", type=Path, help="installed prefix with libc.so and libc.a for --case common")
    parser.add_argument("--plugin", type=Path, help="QEMU 8.2 count plugin for single-CPU common icount runs")
    parser.add_argument("--timeout", type=int, default=180, help="seconds per guest")
    parser.add_argument("--build-only", action="store_true", help="stop after static ELF and archives")
    parser.add_argument("--prepare-only", action="store_true", help="also link SDK, do not boot")
    args = parser.parse_args()
    if not args.build_only and not args.sdk:
        parser.error("--sdk is required unless --build-only")
    if args.case == "common" and not args.shared_musl:
        parser.error("--case common requires --shared-musl")
    if args.plugin and (args.case != "common" or args.mode != "icount" or args.cpus != 1):
        parser.error("the count plugin requires --case common --mode icount --cpus 1")
    work = args.output.resolve()
    if not os.environ.get("TMPDIR") or not work.is_relative_to(Path(os.environ["TMPDIR"]).resolve()):
        parser.error("use a new directory under TMPDIR")
    work.mkdir(mode=0o700, parents=True)
    elf = build(work, args.musl.resolve() if args.musl else build_musl(work), args.plugin is not None)
    files = common_files(work, args.shared_musl.resolve()) if args.case == "common" else ()
    selection = args.case.encode()
    (work / "init.cpio").write_bytes(initramfs(elf, selection, files))
    if args.case == "common":
        files.append(("dev", 0o40755, b""))
    (work / "boot.okar").write_bytes(boot_archive(elf, selection, files))
    print(work / "init")
    if args.build_only:
        return
    verify(LINUX, "ed8f0dbdbefe3994093937f5ee934818ae902b88cb0b6bc423811c10d55b87b0")
    sdk_mode = link_sdk(work, args.sdk.resolve(), args.case == "common")
    pair = commands(args)
    if args.plugin:
        for name, command in pair.items():
            command.extend(["-plugin", f"{args.plugin.resolve()},out={name}.counts"])
    (work / "commands.json").write_text(json.dumps(pair, indent=2) + "\n")
    if args.prepare_only:
        return
    results = {name: parse(guest(work, name, command, args.timeout), args.case) for name, command in pair.items()}
    if args.plugin:
        for name, rows in results.items():
            counted(work / (name + ".counts"), rows)
    report = (f"# x86_64 {args.mode} comparison\n\n"
              f"ObfuscationKernel {sdk_mode} and {LINUX.name}, TCG pc, {args.cpu}, "
              f"{args.cpus} vCPU(s), {args.memory} MiB, RAM files and loopback.\n\n"
              f"Shared init SHA-256 `{hashlib.sha256(elf).hexdigest()}`\n\n"
              + table("count" if args.plugin else args.mode, results["ok"], results["linux"]))
    (work / "comparison.md").write_text(report)
    print(report)


if __name__ == "__main__":
    main()
