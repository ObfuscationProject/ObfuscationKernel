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

## Validation

See the integrated run below. It is recorded with the main merge and the
ABI 84 bump, whose tip the gate matrix ran on.
