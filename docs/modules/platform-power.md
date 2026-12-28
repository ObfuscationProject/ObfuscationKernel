# Platform power-off and reset

The final action of a clean shutdown (`ok::arch::terminal_power_action`, after
the shutdown coordinator sealed storage; `docs/qualification/SHUTDOWN_COORDINATOR.md`)
is a platform power-off or reset on all ten profiles. Each profile's backend
is selected at compile time (`TerminalBackend<Architecture>` in
`src/arch/terminal_power.cpp`, static dispatch, no virtual interface); the
control it drives is discovered once at boot from the firmware description
the boot handoff kept (`src/arch/platform_power.cpp`), before translation
changes, other CPUs or user code. When discovery finds nothing, PREPARE
refuses POWEROFF or REBOOT with EOPNOTSUPP before anything changes, and HALT
still holds the CPU (the former `CpuHoldBackend` behaviour).

| Profile | Board | Description | Power-off | Reset |
| --- | --- | --- | --- | --- |
| i386, x86_64 | pc | ACPI: RSDP, RSDT/XSDT, FADT, DSDT (`boot::parse_acpi_power`) | PM1a (and PM1b) control: SLP_TYP from `\_S5_`, SLP_EN; a hardware-reduced FADT's sleep control register | the FADT reset register when RESET_REG_SUP is set, else the 8042 reset pulse |
| aarch64, arm32 | virt | FDT `/psci` (PSCI 0.2+, method hvc or smc), PSCI_VERSION checked at boot | PSCI SYSTEM_OFF (0x84000008) | PSCI SYSTEM_RESET (0x84000009) |
| rv64, rv32 | virt (`-bios none`, M-mode, no SBI) | FDT `syscon-poweroff` / `syscon-reboot` → regmap `sifive,test` | 0x5555 to the test finisher | 0x7777 to the test finisher |
| loongarch64 | virt | FDT `syscon-poweroff` / `syscon-reboot` → regmap the ACPI GED registers | SLP_TYP S5, SLP_EN (0x34) to sleep control | 0x42 to the reset register |
| mips, mips64 | malta | the board itself (no firmware description): bus-0 scan for the PIIX4 PM function (8086:7113, function 3) behind the GT-64120 | PMBA programmed to I/O 0x1000 and enabled, then SUS_EN with SUS_TYP 0 (soft off) to PMCNTRL | 0x42 to the FPGA SOFTRES register (0x1f000500) |
| ppc | ppce500 | FDT `gpio-poweroff` on `fsl,qoriq-gpio`, `fsl,*-guts` with `fsl,has-rstcr`, translated through the CCSR `ranges` | the GPIO line driven to its active level (direction, then data) | HRESET_REQ to GUTS RSTCR (+0xb0) |

Boot prints the result, for example
`OK_POWER_PLATFORM poweroff=syscon-poweroff reboot=syscon-reboot`, or
`poweroff=none reboot=none reason=...`; `scripts/qemu_test.py` requires the
listed controls on each profile's QEMU board.

FDT power discovery translates only the first `reg` address. At each bus,
empty `ranges` leave it unchanged and the first window containing that byte
wins. A window may end at the last address of the bus. The full-block and
conflict checks for RTC discovery do not change power control selection.

The x86_64 build policies `native_qemu_piix4_poweroff` and
`native_pc8042_reboot` keep their exact behaviour (PIIX4 PM by PCI discovery,
8042 only) and their SDK names when selected; the default is the ACPI path.

## SDK

The manifest names the compiled backend of each profile
(`terminal_poweroff_backend`, `terminal_reboot_backend`):

| Profile | Power-off | Reboot |
| --- | --- | --- |
| i386, x86_64 | `x86-acpi-pm1-s5-v1` | `x86-acpi-reset-8042-v1` |
| aarch64, arm32 | `arm-psci-system-off-v1` | `arm-psci-system-reset-v1` |
| rv64, rv32, loongarch64 | `fdt-syscon-poweroff-v1` | `fdt-syscon-reboot-v1` |
| mips, mips64 | `malta-piix4-pm-s5-v1` | `malta-fpga-softres-v1` |
| ppc | `e500-gpio-poweroff-v1` | `e500-guts-rstcr-v1` |

A name states the backend compiled in, not that a given machine has the
control: discovery decides that at boot. `ok/arch/terminal_power.hpp`,
`ok/boot/acpi.hpp` and `ok/boot/fdt.hpp` gained declarations, so the module
ABI moves to 91, restacked over linux-desktop-abi's 90 (`modules.md`).

## Ordering and locking

Discovery runs before `ok_kernel_entry`, single-threaded, and only reads:
FDT and ACPI parsing, the PSCI_VERSION call, Malta configuration reads. The
requests run in `terminal_dispatch` after interrupts were disabled, at the
coordinator's outer boundary. If either loss count is nonzero, CPU 0 prints
`abandoned_frames` and `abandoned_stages` before the terminal result.
The [network count](network.md) includes packets held for neighbour resolution,
discarded queued frames and unconfirmed TX owners at COMMIT. On success
storage is sealed. On failure CPU 0 reports clean=0 before dispatching the
same committed action once. A refusal before commitment
never reaches this backend. PCI configuration access on Malta and the optional
PIIX4 path takes the shared `pci_config` leaf lock. Requests write only the
discovered registers. A
request that returns (the firmware or board ignored it) leaves the CPU in the
terminal hold, as before.

## Evidence

- Hosted models (`scripts/test_platform_power.py`): synthetic ACPI tables
  (PM1 32-bit ports and X_ fields, RESET_REG_SUP, hardware-reduced sleep
  control, `\_S5_` encodings, refusals) and synthetic device trees (PSCI
  conduits, translated syscon registers, widths and masks, generated bus
  hierarchies checked against a 128-bit address model, e500 GPIO and
  GUTS, disabled nodes, refusals that leave the output unchanged); with
  `--toolchain-root`, the device trees QEMU 10.2 dumps for virt (aarch64,
  arm32, rv64, rv32, loongarch64) and ppce500.
- QEMU debug boots (`xmake test`): `OK_POWER_PLATFORM` with the board's
  controls on all ten profiles.
- ObfuscationOS `scripts/test_power_actions.py`: power-off makes QEMU exit by
  itself and reboot boots the same disk again, against this SDK.
