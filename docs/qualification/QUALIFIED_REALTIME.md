# Qualified epoch mechanisms and platform diagnostics

The shared SDK/module17 and native UAPI0.5.0 integration adds checked public
CLOCK_REALTIME reads. Its separate all-ten native/musl and fixed-date R3
qualification passed. See `PUBLIC_REALTIME.md` for the source capability and
remaining limits; privileged platform diagnostics alone are not user-mode evidence.
The following foundation history describes its earlier SDK15 scope; historical
evidence does not certify the new public candidate.

The original slice exported internal UNIX epoch mechanisms and retained-QEMU platform
diagnostics in SDK/module ABI15. Native UAPI0.4.0 was unchanged. It did not enable
public CLOCK_REALTIME, musl time/gettimeofday, maintained filesystem timestamps,
or Linux stat. Native runtime clock adapters were monotonic-only. The internal
legacy time/gettimeofday and ID-0 model alias had boot-relative semantics;
the public candidate deliberately migrates these paths to the checked provider.

For the existing monotonic adapters, nonnull `clock_getres` output requires a
successful monotonic sample before encoding resolution. Both Linux and native
paths return EIO without user-buffer writes when the counter is uninitialized or
invalidated. NULL `clock_getres` remains a clock-identity-only check in both paths:
clock1 succeeds even while unavailable, unsupported identities fail EINVAL, and
no counter read or user copy occurs. The foundation alone did not enable
realtime clock0; the public candidate supplies its separate checked provider.

`ok/time/epoch.hpp` checks Gregorian calendars in years1..9999 using UTC and POSIX
seconds, with no hosted library, floating-point conversion or guessed century.
Second60 is rejected. The internal value uses signed64 seconds and normalized
nanoseconds. Addition splits elapsed nanoseconds before adding seconds and checks
the carry, preserving negative epochs and avoiding full-epoch nanosecond overflow.

`EpochAnchor` is noncopyable and has uninitialized, unavailable, ready and
invalidated states. Its first initialization attempt is terminal: success is
idempotent without rebasing, failure remains unavailable. A source read is
bracketed by samples from the same nonzero monotonic generation and must complete
within100ms. It anchors the sampled source at the trailing monotonic sample and
records the acquisition span and source resolution. Accuracy remains explicitly
unknown; nanosecond interpolation does not imply nanosecond UTC accuracy.
Backwards samples, changed generations or arithmetic exhaustion invalidate the
anchor. A caller cannot revive it with reinitialization.

`ok/arch/clock.hpp` now exposes a boot-generation sample and explicit terminal
`invalidate_clock()`. Initialization failure is preserved. Counter sampling
overflow invalidates the clock; initialization never restarts it. Known platform
reset, suspend, restore or frequency changes must call invalidation before that
transition. This interface does not discover those events automatically, and no
new suspend/migration implementation is supplied. `clock_status()` and realtime
information/initialization queries cannot report a ready anchor after known
clock invalidation.

The existing narrow-counter limitation remains: MIPS CP0 Count must be sampled
at least once per32-bit wrap. Multiple unseen wraps cannot be detected by a
generation token or converter. There is no arbitrary stopped-VM, physical
hardware or SMP claim. All calls remain serialized on the boot CPU; access is
qualified for the retained platform's mapped device addresses, including the
early boot diagnostic context. There is no virtual service on this selected path.

## Selected source readers

| Profiles | Source and behavior |
| --- | --- |
| arm32, aarch64 | Plain ARM PL031 at0x09010000. Check PrimeCell identity, ignoring the documented PID2 revision nibble; check the enabled counter before/after a32-bit DR read. Report unsigned epoch seconds at one-second source resolution. |
| rv32, rv64 | Goldfish RTC at0x00101000. Read LOW then its latched HIGH using32-bit little-endian MMIO and device fences; split the unsigned64 nanosecond epoch. |
| loongarch64 | The virt FDT identifies the LS7A TOY block. Enable the calendar if necessary and check two complete year and calendar samples. |
| i386, x86_64 | MC146818 at ports 0x70/0x71 (`read_mc146818`), after boot discovery found the PC's clock: the ACPI FADT names the century's CMOS byte (CENTURY) and may say there is no CMOS clock, which is a refusal. Without a century register or without ACPI, the window below. |
| mips, mips64 | The same reader at Malta's ISA ports. The board has no firmware description and so no century register: a two-digit year is one of 1970..2069. |
| ppc | The ppce500 FDT identifies a PT7C4338 at `0x68` on MPC I2C. QEMU models it with a DS1338. Its two-digit year represents 2000..2099. |

### The LS7A and DS1338

The board contracts follow QEMU 10.2.0's [LoongArch virt](https://www.qemu.org/docs/master/system/loongarch/virt.html)
and [ppce500](https://www.qemu.org/docs/master/system/ppc/ppce500.html) machines.
The device descriptions are in `hw/loongarch/virt-fdt-build.c`,
`hw/loongarch/virt.c` and `hw/ppc/e500.c`. The register behavior follows
`hw/rtc/ls7a_rtc.c`, `hw/i2c/mpc_i2c.c` and `hw/rtc/ds1338.c`.
Both readers return UTC at one-second resolution.

On these two boards `discover_realtime_source` uses the qualified boot FDT
from the EFI configuration table (virt) or ePAPR r3 (ppce500). It requires
one enabled matching device with enabled ancestors, translates the complete
register extent through bus `ranges` and checks the supervisor mapping before
MMIO. Missing, malformed or ambiguous descriptions have no fixed-address
fallback. Discovery reads the clock once for its boot line and publishes
nothing: the one-shot anchor is acquired where the other boards acquire it.
Calling `read_epoch_source` before discovery refuses without touching the device.

At each bus with nonempty `ranges`, one window must cover the entire block.
Every window touching even one byte of the block must agree on its mapping.
Reordering windows cannot select a different clock. The last byte of the
register block and both sides of each overlapping window must fit their
respective address cells. Empty `ranges` preserve the address only if the
whole block fits the parent bus.

Discovery refuses a clock if its MMIO block overlaps any translatable
`reg` block of another enabled device in the same tree. It compares physical
addresses and excludes the register owner's ancestors and descendants.
For the DS1338 the owner is the I2C controller. Firmware must still identify
devices correctly. An absent or untranslatable peer cannot reveal a conflict.

- The `loongson,ls7a-rtc` node supplies a word-aligned `reg` in the virt I/O
  window (normally `0x100d0100`, length `0x100`). Direct `-kernel` boot
  leaves the LS7A calendar disabled. The kernel sets
  only TOYEN and EO (bits 11 and 8) in RTCCTRL at offset `0x40`, preserving
  other bits, and checks the readback. Ordered little-endian 32-bit reads
  pair the year since 1900 at `0x30` with the calendar at `0x2c`, ignoring
  the low fractional nibble. The controls must still be enabled after
  every pair, even on a retry. An all-ones control, 64 mismatched pairs, an impossible
  date or a year outside 1970..9999 leaves the source unavailable.
- The ppce500 tree calls the device `pericom,pt7c4338`. QEMU instantiates
  a DS1338 behind `fsl-i2c`. The child's `reg` must be its seven-bit slave
  address `0x68`. The parent's `reg` normally translates to `0xfe0003000`
  in the 1 MiB CCSR mapping at physical `0xfe0000000`. Only after this
  check does the kernel form the 32-bit effective address (`0xe0003000`).
  The kernel polls byte registers without interrupts, selects register zero,
  issues a repeated START and reads through the control byte. A busy bus,
  missing acknowledgement, arbitration loss or transfer timeout aborts
  acquisition. Two consecutive eight-byte snapshots must agree within
  eight attempts. A halt or oscillator stop flag in any snapshot aborts
  the read, even across a second change. The reader also rejects
  invalid BCD, invalid 12- or 24-hour time and impossible Gregorian dates.
  QEMU encodes the year relative to 2000 with no century bit. Its Sunday-first
  weekday provides a consistency check, but cannot establish a lost era.
  Launch with a UTC base within the board's range.

The boot line `OK_RTC_PLATFORM device=ls7a|ds1338 description=fdt available=1`
includes `epoch_seconds`. Discovery failure reports `device=none`. A missing
or rejected source reports `available=0 reason=...`. This line describes
only the diagnostic reading. The physical anchor remains uninitialized
until the first `initialize_realtime()` attempt. That attempt takes a fresh
reading between monotonic samples and retains its success or failure.

For example, a busy MPC I2C bus can clear between the two reads. With a
discovered DS1338, a valid calendar and a working monotonic clock, the
hosted model checks these outcomes.

| Diagnostic | I2C at first initialization | Physical anchor |
| --- | --- | --- |
| `available=0` | skipped | uninitialized |
| `available=1` | skipped | uninitialized |
| `available=0` | idle | ready |
| `available=1` | busy | unavailable |

Neither reader waits a second to observe a tick. These checks detect
reported stops and cannot detect a frozen calendar whose control bits
still say it runs.

In the paired OS, `modules/boot/storage.cpp` (`realtime_for_root`) first tries the
kernel clock. Only without a sample can it select the validated volume's
last-write time as a provisional software clock.

### The MC146818

The kernel waits for UIP to clear, reads seconds to year, register B and the
century, waits again and reads again; two equal readings are a snapshot, 64
unequal pairs a refusal, and each wait is bounded. Register B selects BCD or
binary and 12 or 24 hours. Refused, with no fallback: a divider held in reset
(an absent device reads all ones), register D without VRT (the contents were
lost), updates inhibited (SET), a digit that is not BCD, a field out of range,
a day the Gregorian month does not have, a date before 1970.

The century is never inferred from the build or from another clock:

1. The FADT's CENTURY, when it names a CMOS RAM byte (0x0e..0x7f), is read in
   the same snapshot and must hold 19..99. A register that holds anything else
   refuses the clock; the window does not replace it.
2. Otherwise 70..99 are 1970..1999 and 00..69 are 2000..2069.

`discover_realtime_source` runs from `kernel_main` with the power discovery,
while the ACPI tables are mapped, and prints
`OK_RTC_PLATFORM device=mc146818 century=acpi-fadt|window-1970-2069`. Until it
ran, these profiles refuse without a device access, as do hosted builds and SDK
programs that do not call it. The clock is taken as UTC: a PC whose firmware
clock keeps local time is off by its zone. `OK_REALTIME` reports `source=4` and,
on every profile with an RTC, `epoch_seconds`.

Evidence: the hosted model decodes 39,997 independent dates in the four
register formats, with and without a century, and turns the century at every
access of a reading (`scripts/test_realtime.py`); 12-hour and binary modes are
model evidence only, since QEMU's firmware selects BCD and 24 hours. In QEMU
10.2 (scope=hardware, emulated devices) i386, x86_64, mips and mips64 booted the
distribution image with `-rtc base=...,clock=vm` at 1970-01-02, two seconds
before 2000, 2024-02-29, 2040-03-01, 2069-12-31, 2070-01-02 and 2100-02-28, and
`epoch_seconds` was the base plus the seconds since QEMU started; on Malta the
last two read as 1970 and 2000, as the window says. No physical PC was tested.

Readers never write RTC calendar, trim or alarm registers. They have no
compiler-date, fixed-year, uptime or invalid-value fallback. The unsigned PL031
and Goldfish domains must not have wrapped; the first sample cannot infer a lost
era. PL031 and Goldfish still use the fixed addresses of the selected boards.

The launch must establish a UTC RTC base. Fixed UTC fixtures in tests are oracles,
not production provenance. Qualification uses `clock=vm` and continuous guest
execution. A one-time anchor does not follow subsequent host wall-clock changes
or suspended wall time. Clock resolution and unknown accuracy remain distinct.
PL031 revision matching follows Linux6.13.4 `drivers/rtc/rtc-pl031.c` amba ID
0x00041031/mask0x000fffff; Goldfish LOW/HIGH latching follows
`include/clocksource/timer-goldfish.h`.

## Validation and remaining gates

`scripts/test_realtime.py` compiles hosted tests at O0/O2. It supplies39,997 date
vectors from Python's independent datetime arithmetic, plus wide-integer elapsed
oracles, invalid calendars, register sequences, stopped/unsupported RTC inputs,
torn snapshots, acquisition timeout, generation loss, rollback and overflow.
`--sanitize` enables ASan/UBSan. In ptrace-restricted environments LSan requires
`ASAN_OPTIONS=detect_leaks=0`; report this explicitly, without claiming leak
validation. The original counter tests are retained separately.

The hosted register models cover LS7A enable and readback, MPC I2C
transfers and failures, latched and torn rollovers, stop indications
during retries, leap days and the signed 32-bit seconds boundary.
LS7A also crosses the unsigned 32-bit boundary in 2106.
`scripts/test_platform_power.py` checks discovery with synthetic trees,
including relocated devices, disabled ancestors and invalid register spans.
It also compares generated bus hierarchies with a 128-bit interval model
before applying the board-specific mapping checks.
See [QEMU testing](../testing/qemu.md#boot-clocks) for guest acceptance.
The ppc legacy time call should report overflow in 2040 while the 64-bit
record still carries the date.

A small epoch model point is reachable through the standalone debug-kernel
test suite. It is still model coverage even when booted in QEMU.

The original OS `tools/test_realtime.py` snapshots one exact architecture/mode
SDK17, validates every member, links SDK libraries and boot object, and executes
the platform diagnostic. It never builds kernel source. Positive source cases
exercise1970 epoch zero,2024 leap day and2040 time64 dates, actual RTC and anchor
progress, idempotence and terminal known invalidation. All profiles also exercise
initialization before monotonic time and prove that the failed anchor never
retries. Unavailable profiles are reported as refusals, not positive RTC support.
The receipts pin QEMU, SDK, probe source, binary and output hashes. This is native
privileged platform execution, not userspace clock syscalls.

The paired OS probe and `tools/realtime_evidence.py` still expect unavailable
clocks on ppc and loongarch64. Their profile lists need updating before
using them to qualify these readers. The ppc fixtures must stay within
2000..2099 and account for its 32-bit legacy time.

The public candidate migrates the internal ID-0 alias and legacy compatibility
calls, retaining target-endian/time32 overflow and nonmutating copyout behavior.
Fresh native and musl public execution remains a separate gate from these
privileged diagnostic receipts. musl1.2.5 `time`/`gettimeofday`
ignore the error from CLOCK_REALTIME and therefore cannot be advertised on an
unavailable provider simply because the kernel returns an error. Writable
timestamp mutation/recovery policy and complete Linux stat metadata remain
separate gates. Preserve all ten Kernel and OS userland profiles throughout
those changes.
