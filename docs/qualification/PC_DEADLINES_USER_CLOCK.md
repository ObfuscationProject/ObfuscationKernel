# PC deadline timers and Linux user clocks

## Operation counts to check

The baseline is the supplied 2026-12-29 release run of 968292c4 on the
TCG PC, max CPU, one vCPU and icount. Virtual ns approximate instructions
only while the CPU runs. The after column is an estimate for the same build
and workload, before allowing for separate entry-path work.

| Operation | Before | After to check |
| --- | ---: | ---: |
| `sleep_100us` | 9,989,581 virtual ns | 135,000–200,000 virtual ns including the 100,000 ns wait |
| `clock`, warmed musl monotonic | 33,903 instructions | 90–160 on eligible x86_64, zero traps |
| `clock_sys`, explicit trap | 33,907 instructions | about 34,000–36,000, one trap |
| TSC reference polling per complete attempt | about 200 million instructions | zero polling with a trusted ratio or hypervisor rate, about 20 million otherwise |
| LAPIC calibration once per boot | zero on UP, about 10 million on SMP | about 2 million when available |
| PC quiet idle or one runnable user with no other obligations | about 100 timer interrupts/s per CPU | zero reloads and zero steady timer interrupts |
| Runnable competitor on the same CPU | about 100 timer interrupts/s | at most one 10 ms slice per uninterrupted turn, earlier for a nearer timer |
| One wake of a busy remote owner | no immediate IPI, up to about 10 million more busy instructions awaiting a tick | one reschedule request, order of tens of thousands of instructions for a trap and dispatch, plus contention |

The sleep range allows roughly one to three ordinary entry costs around
the requested delay. HLT can advance virtual time without executing
instructions. For the fast clock, count two divisions, one ordered counter
read and two sequence samples plus field loads, range checks, libc and the
benchmark loop. The hosted x86_64 object had 67 instructions on the
ordinary monotonic path through the first return, excluding the libc
caller. On 32-bit machines two 64-step division loops replace
external compiler helpers. Expect a few thousand instructions there.
An ineligible counter or libc without a lookup retains the ordinary call.
There is no measured post-change guest result here.

## Timers and wakeups

The original estimates above predate the [joined syscall measurements](SYSCALL_RETURN.md).
Within an unlocked turn a managed PC user shot survives syscall traps.
Each repeat publishes user entry. A work post, a changed target or limit,
expiry or the end of the turn invalidates reuse. Relative limits do not
restart with each syscall. Verify countdown and watchdog behavior on both
the boot CPU and a secondary.

[Interrupts](../modules/interrupts.md#i386-and-x86_64) describes the
hardware arms. [Scheduler](../modules/scheduler.md#publication-and-return-ordering)
describes queue publication. The PC boot lines `OK_TSC` and `OK_TIMER`
give source, Hz and estimated local measurement error in ppm. Unknown
means the source supplies no accuracy bound. The LAPIC measurement adds
its own uncertainty to that of the reference. A CPUID 0x16 value alone
does not establish TSC frequency. It must agree with the PIT measurement.

A delayed VM resumes against the absolute deadline. Reprogramming and
delivery latency can add lateness. An early interrupt cannot complete
an unexpired sleep. A finite local wait has a second route for a lost
interrupt. The PIT-only machine has no independent timer in this design.
If its only edge disappears after HLT it needs another interrupt. Repeated
loss of all wake sources cannot be recovered by a halted CPU. Known
counter resets or rate changes still require `invalidate_clock()`. A VM
pause with a stopped guest counter also stops elapsed guest time.

## User mapping

The native Linux loader inserts AT_SYSINFO_EHDR (33) for an eligible
image. Two shared frames occupy the third and second pages below
`execution::user_end`. The last page stays available for signal return.
The first clock page is a native-endian ET_DYN image with an RX load,
a dynamic table, SysV hash and versioned functions. Its text is kernel
project code compiled specifically for copying. The second page is R
and contains no kernel pointers. Both pages are filled before publication.
The kernel retains the writer alias for the data. User VM replacement,
removal, resizing and permission changes reject the reserved range.
Fork retains the same frames. Translation retirement precedes release.
Malta EntryLo has no execute-inhibit bit on these CPU profiles. Both
frames are still read-only to user mode there.

The data layout is private to the paired code. All fields are native
32-bit words. It starts with sequence and disabled, then low/high pairs
for origin, frequency, elapsed seconds, elapsed nanoseconds, conversion
remainder, wall offset seconds and wall offset nanoseconds, then wall-valid.
Odd or changed sequence, invalid clock, unsupported id, ambiguous delta
or overflow returns -ENOSYS before writing the result. Readers accept
CLOCK_MONOTONIC and, with a valid offset, CLOCK_REALTIME. A successful
software realtime setting publishes the offset at the same monotonic
sample under the realtime lock. Failed setters leave it alone.
musl 1.2.5 implements settimeofday through clock_settime. Its adjtime
uses adjtimex, which this kernel does not implement. A refused adjustment
leaves both clocks unchanged. A future slew implementation must disable
the helper or publish its projection as well.

| Profiles | Counter and condition | Function names and symbol version |
| --- | --- | --- |
| x86_64 | User RDTSC with SSE2 fences, invariant or QEMU TCG, only CPU 0 started | __vdso_clock_gettime, LINUX_2.6 |
| i386 | Same checks | __vdso_clock_gettime64 and __vdso_clock_gettime, LINUX_2.6 |
| aarch64 | CNTVCT_EL0, enabled on each CPU | __kernel_clock_gettime, LINUX_2.6.39 |
| arm32 | Virtual counter enabled and within the physical counter bracket on the zero-offset board | __vdso_clock_gettime64 and __vdso_clock_gettime, LINUX_2.6 |
| rv64, rv32 | TIME, high/low/high on rv32 | __vdso_clock_gettime, LINUX_4.15 |
| loongarch64 | Stable counter | __vdso_clock_gettime, LINUX_5.10 |
| mips | Malta r2 RDHWR 2 with HWREna readback | __vdso_clock_gettime64 and __vdso_clock_gettime, LINUX_2.6 |
| mips64 | Same Count source | __vdso_clock_gettime, LINUX_2.6 |
| ppc | Time base, upper/lower/upper | __kernel_clock_gettime64 and __kernel_clock_gettime, LINUX_2.6.15 |

The two-symbol profiles offer time64 and legacy results. The ARM32 musl
workaround looks for both. musl 1.2.5 disables the RISC-V clock lookup
and has no PPC clock lookup. Direct callers can resolve the helpers there.
On x86 SMP the ordinary call applies CPU-specific TSC correction and the
shared monotonic floor. An offline AP can restart, so eligibility uses
the started mask. Malta refreshes the base and fractional remainder on
kernel samples. Count still requires sampling before a whole missed wrap.

## Checks

- Hosted `scripts/test_irq_wait_time.py` checks timer counts, port writes,
  catch-up, backup, AP checks, CPUID selection and calibration rejection.
  `scripts/test_wait_park_race.py` includes busy wake, dropped delivery,
  duplicate delivery and idle placement. `scripts/test_tsc_sync.py` covers
  the existing offset and adjustment decisions.
- Hosted `scripts/test_clock_counter.py` checks conversion, symbols, auxv,
  shared frame ownership and map permissions. On Linux x86_64 it also
  resolves and calls a copied helper from RX memory with read-only data.
  `scripts/test_realtime_clock.py` checks the real setter against the page.
- Run `scripts/test_idle_timer_cross.py --toolchain-root ...` with the ten
  toolchains. Check the linked clock text too, especially local branches,
  literal addressing, size and absence of runtime helpers.
- Boot the standalone kernel and OS SDK consumer. Test PIC, I/O APIC,
  no LAPIC, UP and SMP, skew injection, AP stop/restart, paused guests,
  an earlier remote deadline, short and long sleeps, lone busy loops,
  competing loops and wake-to-run time. Check drift, lost-edge recovery,
  IRQ counts, polled devices, timer signals, clock changes and shutdown.
- On every profile inspect auxv and mappings before and after fork/exec,
  compare each supported clock with syscall brackets, test fallback and
  attempted writes and remaps, and verify the counter instruction in user
  mode. Include 32-bit carries, time64, migration, Malta wrap and setter
  races. Rerun the paired Linux benchmark on the original configuration.
