"""Exact producer poweroff policy admission; no SDK publication or execution."""
from pathlib import Path
import argparse
import importlib.util
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('poweroff_exporter', ROOT / 'tools/export_sdk.py')
exporter = importlib.util.module_from_spec(spec)
spec.loader.exec_module(exporter)
ARCHES = ('i386', 'x86_64', 'aarch64', 'arm32', 'rv64', 'rv32', 'loongarch64', 'mips', 'mips64', 'ppc')
POLICY = 'OK_NATIVE_QEMU_PIIX4_POWEROFF'


class TerminalPoweroffExportTests(unittest.TestCase):
    def test_platform_backend_names(self):
        # Every profile names its discovered platform backend; the names are stable SDK metadata.
        expected = {'i386': 'x86-acpi-pm1-s5-v1', 'x86_64': 'x86-acpi-pm1-s5-v1',
                    'aarch64': 'arm-psci-system-off-v1', 'arm32': 'arm-psci-system-off-v1',
                    'rv64': 'fdt-syscon-poweroff-v1', 'rv32': 'fdt-syscon-poweroff-v1',
                    'loongarch64': 'fdt-syscon-poweroff-v1', 'mips': 'malta-piix4-pm-s5-v1',
                    'mips64': 'malta-piix4-pm-s5-v1', 'ppc': 'e500-gpio-poweroff-v1'}
        self.assertEqual({arch: exporter.terminal_poweroff_backend(arch, []) for arch in ARCHES}, expected)

    def test_all_twenty_default_tuples_and_only_explicit_x86_64_enable(self):
        for arch in ARCHES:
            for mode in ('debug', 'release'):
                with self.subTest(arch=arch, mode=mode):
                    self.assertEqual(exporter.terminal_poweroff_backend(arch, []), exporter.PLATFORM_POWEROFF_BACKENDS[arch])
                    if arch == 'x86_64':
                        self.assertEqual(exporter.terminal_poweroff_backend(arch, [POLICY + '=1']), 'x86_64-qemu-piix4-pm-v1')
                    else:
                        with self.assertRaises(ValueError): exporter.terminal_poweroff_backend(arch, [POLICY + '=1'])

    def test_noncanonical_or_repeated_definition_is_refused(self):
        for definitions in ([POLICY], [POLICY + '=0'], [POLICY + '=01'], [POLICY + '=true'],
                            [POLICY + '=1', POLICY + '=1'], [POLICY + '(x)=1'], [' ' + POLICY + '=1'],
                            [POLICY + '+1'], [POLICY + '-1'], [POLICY + ' + 1']):
            with self.subTest(definitions=definitions), self.assertRaises(ValueError):
                exporter.terminal_poweroff_backend('x86_64', definitions)

    def test_hidden_compiler_and_assembler_overrides_are_refused(self):
        for flags in (['-D' + POLICY], ['-D' + POLICY + '=1'], ['-D ' + POLICY + '=0'], ['-U' + POLICY],
                      ['-Wp,-D' + POLICY + '=1'], ['-Wp,-U,' + POLICY],
                      ['-D', POLICY + '=1'], ['-U', POLICY], ['-D' + POLICY + '+1'],
                      ['-Wp,-D,' + POLICY + '+1']):
            for kind in ('cxxflags', 'asflags'):
                with self.subTest(flags=flags, kind=kind), self.assertRaises(ValueError):
                    exporter.terminal_poweroff_backend('x86_64', [], **{kind: flags})

    def test_policy_refusal_precedes_existing_sdk_mutation(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'sdk'
            output.mkdir()
            retained = output / 'manifest.json'
            retained.write_bytes(b'previous-sdk')
            args = argparse.Namespace(mode='release', define=[POLICY + '=0'], asflag=[], cxxflag=[],
                                      arch='x86_64', output=output)
            with self.assertRaisesRegex(ValueError, 'QEMU PIIX4 PM'): exporter.export(args)
            self.assertEqual(retained.read_bytes(), b'previous-sdk')
            self.assertEqual(sorted(path.name for path in Path(directory).iterdir()), ['sdk'])


if __name__ == '__main__': unittest.main()
