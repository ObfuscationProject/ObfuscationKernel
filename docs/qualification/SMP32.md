# 32-bit secondary processors

## Configuration

Keep the default `--qemu_smp=1 --smp32=n` for a UP image. For an SMP
debug build configure xmake with `-a <arch> -m debug --qemu_smp=4`,
build `okernel_image` and use `scripts/qemu_test.py` with the same image
at `--smp 2` and `--smp 4`. For a distribution kernel `--smp32=y`
selects the same backend independently of the QEMU CPU count.

The kernel and all extensions must agree on `OK_ARCH_SMP_START`. Build
a fresh architecture/mode SDK and use its manifest flags and definitions
for every consumer. UP and SMP objects can have different lock layouts.
A kernel worktree changing exported headers needs the coordinated module
ABI bump at merge.

## Checks and scope

- A hardware boot reports discovered and online counts, launch method,
  IPI delivery, untagged translations, CPU 1 park and restart, and
  cross-CPU code synchronization. The debug module tests and RCU stress
  run on the same online set.
- `OK_SMP_USER` requires every secondary to enter a small user-mode read
  loop, take its local timer, retain a CPU-specific FP register value,
  then trap via a system call after CPU 0 replaces the backing page.
  The writer must observe a live remote translation window and drain it.
  A load in the break-before-make interval may fault and retry.
- For a missing CPU configure the debug build with
  `--qemu_smp=2 --smp_missing_test=y` and use the runner's `--smp 2 --missing-secondary`.
  The fixture withholds CPU 1's release while reporting that launch was
  accepted. Admission must expire, the published topology must contain
  only CPU 0, and one-CPU RCU stress must finish. This tests a silent
  target, distinct from a firmware error return or a late join.
- Hosted tests check models, source ordering and runner rejection paths.
  They supply no evidence of interrupt delivery or secondary execution.
  The guest read loop does not load an ELF or run the distribution.
  The park/restart check exercises the stop operation used by shutdown.
  It does not exercise end-to-end poweroff.

## Coverage

| Debug kernel | Startup path | One vCPU | Two vCPUs | Four vCPUs | CPU 1 withheld |
| --- | --- | --- | --- | --- | --- |
| i386 | INIT/SIPI, xAPIC | Pass | Pass | Pass | One online |
| rv32 | M-mode mailbox, CLINT MSIP | Pass | Pass | Pass | One online |
| arm32 | PSCI HVC, GICv2 | Pass | Pass | Pass | One online |

The one-vCPU column uses the SMP image with a single virtual processor.
The separate native execution probes cover UP builds. The multi-CPU runs
include the user test, code synchronization, hotplug, module service and
file races, and RCU stress. The three matching debug SDKs passed
ObfuscationOS manifest and compiler validation.

The runs do not measure UP performance or establish physical-board
support, external device IRQ distribution under a desktop workload, or
OS image integration.
