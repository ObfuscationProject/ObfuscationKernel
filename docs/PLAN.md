# ObfuscationKernel implementation plan

Status: active plan, written 2026-10-24 from the architecture review. The
long-term target and milestone gates stay in the ObfuscationOS
[workstation plan](../../ObfuscationOS/docs/plans/README.md); this document is
the kernel-side execution plan, organised as worktrees. The workspace-level
sequence and dependency graph are in the umbrella repository `PLAN.md`.

## Rules

1. One worktree per topic under `../wt/kernel-<topic>`, branch `feat/<topic>`,
   `refactor/<topic>` or `chore/<topic>`. Lifetime at most 4–6 weeks; merge
   before opening a successor.
2. A worktree that changes exported headers, the UAPI or the SDK manifest bumps
   `kernel_module_abi_version` once, at merge, and has a paired ObfuscationOS
   worktree that consumes the new SDK through `--kernel_sdk`.
3. Fast lane for every worktree: x86_64, arm32 (32-bit) and ppc (big-endian)
   with `xmake -b okernel && xmake test`. Before merge: all ten profiles plus
   `kernel-sdk` export and the paired OS consumer.
4. Receipts go to ObfuscationEvidence under `receipts/ObfuscationKernel@<sha>/<branch>/`.
   Per-slice notes go to `docs/qualification/`; subsystem documents under
   `docs/modules/` describe current behavior.
5. Tests move with code. Model tests keep their `scope=model` label; QEMU
   execution is `scope=hardware`; neither claims physical hardware.
6. Freestanding C++23, static dispatch for architecture/scheduler/hot paths,
   runtime virtual interfaces only at device/filesystem/module boundaries, the
   allocation contract in `DEVELOPMENT.md`.

## P0 (done on `chore/land-2026-10`)

- Landed five weeks of uncommitted work as ten subsystem commits; tag
  `sdk-abi74-uapi0.16`.
- CI resolves SysToolchain from its release archives (`build_from_source` is
  the fallback), caches the installed package per architecture, installs the
  QEMU runtime libraries, times jobs out after 90 minutes and exports the SDK
  artifact after `xmake test`.
- Arm kernel code is compiled with `-mstrict-align` (aarch64) and
  `-mno-unaligned-access` (arm32). It runs with the MMU off, where every data
  access is Device memory and an unaligned access faults; QEMU 8.2 tolerated
  that, the pinned QEMU 10.2.0 does not, and both profiles stopped at boot
  until the change. All ten profiles pass `xmake test` on the packaged QEMU.
- 87 per-slice notes moved to `docs/qualification/` with links rewritten; module
  ABI history moved to the end of `docs/modules/modules.md`; ten-profile userland
  statement fixed in `ARCHITECTURE.md`.

## P1: foundations

### WT1.1 `feat/mm-general` (critical path, XL, ABI → 75)

Scope
- Real memory map into `kernel_main` on all ten profiles: E820 (x86), FDT
  `/memory` and `/reserved-memory` (aarch64, arm32, rv64, rv32, loongarch64),
  board tables (Malta, ppce500). Reserve kernel image, boot stacks, page tables,
  firmware and device windows explicitly. Remove the synthetic 64 MiB fallback
  from product boots; keep it for hosted model tests only.
- `FrameAllocator` with runtime-sized metadata (bitmap or buddy over the
  discovered ranges), replacing the fixed 16,384-page table. Keep the
  owner/generation handle contract.
- Kernel object allocator (slab/size classes) under the allocation contract:
  fallible, accounted, with allocation contexts and per-owner charges.
- Process memory: per-process page charges and quotas replace the 16 address
  spaces / 128 pages / 4 MiB pool limits; copy-on-write fork with eager fallback
  kept behind a build option until COW passes all ten profiles.
- Page cache skeleton: page-sized file pages owned by the VFS node, used by
  shared file mappings in WT1.5/WT3.1 and by storage write-back in WT2.4.

Exit gate
- Ten native guests pass allocate / map / protect / pressure / fork tests
  without corrupting kernel or peer processes; the `posix-check` pressure phase
  runs against real quotas.
- No remaining fixed user pool constants in `include/ok/user` and `include/ok/memory`.

Paired OS worktree: `chore/sdk75-consumer`. Depends on: P0.

Status on `feat/mm-general` (ABI 75; paired OS worktree `chore/sdk75-consumer`):
- Boot memory on all ten profiles ([BOOT_MEMORY_MAP](qualification/BOOT_MEMORY_MAP.md)):
  E820, FDT, LoongArch UEFI system table → FDT, Malta PROM-sized board table;
  explicit image, boot stack/page-table, firmware, loader-table, page-zero and
  device-window reservations; `kernel_main` → `KernelConfig::physical_memory`;
  the synthetic 64 MiB map exists only in hosted builds.
- `FrameAllocator` metadata is runtime-sized (range table, bitmap, one
  `PageDescriptor` per frame) and carved from discovered RAM by `MemoryManager`;
  the owner/generation handle contract is kept. The `RuntimeFrameAllocator`
  scaffold folded into it.
- `SlabAllocator`: size classes 16..1024 plus contiguous large objects, page and
  per-owner byte charges, `boot`/`kernel`/`atomic` contexts with an atomic frame
  reserve, empty-page reclamation.
- The native page pool shares the kernel allocator (descriptor-held registry,
  object reserve, user quota); the 1024-frame pool and linker arenas are gone
  from kernel builds.
- Per-process charges: mapped user pages against each process's `RLIMIT_AS`,
  brk against `RLIMIT_DATA`, inherited by fork, kept by exec; native
  `getrlimit`/`prlimit64` ([PROCESS_MEMORY_QUOTAS](qualification/PROCESS_MEMORY_QUOTAS.md)).
- `fs::FilePageCache` skeleton owned by VFS nodes (`Node::page_cache()`).
- Copy-on-write fork is the default, with eager copies kept behind
  `--native_cow_fork=n` ([NATIVE_COW_FORK](qualification/NATIVE_COW_FORK.md)):
  fork shares private frames by reference with write withheld in parent and
  child records; user write faults and kernel `user_range` writes resolve by
  copying or, for the last owner, in place; every backend gains
  `execution::remap`.
- No fixed user memory pool remains
  ([NATIVE_TABLE_STORAGE](qualification/NATIVE_TABLE_STORAGE.md)): backends take
  translation tables from the page pool's object reserve and keep growable slot
  tables, a process's mapping records are contiguous runs bounded by the user
  window, shared memory files (SDK profile v3) keep their table, page indexes
  and ledger in object runs, and the software VM model moved to the kernel
  tests. The object reserve scales with discovered RAM (a sixteenth of the free
  frames, at least 256 pages, plus the runtime objects).
- Verification: `xmake test` on all ten profiles under the pinned QEMU 10.2.0
  (including a discovered-RAM frame/slab/page-cache test point); the paired OS
  distro boots natively on all ten with `qemu-distro --require-native`, whose
  `posix-check` pressure phase now runs against a lowered `RLIMIT_AS`
  (`OK_VM_QUOTA`), maps past the former 1024-record bound, and whose fork copy
  probe (`OK_VM_FORK_COPY`) passes in the default copy-on-write and the eager
  fallback builds alike, the former with `OK_NATIVE_COW` showing shared, copied
  and in-place resolved pages on every profile; hosted suites
  `test_boot_memory`, `test_physical_map`, `test_frame_allocator`, `test_slab`,
  `test_page_cache`, `test_native_page_pool`, `test_native_mapping_pages`,
  `test_mapping_view`, `test_native_vm`, `test_process_resources`.
Carried forward (outside the exit gate):
- WT1.1 stopped at fallible allocation. See [memory pressure](modules/memory-pressure.md)
  for later reclaim and the opt-in victim rule. Allocator synchronization
  follows in WT1.2 and WT2.1.
- `sched::max_processes` (64) bounds native processes; the remaining constants
  in `include/ok/user` are subsystem object capacities, not memory pools, and
  `include/ok/memory` keeps only the firmware input bound
  (`max_discovered_regions`).
- Shared memory files keep eager frames of their own; moving them onto
  `fs::FilePageCache` belongs with shared file mappings (WT1.5/WT3.1).

### WT1.2 `feat/irq-wait-time` (L, ABI)

Scope
- Interrupt controller drivers per profile: 8259/APIC, GICv2, PLIC, LoongArch
  EIOINTC, MIPS CP0/i8259 (Malta), MPIC (ppce500). Shared IRQ registration API
  in `include/ok/interrupt`.
- Virtio blk / net / input completion through interrupts; polling kept only as
  an explicit fallback.
- Wait queues connected to interrupt wakeups: `wait_registration` gains an IRQ
  source; bounded top halves, deferred work queue for parsing and callbacks.
- Calibrated monotonic and realtime clocks that advance while idle; POSIX
  timers and `setitimer`.

Exit gate: no polling loop remains in the kernel block/net/input paths on ten
profiles; clock drift test against QEMU wall time; timer interrupt latency
measured. Depends on WT1.1 (allocator for work items).

Scaffold (merged to main from `feat/irq-wait-time`) (hosted tests pass):
- `include/ok/interrupt/irq_chip.hpp`: `IrqChip` concept (initialize, configure,
  mask, unmask, acknowledge, end_of_interrupt), `ModelIrqChip`, `IrqRouter<Chip>`
  binding lines to dispatcher vectors; `InterruptDispatcher::dispatch_vector`.
- `include/ok/sched/wait_queue.hpp`: `WaitQueue<N>` over `WaitRegistration` with
  prepare / recheck / cancel / wake_one / wake_all and wake-source counters.
- `include/ok/time/clocksource.hpp`: `ClockSource` concept, `ModelClockSource`,
  `CalibratedClock<Source>` (nanoseconds without 128-bit arithmetic, deadlines).
- `tests/host/irq_wait_time_tests.cpp`, `scripts/test_irq_wait_time.py`.
Status on `feat/irq-wait-time` (opened 2026-10-29, Kernel issue #4; paired OS
worktree `feat/irq-wait-time`). Monotonic clocks are already counter-backed on
all ten profiles ([PLATFORM_CLOCKS](qualification/PLATFORM_CLOCKS.md)); the
kernel main loop (`src/core/kernel_main.cpp`) still polls network, userland,
console and input, device IRQs stay masked, and the OS virtio drivers spin on
their used rings with `VIRTQ_AVAIL_F_NO_INTERRUPT`. Slices, each validated on
the fast lane and then all ten profiles:
Slices 1–6 are done on all ten profiles
([PLATFORM_INTERRUPTS](qualification/PLATFORM_INTERRUPTS.md)): the console UART,
virtio block, net and RNG (paired OS worktree) and the kernel's virtio-mmio,
virtio-pci and PS/2 input complete through interrupts, from the root mount on.
The kernel loop serves the console, input and network event sources only
after their interrupt posted them, and waits record what woke them. Linux
processes have `ITIMER_REAL` and the `timer_create` family
([linux-timers](abi/linux-timers.md)). Gate evidence (slice 6): no device wait
is polled in a shell gate run (`OK_IRQ_COMPLETIONS`), the monotonic clock
drifts within 100 ppm of the host's on every profile (the PC TSC calibration
was 500–700 ppm off and is fixed), and timer interrupt latency is measured for
idle and user ticks (`OK_TIMER_LATENCY`).
Merge: the exported interrupt, wait, signal-record and timer declarations bump
the module ABI once to 78 (`docs/modules/modules.md`); the paired OS worktree
consumes SDK 78 and merges right after the kernel.
1. Interrupt core: kernel-mode IRQ entry with interrupts enabled only inside
   an idle wait, a per-architecture `PlatformIrqChip` selected at compile time
   behind `IrqChip`, a bounded top half that records the line, and a deferred
   work queue drained by the main loop. The main loop waits for an interrupt
   instead of spinning when no thread is runnable and no deadline is due.
2. Controllers: 8259 (i386, x86_64), GICv2 SPIs (aarch64, arm32), PLIC (rv64,
   rv32), EIOINTC with PCH-PIC (loongarch64), Malta i8259 behind the GT-64120
   (mips, mips64), MPIC (ppc), each with a QEMU probe that observes a real
   device interrupt.
3. Module boundary: an exported IRQ registration service (runtime selection,
   so a virtual boundary) and the paired OS virtio blk / net / rng / input
   drivers completing through it; polling only behind an explicit option.
4. Wait queues woken from IRQ sources: console input, network receive, block.
5. POSIX timers (`timer_create` family), `setitimer`/`getitimer`/`alarm`.
6. Gate evidence: no polling loop in the block/net/input paths on ten
   profiles, clock drift against QEMU wall time, timer interrupt latency.

### WT1.3 `refactor/ext4-layout` (M, header set changes)

Scope: consolidate the 102 `include/ok/fs` ext4/JBD2 headers into
`include/ok/fs/ext4/{layout,extent,dir,alloc,txn,journal,recovery,mount}.hpp`
with private `.inc` files under `src/fs/ext4/`. No behavior change. Appendix A
is the generated starting map. Tests under `tests/host/ext4_*` move with the
headers; hosted ext4 suites and the OS two-boot persistence test must produce
identical results. Can run in parallel with WT1.1; align the ABI bump at merge.

Folded (worktree `refactor/ext4-layout`, paired OS worktree `refactor/ext4-layout`):
- 85 slices are folded into the eight modules, layered by actual dependency
  `journal → layout → extent → alloc → dir → txn → recovery → mount` (Appendix A
  was cyclic); the 20 partials are in `include/ok/fs/ext4/detail/`, because they
  are template class bodies the OS compiles from the SDK. `include/ok/fs/ext4/README.md`
  maps every former header; the two SDK profile marker headers stay standalone.
  `docs/qualification/EXT4_MODULE_LAYOUT.md` records the equivalence checks.
- `src/`, tests, hosted runners, `tools/export_sdk.py` and the OS consumer use the
  module headers; `scripts/check_ext4_layout.py` enforces the layering.
Merge: `feat/mm-general` merged first at ABI 75, so this worktree merges main and
bumps the module ABI to 76; the paired OS worktree consumes SDK 76 and merges
right after the kernel.

### WT1.4 `refactor/user-runtime-split` (M)

Scope: split `src/user/runtime.cpp` (5,876 lines, 101 includes) into
`loader / entry / vm / wait / pty / net / signals` units; collapse the 30
per-architecture `native_signal_{delivery,frame,return}_<arch>.hpp` headers into
one `include/ok/arch/<arch>/signal.hpp` each; move the kernel-resident shell,
file manager and task manager to `src/rescue/`, built only with `kernel_gui`.
Appendix B and C list the files. No behavior change; release image size must
not grow.

Scaffold (merged to main from `refactor/user-runtime-split`):
- `src/apps/` moved to `src/rescue/` with `src/rescue/README.md`; `xmake.lua`
  and `tests/host/native_pty/xmake.lua` updated; headers stay under `include/ok/apps`.
- `src/user/README.md` unit map; `scripts/check_runtime_split.py` ratchet
  (5,876 lines / 101 includes) that fails when `runtime.cpp` grows.

Merged to main from `refactor/user-runtime-split` (tag `p1-user-runtime-split`):
- `runtime.cpp` and its 25 mid-namespace fragments are nine units under
  `src/user/runtime/` (`loader`, `vm`, `wait`, `futex`, `pipe`, `pty`, `net`,
  `signals`, `entry`) plus a 675-line `runtime.cpp`, sharing
  `src/user/runtime/private.hpp`; the map and rules are in `src/user/README.md`.
  Hosted tests compile the units as one translation unit through
  `tests/host/native_runtime_units.hpp`. The ratchet caps `runtime.cpp` at 675
  lines and rejects textual fragments and per-architecture signal pieces.
- The 32 per-architecture signal headers (frame, delivery, return and the MIPS/PPC
  context, readiness, gate and persistent state) are one
  `include/ok/arch/<arch>/signal.hpp` each for `i386`, `x86_64`, `aarch64`,
  `arm32`, `riscv` (rv32 and rv64), `loongarch64`, `mips`, `mips64` and `ppc`.
  This changes the exported header set but not the binary interface, and no
  ObfuscationOS source includes these headers. It merges at module ABI 74;
  the ABI 75 bump of `feat/mm-general` covers it and its ABI history entry
  names the move.
- Hosted runners compile `src/rescue` again (they still listed `src/apps`);
  69 runners pass instead of 58.
- `src/rescue` is compiled only with `kernel_gui` or in debug builds; other
  release builds link `src/rescue/disabled.cpp`, which keeps the interfaces
  (`Kernel` layout and SDK symbols are unchanged) and behaves as never opened.
- Release image `.text` (no `kernel_gui`) against the start of the worktree:
  aarch64 -91K, arm32 -92K, i386 -95K, loongarch64 -103K, mips -113K,
  mips64 -122K, ppc -137K, rv32 -86K, rv64 -76K, x86_64 -104K. The split alone
  grows `.text` by up to 16K (ppc +44K, mostly fill before the 64 KiB-aligned
  exception vectors) because code is no longer inlined across units; dropping
  the rescue applications more than offsets it. All ten release kernels boot to
  `status=ready`.
- Results and ObfuscationEvidence receipts:
  [qualification/USER_RUNTIME_SPLIT.md](qualification/USER_RUNTIME_SPLIT.md).

### P1 review issues (#5–#8)

Four worktrees answer the 2026-10-28 review of the P1 results; WT1.2 (#4) stays
its own worktree.
- `chore/hosted-runners` (#5): every `scripts/test_*.py` is classified and the
  runnable ones run in CI (`scripts/hosted_suite.py`, `xmake hosted-test`,
  `xmake native-probe`); [qualification/HOSTED_RUNNER_SUITE.md](qualification/HOSTED_RUNNER_SUITE.md).
- `fix/mips-signal-resume` (#8): resolved page faults publish MIPS captures; a
  refused handler frame ends only its process;
  [qualification/MIPS_SIGNAL_RESUME.md](qualification/MIPS_SIGNAL_RESUME.md).
- `fix/ext4-node-cache` (#7, paired OS `fix/ext4-node-cache`): both ext4
  providers evict unreachable nodes and the create/data scans are bounded by
  the filesystem; [qualification/EXT4_NODE_CACHE.md](qualification/EXT4_NODE_CACHE.md).
- `feat/linux-personality` (#6, paired OS `feat/linux-personality`): ARG_MAX
  exec arguments, `ENOEXEC` and `#!`, devfs, vfork and the routed Linux calls;
  [qualification/LINUX_PERSONALITY_LIMITS.md](qualification/LINUX_PERSONALITY_LIMITS.md).
Merge: the three smaller branches merge into `feat/linux-personality`, which
bumps the module ABI once to 77 for all four; the paired OS worktree consumes
SDK 77. Merge the kernel PRs in the order #5, #8, #7, #6, then the OS PRs.

## P2: platform and protocols

### WT2.1 `feat/smp-bringup` (XL)

AP start on x86_64 (SIPI), aarch64 (PSCI) and rv64 (SBI HSM) first; per-CPU
run queues in `BasicScheduler`; IPIs; TLB shootdown; lock ranks with debug
checking; per-CPU storage. Other profiles report UP honestly. Exit: 2–4 vCPU
concurrent filesystem/socket/fork stress on three profiles. Depends on WT1.1, WT1.2.

Status on `feat/smp-bringup` (paired OS worktree `feat/smp-bringup`; results
and limits in [SMP_BRINGUP](qualification/SMP_BRINGUP.md)):
- x86_64 starts APs with INIT-SIPI-SIPI (ACPI MADT), aarch64 with PSCI CPU_ON
  through the DT conduit (hvc or smc), rv64 by releasing parked harts through
  the CLINT MSIP. The rv64 kernel runs in machine mode with `-bios none`, so no
  SBI firmware exists: the plan's SBI HSM is an HSM-shaped start inside the
  kernel (`ap_start=clint-msip`). A CPU counts online only after it ran kernel
  code and reported its own hardware id; `OK_SMP scope=hardware` reports the
  result. The seven other profiles report UP; rv32, mips and mips64 park the
  extra CPUs their QEMU machines start.
- IPIs (xAPIC, GICv2 SGI, CLINT MSIP), per-CPU local timers and per-CPU
  execution state (GS_BASE with swapgs, TPIDR_EL1, tp); TLB shootdown waits for
  every CPU whose user window uses the changed translation root.
- Ranked spin locks with debug order checks (try_lock included); one big
  kernel lock serializes kernel work while user code runs on every online
  CPU; per-CPU run queues in `BasicScheduler` with placement and stealing;
  per-CPU entry stack leases; a CPU retiring a thread running elsewhere takes
  over its entry, and exec makes every refusable step before it evicts
  siblings.
- Exit gate met under QEMU 10.2.0 TCG: `scripts/test_smp_stress.py` (OS) passes
  three runs each with 2 and 4 vCPUs on x86_64, aarch64 and rv64, with user code
  on every CPU.
- Follow-up limits lifted: Linux identity/clock calls and ext4 regular-file
  I/O run as kernel sections without the big lock (description position
  locks, a cross-CPU ext4 operation gate, debug contract checks and
  `OK_SMP_KERNEL` overlap evidence in the OS gate); device lines route to any
  online CPU (GICv2, PLIC, x86_64 I/O APIC); futex user words are updated
  atomically (SDK `smp_atomic = 1`); x86 APs are admitted only after a
  verified TSC handshake; user TLB entries carry per-CPU ASIDs/PCIDs; secondary
  CPUs can be stopped and restarted (boot test point and the
  `smp_hotplug_test` knob). Module ABI 80. The final tree (kernel bf3c63c,
  OS 3ed4160) passes 28 of 28 kernel lanes and 51 of 51 OS gate runs (stress
  with sections at 1/2/4 vCPUs, hotplug, futex, sections-off and release
  arms); receipts in ObfuscationEvidence
  `receipts/ObfuscationKernel@bf3c63c/feat/smp-bringup/`.
Follow-up `feat/smp-scaling` (P2, packages WP0a-WP7c; spec and per-package
notes `docs/qualification/SMP_SCALING_WP*.md`): the native step and most
syscalls run without the big kernel lock under a ranked lock order
([locking](modules/locking.md)): selection and entry, blocking calls and
their wakeups, futex buckets, the signal calls under one signal gate, memory
mapping and copy-on-write faults, descriptors, the VFS namespace and
providers, pipes, AF_UNIX, PTYs, the console, UDP and TCP, getrandom, device
bottom halves and CPU hotplug, which userland drives through
`/sys/devices/system/cpu`. The kernel-section machinery is deleted and the
A/B build option is `smp_unlocked=n`. Module ABI 85 (planned as 84;
`feat/net-config` merged first with 84 and this branch restacked).
Carried forward: fork, clone, exec, exit, wait, setpgid, setsid, the
credential setters and the timer family still dispatch under the big lock;
I/O and memory-map calls of multi-threaded callers and file mappings fall
back to it; signal state is one global gate rather than per process; each
filesystem runs one operation at a time; x86 PCIDs and the `IA32_TSC_ADJUST`
path are unexercised under TCG; QEMU TCG evidence only.

### WT2.2 `feat/tty-jobctl` (L)

termios, N_TTY line discipline, controlling terminal and foreground process
group, SIGTTIN/SIGTTOU/SIGHUP, devpts-style PTY allocation on top of the existing
raw PTY pairs and console lease. Paired OS worktree `feat/getty-login`. Depends
on WT1.2.

Status: complete pending merge on `feat/tty-jobctl` (paired OS worktree
`feat/getty-login`). The contract the OS builds against is
[tty](modules/tty.md), where every section is landed; the per-slice log and
evidence classes are in [TTY_JOB_CONTROL](qualification/TTY_JOB_CONTROL.md).
Until S9a, existing `syscall.h` and `signal.h` lines, the profile markers,
the module ABI and UAPI 0.16.0 stayed unchanged, so the unmodified OS consumed
every intermediate SDK; native job-control constants live in
`ok/uapi/job_control.h`, which stays its own header. The console keeps its
raw-compatible termios default, raw `OK_SYS_PTY_PAIR` pairs keep the v1 hangup
contract, and the 8 PTY slots are shared with `/dev/ptmx`. Slices:
- S0: native PTY suites and the terminal SDK contract as hosted runners; the
  contract published.
- S1: termios values, the N_TTY template and generated Linux termios/ioctl
  codecs (no wiring).
- S2: stop/continue overlay and delivery; admission still refuses.
- S3: signal generation, native SIG_DFL/SIG_IGN, WUNTRACED/WCONTINUED waits,
  SIGCHLD stop reports, orphaned-group HUP+CONT.
- S4: the console as a terminal object with N_TTY and terminal-control
  dispatch; ISIG and SIGWINCH.
- S5: PTY slaves as terminals, open counts, PTY ioctls, ptmx hangup data rules.
- S6: `/dev/tty`, `/dev/console`, `/dev/ptmx` and `/dev/pts/N` in devfs and the
  terminal open path.
- S7: Linux PTY I/O and poll, EINTR/SA_RESTART on terminal waits, PTY VTIME.
- S8: SIGTTIN/SIGTTOU background gates, TOSTOP, every hangup, TIOCNOTTY.
- S9a: the seven terminal and job-control SDK markers (two new:
  `native_tty_profile`, `native_job_control_profile`), UAPI 0.17.0, the
  exporter validators and manifest keys, final docs.
- S9b: module ABI 81, since `feat/net-core` took 79 and `feat/smp-bringup`
  took 80 before this branch merged. Main (smp-bringup) is merged in, and
  the stop overlay also gates the per-CPU run queues.

Merge obligations: the S9a SDK is refused by the unmodified OS consumer
(console input profile and UAPI 0.17), so `feat/getty-login` lands the
matching `tools/kernel_sdk.py`, `tools/check_uapi.py` and SDK suite changes,
the okcrt/test UAPI 0.17 pins, the okcrt `sigaction()`/`signal()` with SIG_DFL
and SIG_IGN, the oksh/login SIGTTOU/SIGTTIN/SIGTSTP ignores and the devfs
`attach_terminals` seam, and consumes SDK 81. Receipts
(`hosted-tty`, `qemu-test-10`, `sdk-export-10`, `guest-tty-10`) are packaged
in ObfuscationEvidence at merge.

### WT2.3 `feat/net-core` (XL)

ICMP, neighbour cache, routing table, general TCP (retransmission, windows,
congestion control), IPv6 with neighbour discovery, socket readiness through the
generic wait queues. Keep packet parsing and checksums as constrained templates;
one virtual boundary per device queue. Paired OS worktree `feat/net-services`.
Depends on WT1.2.

Status on `feat/net-core` (opened 2026-10-31). The starting point is a static
peer link: the OS hands the kernel one local and one peer MAC/IPv4 pair, every
other frame is dropped, ARP is answered but never learned, there is no ICMP,
routing or IPv6, and the TCP core keeps one segment in flight. Slices, each
with hosted model tests and the ten-profile freestanding compile
(`scripts/test_net_core.py`), the protocol slices then on the fast lane and
all ten profiles:
1. Family-generic wire layer: an `AddressFamily` concept with IPv4 and IPv6
   traits, the IPv6 parser (extension headers skipped, fragments refused),
   generic UDP/TCP codecs, ICMPv4/ICMPv6 echo and error messages, neighbour
   discovery messages and options, Ethernet/ARP builders
   (`include/ok/net/ip.hpp`, `include/ok/net/icmp.hpp`).
2. Neighbour cache (RFC 4861 states, shared by ARP and ND, bounded pending
   packets) and a longest-prefix routing table per family.
3. Interface layer: ingress demultiplexing, ARP and ND replies, ICMP echo and
   errors, duplicate address detection and SLAAC from router advertisements,
   egress through route and neighbour resolution, behind one virtual
   `NetworkQueue` per device queue; replaces the static peer checks.
4. General TCP: a sliding window with several segments in flight, a
   retransmission queue, NewReno congestion control as a policy template,
   fast retransmit and recovery, out-of-order reassembly, zero-window probes.
5. IPv6 endpoints for TCP and UDP and `AF_INET6` sockets.
6. Socket readiness through `sched::WaitQueue` wakes instead of rescans.
7. Gate evidence with the paired OS worktree: ARP, ping, TCP and IPv6
   neighbour discovery against QEMU user networking on ten profiles.
All seven slices are done ([NET_CORE](qualification/NET_CORE.md)). The kernel
answers ARP, neighbour discovery and echo over both families, autoconfigures
IPv6, routes and resolves egress, runs a NewReno sliding-window TCP with
reassembly, offers `AF_INET6` datagram and stream sockets (IPv6-only
semantics) in both personalities, and wakes TCP stream and UDP receive
waiters through per-socket `sched::WaitQueue`s (`OK_NET_WAITS`).
Distributions can configure the interface (`network_interface`) and ask for
the kernel link probe (`network_probe`, `OK_NET_*` markers). Gate evidence:
the paired OS `net_probe` image passes the probe on all ten profiles under
QEMU against a scripted external peer (gateway ARP, IPv4 and IPv6 ping,
SLAAC, an 8 KiB TCP echo, also with ten percent TCP loss); QEMU's user
networking is not built into the pinned QEMU.
Merge: the exported headers bump the module ABI once to 79
(`docs/modules/modules.md`); the paired OS worktree `feat/net-services`
consumes SDK 79 and merges right after the kernel. `feat/smp-bringup` then
took 80, so `feat/tty-jobctl` takes 81.

Follow-up `net-socket-gaps` closes the open items:
- ICMP errors reach TCP connections and connected UDP sockets.
- Socket errors are reported once, including through `SO_ERROR`.
- poll/select work over TCP streams, which were ENOSYS before.
- A poll over sockets only sleeps on their wait queues.
- TCP getsockname/getpeername are implemented.

It bumps the module ABI to 82; its paired OS worktree consumes SDK 82 on
top of the ABI 81 OS consumer change set that `feat/getty-login` carries.

Follow-up `net-socketcall` (no ABI change) routes TCP through legacy
socketcall on i386, MIPS and PowerPC, adds stream sendto/recvfrom and binds an
unbound stream on connect; its paired OS fixture runs a socketcall program
in the guest on those three profiles.

Follow-up `net-socket-options` (exported stream and option headers, module
ABI 83) follows Linux `__inet_stream_connect`, so a failed
connect can be retried, and adds the common `SOL_SOCKET` options,
`TCP_NODELAY`, setsockopt and ENOPROTOOPT.

Follow-up `net-config` (module ABI 84; kernel `feat/smp-scaling`, which
also planned 84, merged second and restacked onto 85) makes a DHCP-acquired
address work: run-time IPv4 configuration of the interface with Linux's
devinet/FIB semantics, the Linux interface and routing ioctls on sockets,
UDP setsockopt with `SO_BROADCAST` and `SO_BINDTODEVICE`, broadcast egress,
a 0.0.0.0 source, privileged ports for euid 0, blocking UDP sends and a link
that may activate without IPv4. Its paired OS worktree `feat/net-config`
applies leases with netd and gates DHCP on ten profiles.

### WT2.4 `feat/storage-durable` (XL)

Default journalled writer (JBD2 ordered mode), write-back through the page
cache, extent tree growth, htree directories, ext4 symbolic links,
`metadata_csum` read and write. Paired OS worktree `fix/mkfs-e2fsprogs`. Exit:
power-cut replay matrix on ten profiles, Linux round trip with `e2fsck -fn`
clean. Depends on WT1.1, WT1.3.

Status on `feat/storage-durable` (module ABI 86 over smp-scaling's 85 and
net-config's 84; paired OS `fix/mkfs-e2fsprogs`). Slice plan, protocol and evidence:
[EXT4_DURABLE_WRITER](qualification/EXT4_DURABLE_WRITER.md).
- Landed: a volume with an internal journal selects the durable profile of
  `Ext4FileSystem` (the legacy writer is unchanged for volumes without one):
  one JBD2 ordered-mode transaction per operation with synchronous
  checkpoint; mount-time recovery of any committed log (checksum v3 or none,
  revoke, 32/64-bit tags) and of the orphan list; `metadata_csum` read and
  write; extent tree growth to depth 3 with collapsing truncation; htree
  directories (conversion, hashed insert, leaf and node split, index-node
  level, hashed lookup); symlinks; uninitialised groups, `flex_bg`,
  `resize_inode`.
- Evidence: hosted round trip on 1/2/4 KiB × three feature profiles with
  `e2fsck -fn` silent, foreign (debugfs) journal replay equal to e2fsck's,
  e2fsck recovering this writer's committed logs to the same tree, and a
  hosted power-cut matrix (four survival policies, every recovery checked by
  e2fsck); the `ext4/durable-power-cut-matrix` debug test point runs the
  recovery matrix inside the kernel on all ten profiles and matches the
  hosted, e2fsck-checked final image; the OS boots the journalled root on
  QEMU and survives kill/replay rounds.
- Follow-up on the same branch: D9 write-back of file data through
  `fs::FilePageCache` (blocks a batch allocated go home before its commit,
  overwrites after it), D10 batched transactions with in-batch undo (commit on
  sync/fsync, 32 operations, 5 s of age at operation boundaries, pressure) and
  the clean seal (`retain_root`, `freeze_clean`) used by the OS shutdown.
- Later on the same branch: D12, idle batches commit by age from the kernel
  main loop's storage housekeeping; the guest halt seals the durable root
  clean on ten profiles (the fixed address-space slot table is released at
  retirement, HALT is admitted on every profile); D11 format breadth
  (64-bit descriptors, more than 32 groups, `uninit_bg` crc16, EA blocks,
  `orphan_file`, `largedir`, `inline_data`) with a Linux round-trip gate.

### WT2.5 `feat/module-loader` (L)

Planned module ABI 87 (86 is storage-durable).

ELF relocation for native modules on ten profiles (RELA/REL per architecture),
symbol registry resolution, dependency reference counts, unload refusal while
objects are live. Paired OS worktree `feat/drivers-as-modules`. Depends on WT1.1.
Module ABI 87 on the branch over main's 86 (storage-durable, merged after
smp-scaling's 85); `feat/display-input-uapi` moves to 88. The loader stays under the big kernel lock (see
`docs/modules/locking.md`, Modules). Design and
behavior: `docs/modules/native-module-loader.md`.

Slices (status as of the branch head):

- S1 engine (landed): `src/core/module_elf.hpp`, header-only ELF ET_REL parser,
  page-classed layout (text | rodata | data | bss, stubs ending text, GOT
  ending data) and the per-profile relocation rules, selected statically by
  `arch::configured_architecture()`: i386 REL, x86_64 RELA, AArch64 RELA, Arm
  A32 REL, RV32/RV64 RELA (PCREL_HI20/LO12 pairing), LoongArch64 RELA, MIPS o32
  REL (HI16/LO16 pairing) and n64 RELA, PowerPC RELA. Out-of-range branches to
  imports go through per-profile stubs (x86_64, AArch64, Arm, LoongArch, MIPS,
  PowerPC). Model test `scripts/test_module_loader.py`: relocation numbers
  against `<elf.h>`, and the fixture modules relocated on all ten profiles
  byte-identical to GNU ld placing the same sections, plus stub decoding for
  far imports.
- S2 loader (landed): `ok::NativeModuleLoader` (`ok/core/module_loader.hpp`):
  descriptor and ABI check from the file bytes before any allocation, frames
  from the kernel allocator under a 16 MiB budget, kernel export table
  (`src/core/module_exports.cpp`, `OK_MODULE_EXPORT`) plus live-module exports
  as the symbol registry, dependency reference counts from resolved imports,
  constructor tables, published devices with consumer references, unload
  refused while a dependent module, a device reference or a bound interrupt
  handler reaches the module, per-profile instruction-cache publication
  (`ok/arch/code_publication.hpp`), and loading by VFS path through the
  existing `load_external_kernel_module`.
- S3 guest evidence (landed): the debug kernel embeds two fixture modules
  built with the SDK module flags; the `module-loader` test point loads,
  relocates and executes them, checks every refusal and the frame balance and
  prints `OK_MODULE_LOADER scope=hardware`; `scripts/qemu_test.py` requires it
  on all ten profiles.
- S4 SDK contract (landed): manifest `module_profile` `okmod-elf-rel-v1`,
  `module_cxxflags`, `module_ldflags` and `module/exports.txt` read from the
  shipped kernel ELF; ABI 87 markers, exporter and contract tests.
- S5 OS consumer (paired OS worktree): drivers built as modules against the
  SDK, loaded through the kernel loader from the boot archive.
- Pre-PR (landed): code publication reaches every CPU on the SMP profiles
  (x86_64, aarch64, rv64): a generation, an IPI, and cpuid, isb or fence.i on
  each CPU before it can next reach module code (kernel-lock acquisition, the
  return from user mode, IPIs, interrupt handler calls, device acquisition).
  The debug SMP boot checks it (`OK_SMP_CODE_SYNC`).
- Remaining (not on this branch): W^X module mappings (the classes are already
  page-separated, but no profile has a per-page kernel mapping layer yet; see
  the loader document), module signatures, module parameters, an unload
  request path from user space,
  Linux `.ko` adaptation (OS-owned, on top of this loader), and address-range
  liveness checks for kernel registries other than interrupt lines (timers,
  wait queues, kernel processes) once modules use them.

### WT2.6 `feat/display-input-uapi` (L)

Planned module ABI 88 (87 is module-loader).

`include/ok/uapi/display.h` and `input.h`: dumb buffer allocation, scanout,
vsync events, input event queue, seat lease. Move ramfb, virtio-gpu, PS/2 and
USB HID drivers out of the kernel to OS drivers; keep a text rescue GUI. Paired
OS worktree `feat/display-input-drivers`. Depends on WT1.1, WT2.5.

Scaffold (merged to main from `feat/display-input-uapi`):
- `include/ok/uapi/display.h`, `include/ok/uapi/input.h`: versioned fixed-width
  records for modes, dumb buffers, present/vblank events, input events, device
  info and seat leases; reserved ioctl numbers; `OK_*_UAPI_VERSION` are 0 until
  the first native handler lands.
- `tests/host/display_input_uapi_layout.c` (freestanding, LP64 and ILP32),
  `tests/host/display_input_uapi_tests.cpp`, `scripts/test_display_input_uapi.py`.
Next: kernel display mechanism (`ok::display` buffer objects over the general
allocator), `/dev/display0` and `/dev/input/eventN` descriptors, seat lease owner.

Status on `feat/display-input-uapi` (module ABI 88 over `feat/module-loader`'s
87, which sits on main's 86 with storage-durable and merges first; behavior in
`docs/modules/display-input.md`):

- Landed: UAPI version 1 (display, input, seat records; per-header versions,
  public UAPI stays 0.17.0); seat0 (`include/ok/display/seat.hpp`: lease, dumb
  buffers as sealed shared-memory files of the native page pool over the
  kernel frame allocator, present, software vblank and flip events, bounded
  input queues); the module driver interfaces `ok.display.scanout.v1` and
  `ok.input.device.v1` and their attachment; `/dev/displayN`,
  `/dev/input/eventN`, `/dev/seat0`; native ioctl/read/mmap routing and
  process retirement; the ramfb rescue console reclaiming the scanout after a
  lease and the PC rescue keyboard lent to a module during one. Model:
  `scripts/test_display_seat.py`. Guests: the paired OS worktree runs
  `seatprobe` through its display and input modules on all ten profiles.
- The kernel keeps its text rescue GUI (ramfb console, VGA text) and rescue
  keyboards (PC i8042, first Virtio keyboard/mouse of the virt boards); the
  product drivers (virtio-gpu, ramfb, virtio-input, PS/2) are OS modules.
- Also landed: poll/select readiness and blocking reads on display and input
  descriptors (`ThreadWaitReason::device_read`, a channel per node woken by
  the housekeeping service pass, which drains input devices while a lease is
  held), lease revocation by the rescue
  chord Ctrl+Alt+Backspace (`LEASE_REVOKED`, ramfb and the lent i8042 back to
  the rescue console), mode lists and mode setting, eight input nodes. The OS
  worktree adds the PS/2 mouse, xHCI and USB HID modules and virtio-gpu modes.
- SMP (restack onto smp-scaling): seat0's state stays big kernel lock state
  (docs/modules/locking.md, path 8 bail-outs). Display, input and seat
  descriptors bail out of the free ioctl and poll paths (read and file mmap
  already did); the service pass runs in housekeeping; every runtime entry
  checks the lock (`check_bkl("display.*")`); each wake carries an owed-wake
  mark for the exact poll audit. Devices attach only through the module
  loader's BKL paths.
- The kernel PCI service reads ECAM, windows and INTx routes from the Arm
  and RISC-V virt device trees. Guest and OS xHCI validation remain open.
- Remaining work includes zero-copy scanout, device detach and
  retiring the `src/driver` model drivers (virtio-gpu, PS/2, USB HID) once
  the debug suite's coverage fields move to the module evidence.

## P3 and later

Kernel work in P3 is support for the OS compositor and loader (shared mappings,
futex/thread completeness, `SCM_RIGHTS` breadth). P4 covers M10 ext4 feature
breadth, M11 physical reference machines and M12 release qualification; each
opens its own worktree from this plan.

### `feat/shared-loader-support` (paired with OS WT3.1 `feat/shared-musl-loader`)

Dynamic Linux images on all ten profiles: `DynamicExec<Profile>` admits a
`PT_INTERP` main program and its ET_DYN interpreter (path read from the
image), the MIPS/PPC private ELF admissions take a dynamic linkage role, and
Linux processes may map and protect pages `PROT_READ | PROT_EXEC` (W^X kept)
with private file mappings that extend past EOF, which musl's `dlopen` needs
([LINUX_DYNAMIC_LOADER](qualification/LINUX_DYNAMIC_LOADER.md)). Exported
headers change, so the branch takes module ABI 89, restacked over
display-input (88); UAPI stays 0.17.0. A process may hold 64 VM areas (16
before). Still open: ASLR, SIGBUS for past-EOF pages.

## Appendix A: proposed ext4 header consolidation (`refactor/ext4-layout`)

Generated from the current `include/ok/fs/` listing by name pattern; the worktree
refines the mapping by actual dependency, not by name. Target layout is
`include/ok/fs/ext4/<module>.hpp` with one header per module plus private `.inc`
files under `src/fs/ext4/`.

### `ext4/layout.hpp` (5 files)

`ext4.hpp`, `ext4_completed_ownership_birth.inc`, `ext4_fs.hpp`, `ext4_readonly.hpp`, `ext4_times.hpp`

### `ext4/extent.hpp` (19 files)

`ext4_allocated_empty_data_ownership.hpp`, `ext4_allocated_empty_data_plan.hpp`, `ext4_allocated_empty_data_preview.hpp`, `ext4_allocated_empty_data_session_preview.hpp`, `ext4_allocated_empty_data_transaction.hpp`, `ext4_allocated_empty_data_transaction_budget.hpp`, `ext4_allocated_empty_data_witness.hpp`, `ext4_blocks.hpp`, `ext4_direct_read_scope.hpp`, `ext4_first_data_plan.hpp`, `ext4_first_data_transaction.hpp`, `ext4_next_data_plan.hpp`, `ext4_next_data_transaction.hpp`, `ext4_zero_truncate_plan.hpp`, `ext4_zero_truncate_preview.hpp`, `ext4_zero_truncate_session_preview.hpp`, `ext4_zero_truncate_transaction.hpp`, `ext4_zero_truncate_transaction_budget.hpp`, `ext4_zero_truncate_witness.hpp`

### `ext4/dir.hpp` (13 files)

`ext4_directory_initialization_budget.hpp`, `ext4_namespace_completion.hpp`, `ext4_namespace_plan.hpp`, `ext4_namespace_result_history.hpp`, `ext4_namespace_transaction.hpp`, `ext4_namespace_witness.hpp`, `ext4_owned_regular_move.inc`, `ext4_regular_move_completion.hpp`, `ext4_regular_move_plan.hpp`, `ext4_regular_move_transaction.hpp`, `ext4_regular_move_witness.hpp`, `ext4_rename_plan.hpp`, `ext4_rename_transaction.hpp`

### `ext4/alloc.hpp` (24 files)

`ext4_create_plan.hpp`, `ext4_create_transaction.hpp`, `ext4_create_witness.hpp`, `ext4_directory_create_plan.hpp`, `ext4_directory_create_sdk_profile.hpp`, `ext4_directory_create_witness.hpp`, `ext4_free_inode.hpp`, `ext4_inode_lifetime.hpp`, `ext4_orphan_access.hpp`, `ext4_orphan_chain.hpp`, `ext4_orphan_chain_capture.hpp`, `ext4_orphan_directory_qualified_reclaim.hpp`, `ext4_orphan_directory_refs.hpp`, `ext4_orphan_ownership.hpp`, `ext4_orphan_reclaim_capture.hpp`, `ext4_orphan_reclaim_cold.hpp`, `ext4_orphan_reclaim_plan.hpp`, `ext4_orphan_reclaim_witness.hpp`, `ext4_orphan_snapshot.hpp`, `ext4_reclaim_composed_budget.hpp`, `ext4_reclaim_composed_history.hpp`, `ext4_reclaim_history.hpp`, `ext4_reclaim_result_history.hpp`, `ext4_reclaim_route_budget.hpp`

### `ext4/txn.hpp` (7 files)

`ext4_completion.hpp`, `ext4_metadata_transaction.hpp`, `ext4_owned_common_opening.inc`, `ext4_owned_mounted_cursor.inc`, `ext4_owned_transaction.hpp`, `ext4_owned_typed_port.inc`, `metadata_buffers.hpp`

### `ext4/journal.hpp` (13 files)

`ext4_allocated_empty_data_journal.hpp`, `ext4_allocated_empty_data_journal_verify.hpp`, `ext4_namespace_cold_replay.hpp`, `ext4_namespace_journal.hpp`, `ext4_namespace_replay.hpp`, `ext4_orphan_reclaim_journal.hpp`, `ext4_regular_move_journal.hpp`, `ext4_regular_move_replay.hpp`, `ext4_replay_shape.hpp`, `ext4_replay_view.hpp`, `ext4_zero_truncate_journal.hpp`, `jbd2.hpp`, `jbd2_replay.hpp`

### `ext4/recovery.hpp` (5 files)

`ext4_empty_orphan_recovery.hpp`, `ext4_namespace_recovery_binding.hpp`, `ext4_reclaim_recovery_binding.hpp`, `ext4_recovery.hpp`, `ext4_regular_move_recovery.hpp`

### `ext4/mount.hpp` (21 files)

`ext4_mounted_common_opening.inc`, `ext4_mounted_common_opening_budget.hpp`, `ext4_mounted_common_profile.hpp`, `ext4_mounted_metadata.hpp`, `ext4_mounted_namespace_checkpoint.inc`, `ext4_mounted_namespace_history.inc`, `ext4_mounted_original_node_authority.inc`, `ext4_mounted_reclaim_checkpoint.inc`, `ext4_mounted_reclaim_history.inc`, `ext4_mounted_regular_move.inc`, `ext4_mounted_regular_move_startup.inc`, `ext4_mounted_startup_locator.inc`, `ext4_mounted_startup_owner.inc`, `ext4_mounted_startup_port.inc`, `ext4_mounted_startup_workspace.hpp`, `ext4_mounted_typed_budget.hpp`, `ext4_mounted_typed_cold_startup.inc`, `ext4_mounted_typed_cursor.hpp`, `ext4_mounted_typed_publication.inc`, `ext4_mounted_typed_request.inc`, `ext4_mounted_typed_suffix.inc`

Total ext4/JBD2 headers mapped: 107. Unrelated headers kept as they are: `archive.hpp`, `archive_directory_profile.hpp`, `attributes.hpp`, `fat.hpp`, `fat_fs.hpp`, `mode_change.hpp`, `mode_policy.hpp`, `mount_retention.hpp`, `mount_snapshot.hpp`, `mount_snapshot_profile.hpp`, `persistent_sync_profile.hpp`, `simplefs.hpp`, `storage.hpp`, `unix.hpp`, `vfs.hpp`

## Appendix B: proposed user runtime split (`refactor/user-runtime-split`)

The split as implemented is mapped in `src/user/README.md`; this table is the
original proposal.

| Target file | Current sources |
| --- | --- |
| `loader.cpp (ELF admission, argv/auxv, address-space setup)` | new |
| `entry.cpp (native loop, enter_owned, syscall/timer/fault dispatch)` | `runtime.cpp (split)`, `native_lifecycle.hpp`, `native_pipe_write_runtime.hpp`, `native_shared_capture.hpp`, `native_syscall_origin.hpp`, `native_syscall_restart_publication.hpp`, `native_vfs_retirement.hpp` |
| `vm.cpp (mmap/mprotect/munmap/brk, page pools)` | new |
| `wait.cpp (wait4, poll/select, sleep, futex)` | `native_child_wait_runtime.hpp`, `native_poll_mask.hpp` |
| `pty.cpp` | `native_pty_owners.hpp`, `native_pty_runtime.hpp` |
| `net.cpp (UDP/TCP runtime adapters)` | `linux_udp_captured_decode.hpp`, `linux_udp_immediate_access.hpp`, `linux_udp_immediate_operation.hpp`, `linux_udp_operation_body.hpp`, `linux_udp_original_ofd.hpp`, `linux_udp_receive_authority.hpp`, `linux_udp_receive_order.hpp`, `linux_udp_receive_owner_store.hpp`, `linux_udp_receive_owners.hpp`, `linux_udp_receive_runtime.hpp`, `linux_udp_runtime.hpp`, `native_udp_poll_runtime.hpp`, `native_udp_receive_owners.hpp`, `native_udp_receive_runtime.hpp`, `tcp_captured_accept.hpp`, `tcp_immediate_access.hpp`, `tcp_immediate_operation.hpp`, `tcp_immediate_runtime.hpp`, `tcp_original_ofd.hpp` |
| `signals/ (per-architecture frames collapse into arch/<a>/signal.hpp)` | `signals/ (18 files)` |

`include/ok/user/` has 88 headers; the 30 `native_signal_{delivery,frame,return}_<arch>.hpp`
headers collapse into one `include/ok/arch/<arch>/signal.hpp` per architecture.

## Appendix C: kernel-resident applications now under `src/rescue/`

- `src/rescue/file_manager.cpp` (928 lines)
- `src/rescue/shell/filesystem.cpp` (934 lines)
- `src/rescue/shell/network.cpp` (165 lines)
- `src/rescue/shell/status.cpp` (747 lines)
- `src/rescue/shell/storage.cpp` (350 lines)
- `src/rescue/shell/task_manager.cpp` (78 lines)
- `src/rescue/shell.cpp` (2619 lines)
- `src/rescue/task_manager.cpp` (1088 lines)
