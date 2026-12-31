"""Hosted checks for packaging and comparison. Never start an emulator."""

import os
import struct
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace
import unittest

import run


class Archives(unittest.TestCase):
    def test_shared_program(self):
        program = b"\x7fELF\x00\xffabc"
        selection = b"poll16"
        files = [("lib", 0o40755, b""), ("lib/loader", 0o100755, b"shared")]
        cpio = run.initramfs(program, selection, files)
        pos = 0
        linux = {}
        while pos < len(cpio):
            self.assertEqual(cpio[pos:pos+6], b"070701")
            fields = [int(cpio[i:i+8], 16) for i in range(pos+6, pos+110, 8)]
            pos += 110
            size, namesize = fields[6], fields[11]
            self.assertEqual(cpio[pos+namesize-1], 0)
            name = "/" + cpio[pos:pos+namesize-1].decode()
            pos = (pos + namesize + 3) & ~3
            if name == "/dev/console":
                self.assertEqual((fields[1], fields[9], fields[10]), (0o20600, 5, 1))
            linux[name] = fields[1], cpio[pos:pos+size]
            pos = (pos + size + 3) & ~3
        self.assertEqual(pos, len(cpio))
        self.assertEqual(list(linux)[-1], "/TRAILER!!!")
        self.assertIn("/dev/console", linux)

        archive = run.boot_archive(program, selection, files)
        self.assertEqual(struct.unpack_from("<4sIII", archive), (b"OKAR", 1, 5, 0))
        pos = 16
        native = {}
        for _ in range(5):
            namesize, size, mode, reserved = struct.unpack_from("<4I", archive, pos)
            self.assertEqual(reserved, 0)
            pos += 16
            name = archive[pos:pos+namesize].decode()
            pos += namesize
            native[name] = mode, archive[pos:pos+size]
            pos += size
            end = (pos + 7) & ~7
            self.assertFalse(any(archive[pos:end]))
            pos = end
        self.assertEqual(pos, len(archive))
        self.assertEqual(native, {"/init": (0o100755, program), "/selection": (0o100644, selection),
                                  "/work": (0o40755, b""), "/lib": (0o40755, b""),
                                  "/lib/loader": (0o100755, b"shared")})
        self.assertEqual(native, {name: linux[name] for name in native})


class Comparison(unittest.TestCase):
    good = "OKBENCH name=getpid status=ok ops=128 runs=5 median_ns=256 min_ns=128 max_ns=512 errno=0"
    missing = "OKBENCH name=getpid status=unsupported ops=128 runs=5 median_ns=0 min_ns=0 max_ns=0 errno=38"

    def test_serial_completion(self):
        with tempfile.TemporaryDirectory(dir=os.environ["TMPDIR"]) as scratch:
            work = Path(scratch)
            command = [sys.executable, "-B", "-c", "print(" + repr(self.good) + ")"]
            with self.assertRaises(RuntimeError):
                run.guest(work, "truncated", command, 5)
            command[-1] += "\nprint('OKBENCH_DONE')"
            output = run.guest(work, "complete", command, 5)
            self.assertEqual(output, (work / "complete.log").read_text())
            self.assertEqual(run.parse(output, "getpid")["getpid"], (2, 1, 4))

    def test_same_virtual_hardware(self):
        for mode in ["time", "icount"]:
            args = SimpleNamespace(qemu="emulator", cpus=3, cpu="max", memory=768, mode=mode)
            pair = run.commands(args)
            common = pair["ok"][:pair["ok"].index("-drive")]
            self.assertEqual(common, pair["linux"][:pair["linux"].index("-kernel")])
            for option, value in [("-cpu", "max"), ("-smp", "3"), ("-m", "768")]:
                self.assertEqual(common[common.index(option) + 1], value)
            self.assertIn(str(run.LINUX), pair["linux"])
            self.assertIn("rdinit=/init", pair["linux"][-1])
            self.assertEqual("-icount" in common, mode == "icount")
            if mode == "icount":
                self.assertIn("tcg,thread=single", common)
                self.assertIn("shift=0,align=off,sleep=off", common)
            else:
                self.assertIn("tcg,thread=multi", common)

    def test_units_and_status(self):
        first = run.parse("boot\r\n" + self.good + "\r\nOKBENCH_DONE", "getpid")
        second = run.parse(self.good.replace("median_ns=256", "median_ns=128"), "getpid")
        self.assertEqual(first, {"getpid": (2, 1, 4)})
        self.assertIn("2.00 [1.00, 4.00] | 1.00 [1.00, 4.00] | 2.00 |", run.table("time", first, second))
        for status in ["unsupported", "error"]:
            failed = run.parse(self.missing.replace("unsupported", status), "getpid")
            self.assertIn(status + " (38) | — |", run.table("icount", first, failed))

    def test_counted(self):
        with tempfile.TemporaryDirectory(dir=os.environ["TMPDIR"]) as scratch:
            trace = Path(scratch) / "ok.counts"
            rows = {"getpid": (0, 0, 0), "queue_cycle": "unsupported (95)"}
            trace.write_text("case\n1\n128\n256\n512\n384\n640\ncase\n")
            run.counted(trace, rows)
            self.assertEqual(rows, {"getpid": (3, 1, 5), "queue_cycle": "unsupported (95)"})
            for bad in ["", "case\n1\ncase\n", trace.read_text().replace("512", "0")]:
                trace.write_text(bad)
                with self.assertRaises(ValueError):
                    run.counted(trace, rows)

    def test_reject_bad_results(self):
        for value in ["", self.good + "\n" + self.good, self.good.replace("128 runs", "64 runs"),
                      self.good.replace("min_ns=128", "min_ns=300"), self.good.replace("errno=0", "errno=5"),
                      self.missing.replace("min_ns=0", "min_ns=1"), self.good + " extra"]:
            with self.subTest(value=value), self.assertRaises(ValueError):
                run.parse(value, "getpid")
        with self.assertRaises(ValueError):
            run.parse(self.good, "all")
        with self.assertRaises(ValueError):
            run.parse(self.good, "gettid")
        self.assertEqual(len(run.CASES), 40)
        self.assertEqual(run.CASES["getpid_pair"], run.CASES["getpid"])
        self.assertEqual(int(run.CASES["getpid_pair"]) % 2, 0)


if __name__ == "__main__":
    unittest.main()
