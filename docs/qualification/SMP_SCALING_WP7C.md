# SMP scaling WP7c: cleanup and documentation

## Scope

WP7c is the spec's section 7 row "WP7c Cleanup and docs":

- delete the kernel-section machinery (spec section 8);
- rename the build option `smp_sections` to `smp_unlocked`;
- rewrite the SMP documentation;
- change no evidence format.

Section admission has been off since WP6, so every deleted path was dead at
run time. The `smp_unlocked=n` fallback lane keeps its meaning: every row
under the big kernel lock (BKL) and the step under it.

## What it removes

- **The section protocol** (`include/ok/smp/kernel_section.hpp`):
  - `SectionRecord`, `SectionState` and `section_records`;
  - `enter_section`, `leave_section`, the commit handler and `section_commit`;
  - `drain`, `drain_all`, `drain_cpu`, `require_drained`, `check_drained` and
    `require_drain_locks`;
  - `in_section`, `require_lock_depth` and the section evidence of
    `SectionCpu`: sections, completions, handoffs, overlap samples, drains,
    `drain_asserts`, `section_asserts`, `cow_refused`, `purity_faults`, the
    shadow counters, and the family and decline arrays;
  - `SectionFamily`, `SectionDecline` and their name tables;
  - `section_admission` with its open, close and query functions;
  - `require_exclusive`, which equalled `require_bkl` once `in_section` was
    gone.
- **The runtime's sections** (`src/user/runtime/section.hpp`, `section.cpp`,
  both deleted):
  - `admit_section`, `run_section` and `section_work`;
  - `SectionCall`, `SectionAccess` and `section_family`;
  - `section_io_limit` and the admission copy-on-write pre-resolve;
  - `AdmissionDigest` with the A5 decline check;
  - the A8 getpid/gettid shadow turn;
  - `commit_section`, `start_sections` and `drain_if_pinned`.
- **The drain calls**:
  - `finish`, the futex `mm` hold, the copy-on-write and user-access
    resolvers (`vm.cpp`), `Kernel::kill_process`, `supervise_daemons` and
    power-off preparation;
  - an `F_SETFL` that changes `O_APPEND`;
  - the hotplug stop (`drain_cpu`) and the leaving CPU's record check.
- **The section branches** at the other sites:
  - in `DescriptionPositionGuard`: the serving try-lock and the
    re-entry report;
  - in `uaccess::recover`: the A6 refusal, so a resolution always runs;
  - in `bind_platform_irq`, `drain_platform_irqs`, `wait_device`,
    `count_device_wait` and `PosixService::boot_fallback`;
  - the `check_drained` annotations in the scheduler, descriptor, loader and
    copy-on-write paths.
- **The mode bit** `cpu_mode_section` (bit 2, left unused; the other bits keep
  their values).
- **The build define** `OK_SMP_SECTIONS` and the `smp_sections` constant of
  the runtime.

## What it renames or keeps

- `include/ok/smp/kernel_section.hpp` becomes `include/ok/smp/kernel_work.hpp`.
  It keeps the mode bits, `productive`, `serve_while_polling` (now
  `KERNEL_FREE` only) and the free-work and fine-lock evidence counters
  (`FreeCpu`, `EvidenceCpu`, `KernelFamily`, `FreeSyscall`,
  `FreeSyscallScope`). It also keeps the free-call retry request,
  `require_bkl`, `check_owner_or_bkl` and `in_kernel_free`, which gains a
  per-CPU form. The OS includes the new name (`drivers/virtio/poll.hpp`).
- `SectionCpu` becomes `KernelCpu` (`kernel_cpus`) and keeps `bkl_asserts`
  (was `exclusive_asserts`), `depth_asserts` and `first_site`. These feed
  `OK_SMP_KERNEL_CHECKS bkl_asserts` and `wait_depth_asserts` and
  `OK_SMP_KERNEL_ASSERT`, whose format is unchanged.
- `check_exclusive` becomes `check_bkl`, `exclusive_armed` becomes
  `bkl_checks_armed`, `arm_exclusive` becomes `arm_bkl_checks` and
  `count_exclusive_violation` becomes `count_bkl_violation`.
- The build option `smp_sections` becomes `smp_unlocked`, with the same
  default (on). `add_ok_smp_unlocked` defines `OK_BKL_DISPATCH_FORCED` for
  `smp_unlocked=n` and for the debug private futex peer fixture. The OS
  runner keeps its `--smp-sections on|off` flag (no evidence format change),
  and the scratch gate scripts pick whichever option name the kernel tree
  has.

## Deviations from the specification

- **`free_admission` is not added.** Spec section 8 renames
  `section_admission` to `free_admission`, closed at shutdown. WP6
  implemented that role with `steps_closed` and
  `shutdown_admission_closed`: the shutdown boundary closes the steps and
  waits for the CPU slots. `section_admission` had no reader left, so it is
  deleted rather than renamed.
- **`DescriptionPositionGuard` takes the lock plainly.** It does not take
  it as a serving acquire. Only a section took the serving branch, and
  removing it changes nothing at run time. The spec's re-basing of
  `ofd_position` on `ServingGate` is still open: a free call spinning on a
  position lock does not serve its interrupts meanwhile.
- **The kernel-section protocol test goes.** Its surviving checks move to
  `tests/host/kernel_work_tests.cpp` (`scripts/test_kernel_work.py`):
  - `require_bkl`, `check_bkl` and `count_bkl_violation`;
  - `check_owner_or_bkl`;
  - the mode bits;
  - the retry request;
  - the free-work evidence.

  The protocol, drain and decline checks go with the code they tested.
- **The file-I/O equivalence model is retargeted.**
  `scripts/test_linux_file_io_equivalence.py` compared section bodies with
  the BKL path. It now compares the free path (`route_linux`, then
  `free_file_call` against the pinned description) with the BKL path on all
  ten profiles:
  - results, offsets and file contents agree, the error cases included
    (EFAULT, EINVAL, EBADF, `O_APPEND`);
  - a provider without its own gate is a bail-out;
  - the staged multi-chunk read holds the position lock against a free
    reader on another CPU.
- **The native probes keep one of their two polling cases.**
  `test_native_x86_64.py`, `test_native_aarch64.py` and
  `test_native_rv64.py` keep the case where a CPU in `KERNEL_FREE` polls
  with interrupts masked through `serve_while_polling` and still runs the
  top half a BKL holder waits for. The token is now `free_poll_serve=pass`.
  The section's refused interrupt wait (`section_wait_serve`) is gone: a free
  call's interrupt wait halts and drains like a BKL holder's.
  `uaccess_tests` drops its section case and `irq_wait_time_tests` its
  refused-wait case.

## Documentation

- New `docs/modules/locking.md`:
  - the classes and rules (I1, I2, W0);
  - the full rank table as built, with the signal and network gate
    deviations;
  - the unranked tokens and leaves;
  - the paths and syscalls that still take the BKL, and the bail-outs;
  - the `smp_unlocked=n` arm, the checks and the model tests.
- `docs/modules/smp.md`:
  - the stale rank table is replaced by a link;
  - the mode bits, device interrupts, "The kernel lock and free kernel
    work" (checks, free work, evidence), native threads (group quiesce
    instead of eviction), futex buckets, "CPU hotplug" (hotplug turn,
    sysfs requests) and "What stays serialized" are rewritten.
- `docs/qualification/SMP_BRINGUP.md`: the limits section is rewritten.
- `docs/PLAN.md` (WT2.1): the smp-scaling follow-up and the limits that
  carry forward.
- `docs/modules/scheduler.md`: a locking section (which state is under which
  lock; the entry points that still require the BKL) and the stale lookup,
  binding and transition sentences.
- `docs/modules/ipc.md`: a locking section for pipes, AF_UNIX, PTYs,
  sockets, futex, signals and memfd.
- `interrupts.md`, `process-resources.md`, `sysfs.md`, `tty.md`,
  `modules.md`, `VALIDATION.md`, the three architecture notes and
  `src/user/README.md` lose their section wording.

## Integration: main merge and ABI 84

- **Main merged** (`af60e55`): net-socket-options (Linux connect states,
  getsockopt/setsockopt, EPIPE on an unconnected send) and module ABI 83.
  No textual conflicts. The new option and connect handling lives in the
  TCP immediate runtime and the stream service. WP7a runs both under the
  network service gate for free and locked socket calls, so main's
  semantics run unchanged under the lock conversion. setsockopt's user copy
  is legal under that class B gate, and an EPIPE raises SIGPIPE through
  `queue_pipe_sigpipe`, which a free call owes to its per-CPU word.
- **ABI 84** (`5db17e9`):
  - every marker, the exporter's validators and manifest, the compile-time
    assertions and the SDK contract tests move to 84 and refuse 83 and 85,
    on the same lines main's ABI 83 bump moved;
  - `docs/modules/modules.md` records the exported changes;
  - the paired OS consumes 84;
  - `feat/net-config` also targets 84: whichever merges second restacks.

## Fixes found by the integrated gate

- **rv64: a user copy walked a null space** (`1850cc3`).
  - `copy_from_user` and `copy_to_user` looked the space up a second time
    after `user_range`.
  - A process exit and reap on another hart in between marks the space
    retiring. The retiring hart waits for the copier's kernel window before
    it frees the tables, but `find()` no longer names a retiring space.
  - The second lookup returned null. The leaf walk then faulted in machine
    mode with `mtvec` clear and spun the hart at address 0, and the
    destroying hart waited in `quiesce_root` forever.
  - Two of about thirty 4-vCPU rv64 stress runs timed out.
  - QMP register samples of the second hang (a capture wrapper around QEMU,
    `wp7c/dbg` in the scratch tree) showed:
    - hart 3 at pc 0, with ra just after `copy_to_user`'s call to `leaf()`
      and the Space pointer (s4) zero;
    - hart 2 in `quiesce_root`;
    - hart 0 spinning for the kernel lock;
    - hart 1 parked.
  - The copy now fails with a fault. The code was the same since WP3: the
    16 baseline runs (kernel `639c451`) did not hit it, and the race needs
    a reap to land between the two lookups.
  - x86_64 and aarch64 copy through a hardware walk with no second lookup.
- **BIOS fixtures** (`76f7f30`). `376a6b7` made `boot16.S` read 16 MiB.
  `test_native_i386.py` and `test_service_stack.py` still padded their
  disks to 8 MiB, so the loader read past the image end and the guests
  timed out (`376a6b7~1` passes).

## Validation

Kernel `5db17e9` (WP7c, the main merge and ABI 84) with OS `a439ac4`, and
for the rv64 lanes kernel `1850cc3`; later kernel commits change
documentation and the two BIOS test fixtures only. QEMU 10.2.0 TCG.

Logs stay outside the tree (`~/.cache/smp-scaling/wp7c/logs`); receipts are
in ObfuscationEvidence. The host was unstable throughout:
- python3 segfaults at one fixed instruction (`dmesg`: `segfault at
  40000ba776c ip 00000000005e3199`, a pointer with bit 42 set), which
  killed SDK validation, OS configuration and gate runners;
- one gcc ICE;
- one QEMU segfault;
- QEMU instances orphaned by crashed runners, which raised the load until
  they were found and killed.

Every crashed step was rerun, and the crashes are listed in the receipt
(`wp7c-host/crashes.txt`).

- **Ten-profile kernel builds**, debug and release: 20/20.
- **`xmake test`**: 16/16 `OK_TEST_PASS`.
  - Lanes: `-smp 1` on the ten profiles, `-smp 2` and 4 on x86_64,
    aarch64 and rv64.
  - loongarch64 passed on a rerun after `qemu-system-loongarch64` segfaulted.
  - The rv64 lanes passed again at `1850cc3` (3/3).
- **SMP stress gates at `5db17e9`** (the WP7b matrix: debug
  `--user-hotplug` at 2 and 4 vCPUs, the futex probe at 2, release at 2
  and 4, `smp_hotplug_test` with `--require-hotplug` at 2, `smp_unlocked=n`
  at 2; x86_64 also `smp_unlocked=n` at 4 and the CPU sysfs probe at 4;
  arm32 the CPU sysfs probe at 1):
  - x86_64 9/9 and arm32 1/1 (rerun after a python3 crash in OS
    configuration);
  - aarch64 7/7 (`smp_hotplug_test` rerun after a python3 crash in the SDK
    export);
  - rv64 6/7.
  - Every check counter of every gate run is 0 and `unqueued=0`;
    `max_lock_depth` is at most 7.
  - The rv64 4-vCPU debug run failed only its coverage rule:
    `RuntimeError('user hotplug requirements failed: abandoned=0
    dropped_waiting=17: no writer was killed while CPU 0 ran its request')`.
    The 40 other rv64 4-vCPU runs that printed a final report all counted `abandoned` of at least 1.
- **4-vCPU debug repeats at `5db17e9`**:
  - aarch64 3/3 valid (one runner segfault, rc 139);
  - x86_64 4/4 at normal load.
  - An earlier x86_64 set ran at a load average near 28, with orphaned QEMU
    instances: 2 passed, 1 runner segfault, and
    `SMP_STRESS_FAIL arch=x86_64 reason=stop-0 errno=5`.
  - rv64 4/6. r3 failed with `SMP_STRESS_FAIL arch=rv64 reason=stop-0
    errno=5` at the same moment as the x86_64 failure above. r5 failed with
    `RuntimeError('timeout waiting for the guest')`, the rv64 copy bug.
  - `stop-0 errno=5` is the probe's final `open(O_CREAT|O_EXCL)` on the
    ext4 root getting EIO. Both guests' check counters read 0. It did not
    recur in any later run (more than 40 4-vCPU runs at normal load); the virtio-blk request
    timeout (5 s of guest time) is the likely cause.
- **rv64 hang hunt at `5db17e9`** (4-vCPU debug `--user-hotplug` under the
  capture wrapper): 24 valid runs, 1 timeout (the captured hang above), 1
  runner segfault.
- **rv64 at `1850cc3`**:
  - the full stream 7/7;
  - 4-vCPU repeats 4/4;
  - the capture hunt 12/12, so 16 of 16 4-vCPU runs passed at this commit;
  - extra aarch64 4-vCPU repeats 2/2 and the x86_64 stress probe at
    `-smp 1`: 3/3.
- **Hosted suite**:
  - self runners: 162 pass, plus `test_native_job_control.py`, which hit a
    gcc ICE (`src/fs/ext4_fs.cpp:135:1: internal compiler error:
    Segmentation fault`) and passed on rerun;
  - toolchain runners: 14 pass and 2 fail (`test_native_i386.py`,
    `test_service_stack.py`, both `native hardware test timed out`/
    `TimeoutExpired`), the BIOS fixture bug; both pass with `76f7f30`;
  - 59 not run (inputs, quarantine, ext4 fixture).
  - Net runners on the merge: `test_net_core.py` (socket options),
    `test_net_runtime.py`, `test_net_service_gate.py` and
    `test_linux_udp_connected.py` pass.
- **SDK export** on ten profiles (the distro builds and gates) and the
  cross-repository SDK contract suites:
  - directory-create, futex requeue and wake-op, native PTY and TTY,
    shared file, UNIX pathname, console input, mount info, persistent
    sync, archive directory: OK;
  - `sdk_boot_archive_receipt_tests.py`: 18 tests;
  - `test_native_signal_export.py`: OK.
- **Ten-profile OS distro boots** (`qemu-distro --fs=simplefs
  --require-native`, `-smp 1`): 10/10 `OK_USERLAND scope=hardware
  acceptance=pass`.
  - Seven needed reruns after python3 crashes in `kernel_sdk.py
    validate`/`assemble`.
  - i386 and rv64 also passed at `1850cc3`.
- **OS hosted suite** (`tests/tools`, each module in its own process):
  - every module passes except `test_native_futex_signal` and
    `test_native_pipe_inherited_bounds`. Their python3 segfaults in pure
    Python evidence parsing (`native_futex_signal_evidence.py:113`, files
    unchanged from OS main) on every attempt.
  - `test_linux_stat_oracle` has no unittest cases.
  - The hosted storage-policy test passes with the seam fix.
