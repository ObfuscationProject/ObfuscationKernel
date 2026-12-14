# SMP scaling WP7d: process lifetime off the big kernel lock (design; WP7d-0 and pre-PR follow-ups landed)

## Status

**WP7d-0 landed (`cb8c8d9`).** The vfork child's stack pointer is now
written before the child is published. This race existed since picks left
the big kernel lock (BKL). See "WP7d-0" below.

**WP7d proper is designed, not implemented.** Fork, clone, vfork, execve,
exit, exit_group, wait4, waitid, setpgid, setsid, the credential setters,
getresuid and getresgid still dispatch under the BKL, and inside it under
the signal gate. Before any of them can flip, about two dozen pieces of
state that only the BKL protects need a lock of their own. Several
check-then-act sequences need a single hold. The scheduler entry points
need their `check_bkl` replaced by task-table, task-lock or quiescer
checks. That is a package of its own, with new host-thread models, and it
is not attempted here.

The design follows: the spec section as written into
`~/.cache/smp-scaling/scaling-spec.md` (section 10). Its `file:line`
references are to kernel `5db17e9`.

## WP7d-0: vfork stack before publication

- **The race.** `linux_vfork` handles vfork and clone with `CLONE_VFORK`
  and a stack. It called the fork and then wrote the child's stack pointer.
  But the runtime's `fork_process` had already published the child
  (`publish_fork`, under the task table): the child was queued and
  runnable. Since WP4a/WP6 a pick takes no BKL, so another CPU could
  start the child on the parent's stack pointer before `linux_vfork`
  wrote it.
- **The fix.**
  - `linux_vfork` leaves the stack in a per-CPU slot
    (`linux_bootstrap::vfork_stacks`) before it forks.
  - `fork_process` takes it on entry (`take_vfork_stack`) and writes the
    stack pointer into the child's frame before `encode_result` and the
    publication.
  - A fork that did not take it (a hosted model's) still gets the stack
    pointer written afterwards.
  - The slot is cleared on every path.
- **Test.** `tests/host/linux_process_tests.cpp`
  (`test_linux_process.py`, ten profiles) checks:
  - the fork sees the stack;
  - a fork that took it is not overwritten afterwards;
  - a fork that left it gets the stack pointer;
  - the slot is empty after success and after failure.

### WP7d-0 validation

Validation ran on kernel `cb8c8d9` with OS `a439ac4` under QEMU 10.2.0 TCG.
Logs are in `~/.cache/smp-scaling/wp7c/logs/{g3,hosted-*-g3,distro-g3,xtest-g3.out}`,
and the receipts in ObfuscationEvidence. Host crashes were rerun:
python3 segfaults in SDK validation and in runners, and one gcc ICE. Each
one is listed in the receipt.

- **Ten-profile kernel builds**, debug and release: 20/20.
- **`xmake test`**: 16/16. The lanes are `-smp 1` on the ten profiles and
  `-smp 2` and 4 on x86_64, aarch64 and rv64.
- **SMP stress matrix**: 23/24. These are the WP7b/WP7c gates on x86_64,
  aarch64 and rv64, plus arm32's CPU sysfs probe at 1 vCPU.
  - The one failure was aarch64 `smp_hotplug_test` with
    `--require-hotplug` at 2 vCPUs:
    `RuntimeError('kernel-free requirements failed: poll_audit_ready=1 (a
    release counter)')`, site `poll audit: readiness without a wake`.
  - Six reruns of the same gate passed.
  - In the WP7a-WP7d logs this counter has been non-zero in this one run
    only.
  - The audit probes a parked poll and, at the pick, counts readiness that
    no wake completed. A waker that has made the source ready but has not
    yet completed the wait sits in exactly that window: wakers unlink under
    the wait-hash bucket and complete only after releasing it (spec 4.3
    A2). So the counter can fire without a lost wake. The audit then
    completes the wait itself, and the waker's completion is stale by
    ticket.
  - WP7d-0 does not touch that path. The pre-PR follow-up below makes the
    audit exact.
  - Every other check counter was 0 in every run.
- **4-vCPU debug `--user-hotplug` repeats**: 12/12, four each on x86_64,
  aarch64 and rv64.
- **Hosted suite**:
  - self runners: 162 pass, plus `test_native_exec_eviction.py`, which hit
    a gcc ICE (`src/rescue/shell.cpp:1210:8: internal compiler error:
    Segmentation fault`) and passed on rerun;
  - toolchain runners: 16/16, `test_native_i386.py` and
    `test_service_stack.py` included;
  - `test_linux_process.py` covers the new checks on ten profiles.
- **Ten-profile OS distro boots** (`--require-native`): 10/10.
  aarch64, rv64, loongarch64 and mips were rerun after python3 crashes in
  `kernel_sdk.py validate`.

## Pre-PR follow-ups

### Exact poll audit

The audit no longer tolerates the A2 window, and it does not ignore it
either: it tells the window apart from a lost wake.

- **Marks.** A producer that commits a channel's condition under the
  condition's lock and wakes the channel after the unlock now marks the
  channel `(reason, key)` in `OwedWakes` (include/ok/sched/owed_wakes.hpp).
  - The mark is set before the commit's stores, under the same lock, and
    fenced. `OwedWakeBatch` settles it after the producer's `wake_waiters`
    returned. Each CPU has eight one-word slots, and an overflow word makes
    every channel read as owed.
  - Marking sites: pipe and UNIX stream transfers, the last close of a pipe
    end or PTY endpoint, a UNIX connect onto a listener, the PTY transfers,
    a slave open, the outbox drain and a lost console authority.
  - UDP and TCP sockets use their `changed` flags. The network pass clears
    a flag and wakes its channel in one network service gate hold, and the
    audit reads the flag under the same gate.
  - Console input, termios changes and flushes wake while still holding the
    tty lock, so they have no window.
- **Verdict.** `audit_probed_poll` reads readiness, then the marks of the
  poll's channels.
  - If a wake is owed, the audit defers: the poll stays parked like an
    unready one. Either that wake completes it, or a later probe finds it
    still pending after the mark settled, and counts it.
  - If no wake is owed, the readiness came from a producer whose wake has
    already returned without completing this wait. That is a lost wake.
    The audit completes the poll and counts `poll_audit_ready` if its own
    completion ended the wait.
- **Tests.**
  - `scripts/test_owed_wakes.py` is a hosted model with host threads in
    debug and release. A producer that commits under a lock and wakes after
    it races an auditor for 20000 rounds.
    - With marks, the auditor lands in the window hundreds of thousands of
      times and never counts.
    - The same race without marks counts nearly every round.
    - A producer that never wakes is counted every time. So is one whose
      mark was held during an earlier audit and then settled with no wake.
  - `scripts/test_native_console_control.py` runs the real kernel path
    (probe, probed pick, audit) in rounds 3 and 4.
    - A wake is owed across two probed picks: both defer, and nothing is
      counted.
    - In round 3 the mark then settles with no wake, and the next audit
      counts exactly once.
    - In round 4 the wake completes the poll, and nothing is counted.
    - With the owed check disabled, round 3 fails at its deferral check.

### rv64: retired-space copy regression probe and kernel fault report

- **Copy regression probe.** `copy_from_user` and `copy_to_user` look the
  space up twice. `1850cc3` made a miss on the second lookup a fault.
  - The native probe (`scripts/test_native_rv64.py`) builds with
    `OK_NATIVE_PROBE_HOOKS`. It retires the space between the range check
    and the second lookup through `copy_after_range_hook`, in both
    directions, and requires `copy_retired=pass`.
  - With the fix reverted, the probe halts with
    `OK_RV64_KERNEL_FAULT ... cause=0x5 ... tval=0x8`: a load through the
    null space.
- **Kernel fault report.** Each hart's `mtvec` is now
  `ok_rv64_kernel_fault` outside user entries; it used to be 0.
  - The vector switches to a per-hart report stack. It writes cause, epc,
    tval, ra and sp to the virt UART without the console lock, then parks
    the hart.
  - A second probe image takes an `ebreak` in M-mode and requires the
    report with cause 3.

### Follow-up validation

The follow-ups were validated on kernel `d66f8d9`. `59a0d99` then changed
only rv64 `boot.S`, `execution.S` and `execution.cpp`, so the rv64 parts
were rerun there. The OS was `a439ac4`, under QEMU 10.2.0 TCG. Logs are in
`~/.cache/smp-scaling/wp7c/logs/{g4,g4b,owed,hosted-*-g4*,xtest-g4.out}`;
the receipts are in ObfuscationEvidence.

- **Ten-profile kernel builds**, debug and release: 20/20 at `d66f8d9`.
  rv64 debug and release were rebuilt at `59a0d99`: 2/2.
- **`xmake test`**: 16/16. The rv64 2- and 4-vCPU lanes ran after the
  `59a0d99` change. The rv64 `-smp 1` lane was rerun at `59a0d99` and
  passed.
- **SMP stress matrix**, the WP7b/WP7c gates: 24/24. That is x86_64 9,
  arm32 1, aarch64 7 and rv64 7, including the aarch64 `hot2` gate that hit
  the false positive at `cb8c8d9`.
- **4-vCPU debug `--user-hotplug` repeats**: 12/12, four each on x86_64,
  aarch64 and rv64.
- **Check counters**: every one was 0 in all 36 runs, including
  `poll_audit_ready`. Polls were probed: the evidence lines show non-zero
  `probes`, so the audit ran.
- **rv64 at `59a0d99`**: 6/6. The runs were `uh2`, `uh4`, three more
  4-vCPU repeats and `hot2`, all with zero counters.
- **Hosted suite**:
  - Self runners: 162 pass and 2 fail. Both failures were gcc ICEs and
    passed on rerun:
    - `test_native_futex_operations.py`:
      `src/rescue/shell/status.cpp:268:1: internal compiler error:
      Segmentation fault`;
    - `test_native_pipe_vector_origin.py`:
      `src/core/module.cpp:481:1: internal compiler error: Segmentation
      fault`.
  - `test_linux_native_bridge.py`, which reads the rv64 bridge, was rerun at
    `59a0d99` and passed.
  - Toolchain runners: 15/16 at `d66f8d9`. The failure was real:
    `test_service_stack.py` links rv64 `boot.S` without `execution.S` and
    failed with `undefined reference to 'ok_rv64_install_fault_vector'`.
    `59a0d99` fixes it, and `test_native_rv64.py` and
    `test_service_stack.py` then passed 2/2.
- **Host crashes**: one python3 segfault in `kernel_sdk.py assemble` (gate
  x86_64 `off2`, rerun by the harness and passed) and the two ICEs above.

### CI fixes

- **`check_runtime_split.py`**: `src/user/runtime.cpp` had grown from 670
  lines (main) to 799. The added code moved to the units that own it, and
  the file is at 670 again (`b946979`):
  - the console output with each CPU's line staging went to the new unit
    `runtime/diagnostics.cpp`;
  - `owed_exit`, `deliver_pending_exit` and the rescue kill's exit claim
    went to `runtime/smp.cpp`;
  - the signal gate went to `runtime/signals.cpp`.
- **`test_group_transition.py`**: the housekeeping-turn coverage check
  failed on small hosts because no secondary CPU ever won a turn. This was
  a test problem, not a product bug (`3675b18`):
  - By design, CPU 0 waits for its turn and the secondaries only try.
  - On one host CPU, the secondaries spent their whole budget inside CPU
    0's released windows. There the token refuses them every time:
    600000 passes and 0 turns.
  - Secondaries now keep racing while coverage is missing and CPU 0 still
    runs.
  - Pinned with `taskset` to one host CPU and to two, it passes on all ten
    profiles. Before the fix it failed on the first profile.

### CI fixes after PR 23

- **`test_group_transition.py`, second ordering (`54285c0`).**
  - CI failed on loongarch64: CPU 0 had 0 turns in its 20000 passes, and
    the secondaries took 19999.
  - Cause: the extension predicate did not ask for CPU 0's own turn, which
    the final check requires. CPU 0 waits for the lock, so on a small host
    it gets the lock just as a secondary's turn releases it for its window,
    and the token refuses it.
  - Fix: the model now runs until every outcome the check needs has
    occurred. Past its minimum budget each side holds off while the other's
    outcome is missing, and CPU 0 goes first when both are missing. CPU 0
    may pass beyond its budget, for at most a minute, until it has a turn.
  - Validation, housekeeping model alone, each profile:
    - 300 runs pinned to one host CPU and 300 pinned to two: 6000/6000.
      The pre-fix model, pinned to two CPUs, failed 81 of 3000.
    - 140 runs on four CPUs shared with four busy loops: all pass.
    - Whole binaries pinned to one and to two host CPUs: 20/20.
    - CI shard 1 confined to four host CPUs: 19/19.
- **hosted-models (native_vm) time (`55c694c`).**
  - The job took about 25 minutes (main: about 2-3) and once hit the
    30-minute timeout. The model runs take under a second.
  - Cause: fe4d291 made the runner build every profile, each with and
    without copy-on-write fork. That is twenty sanitized compiles of the
    whole runtime, about 70 s each on a runner, where main does two.
  - Fix: the runner builds four at a time, and CI splits the job into
    five matrix entries of two profiles, whose four builds run at once.
    Every profile and fork mode is still built and run with the same
    sanitizer flags.
  - Timings:
    - a three-profile group took 4m56s on a runner (two rounds of builds);
    - a two-profile group takes 53 s locally;
    - the full run takes 4m24s locally instead of about 16 minutes.

### Merge of net-config and module ABI 85

Kernel main `788ada8` (net-config, module ABI 84) and OS main `30bed7c`
are merged into both branches (`1dd9539`; OS `394408b`). This branch's
module ABI is restacked onto 85 (`88a0e9c`), and the OS requires 85
(`2ec8a9a`).

- **Merge resolutions**:
  - Both send-side ENOBUFS rules are kept: a full transmit backlog, and a
    full device ring on a blocking send.
  - The Linux interface and routing ioctls run under the network service
    gate. A Linux ioctl is a free `fd`-family call, so it held no network
    lock before (`docs/modules/locking.md`).
- **Validation**, at kernel `88a0e9c` and OS `2ec8a9a`:
  - ten-profile builds, debug and release: 20/20;
  - `xmake test`: 16/16;
  - SMP stress matrix: 24/24, and 4-vCPU repeats: 12/12, every check
    counter 0;
  - hosted suite as CI runs it (eight shards, `--ext4-fixture`): 169
    runners pass;
  - hosted-models with sanitizers: 16/16;
  - CI `build-and-test` mirror (build, `xmake test`, `native-probe`, SDK,
    `--native_cow_fork=n` image): 10/10;
  - SDK contract tests on both sides, in a sibling workspace layout:
    pass;
  - OS `test_net_services.py --require-dhcp` and `--require-dhcp --renew`
    on x86_64, arm32, ppc and rv64: 8/8, with one unicast renewal at T1
    in each renew run;
  - `qemu-distro --require-native` on all ten profiles: 10/10.
- **Host problems**, all rerun:
  - python3 segfaults in the gate harness, rerun by `gretry`;
  - gcc ICEs in three hosted runners;
  - a full root filesystem at 20:34. g++ failed with "No space left on
    device" in four runners, and the shared scratchpad holding this
    work's build root was emptied. One `xmake test` lane and two mirror
    builds lost their build directories. The build root has since moved
    out of the scratchpad.

## Design of WP7d proper

Baseline: kernel `5db17e9` (module ABI 84, main merged), OS `a439ac4`. The inventory below was taken at that tree; `file:line` refer to it.

**Rows in scope.** fork, vfork, clone (process and thread), execve, exit, exit_group, wait4, waitid, setpgid, setsid, the credential setters, getresuid and getresgid. Today all of them are `Family::process` or `Family::wait` rows that `route_linux` returns locked (entry.cpp:1476-1488). The locked step also takes the signal gate for both families (entry.cpp:2209-2213).

## Decisions

| Topic | Decision | Reason |
|---|---|---|
| Signal gate | **Kept for the whole dispatch** of these rows, as the locked step takes it today | Fork's and exec's signal copies, `finish`, the reap hook (`private_signal_before_process_reap`, signals.cpp:2821) and the child-exit lineage are signal state (WP7b). The gate is class B: user copies and quiesce (W0 releases it) stay legal |
| Credentials | Setters run free under the signal gate. getresuid and getresgid run free (their own process, three word loads) | Every cross-process reader of credentials (kill permission signals.cpp:2159/2184, native_signal_target.hpp:108, wait siginfo wait.cpp:495) already holds the gate. A per-process seqlock is not needed while the gate serializes them |
| Lineage | Every check-then-act on lineage becomes one `task_table` hold: the setpgid membership and session scans (scheduler.cpp:1989-2000), the setsid scan (:2016-2021), reparent's validation (:2200-2229), fork's `children().full()` with `add_child` (:1855, :1938) | Today the scans run unlocked and only the writes take the table |
| Child publication | The fork child stays `embryo` until `publish_fork`. Lineage, group, session and credentials are written under `task_table` before it becomes `live` | `publish_slot` makes it visible first today (scheduler.cpp:224-227, task_table.hpp:268-275) |
| Id counters | `next_task_id_` and `next_address_space_id_` are taken under `task_table` (the allocation already holds it); `shutdown_admission_closed_` becomes `std::atomic<bool>` | scheduler.cpp:181, :1922, :1846 |
| Reap claim | A waiter claims a zombie under `task_table` → child `task` (a `reaping` run flag) before `reap_process`; the loser rescans | Two sibling waiters may reap one child; only the BKL prevents it today (wait.cpp:481-540) |
| `job_` reports | Read and consumed under the child's `task` lock | `consume_job_report` writes with no lock (job_control.inc:72-75) |
| Resource drain | The drain report (`resource_drain_report_`, resource_drain.hpp:12-21) becomes per call; the counters become owner-written per CPU | Two exiting CPUs would collide on the global `active` flag |
| Runtime tables | `syscall_origins.prepare/revoke_process/commit_space` and the `vfs_continuations` checks change from `check_bkl` to "owner or quiescer": the caller runs the thread, or holds the frozen claim of its group | Every caller of these on the lifetime paths either is the record's thread (clone, own exit) or has quiesced the group (exec, exit_group) |
| Console | `cancel_console_epoch`'s scan (console_input.inc:591-600) runs under `task_table`; `ctty_detached_` moves under `tty` | It reads every process's waits with no lock |
| Ordering | The clone prepare callback keeps its user copy (linux_clone.hpp:87-94) and `retire_native_thread`'s `SignalHold` outside every class A hold: `create_thread_prepared` reserves slot and tid under `task`, releases it, runs `prepare`, and commits under `task` | I1, I2 |
| vfork | The child's stack pointer is written before `publish_fork` | `linux_vfork` writes it after the child became runnable (linux_bootstrap.hpp:256-263); a free pick can start it first. This race exists today and is fixed first, on its own |

## Per-path protocol

- **fork:** the parent's preflight and copy take `files` → `ofd_table` for the descriptors (scheduler.cpp:1857-1898), `files` for the cwd (:1873, :1902), the parent's `mm` for the VM fields (:1900-1909) and the parent's `task` for its thread scan (:1868). Embryo allocation, lineage and credentials under `task_table` → child `task`. `console_input_.inherit` under `tty`. Publication as today (`publish_fork`, task_table → parent task, aborting on `pending_exit`). The entry-stack strand list (`stranded_entry_stacks`, runtime.cpp:117) moves under `entry_stack`.
- **clone (thread):** as 4.12, with the reservation above. `image_sequence_` (native_syscall_origin.hpp:381) becomes atomic.
- **execve:** `quiesce_group` first, unchanged. `replace_image` (scheduler.cpp:2043-2124) holds `mm` for the VM fields and the target's `task` for credentials, signals, execution and the sibling slot teardown (`free_thread_slot`, :2071); `has_execed_` becomes an atomic word (setpgid reads it). The image read already runs under `vfs_namespace` and the provider gates.
- **exit / exit_group:** `quiesce_for_exit` first, unchanged. Cleanup (user copies, robust list, futex wakes, address-space release) runs with no class A lock. `finish_process` validates and writes lineage in one `task_table` hold; exit code and signal under the process's `task`. `exit_thread` reads `live_count` and clears `console_wait_epoch` under `task`.
- **wait4 / waitid:** the child scan under `task_table`, each child's `job_` under its `task`; claim, then `reap_process` with no class A lock held (it takes tty, the signal gate, the drain and `task_table` in rank order), then the user copy.
- **setpgid / setsid:** scan and write in one `task_table` hold; the console epoch work under `tty` after it is released.

## What keeps the BKL

Module, mount, power and reboot calls, `clock_settime`, the timer family, and a lifetime call whose caller has sibling threads in a state the protocol does not cover yet. That case is a bail-out, so `BKL_FAMILIES process` and `wait` go to 0 and `BAIL_FAMILIES` count it.

## Package

| WP | Content | Owns (files) | Depends on | Extra gates | BKL while open |
|---|---|---|---|---|---|
| **WP7d-0 vfork SP** (landed, `cb8c8d9`) | Write the vfork child's SP before `publish_fork` | linux_bootstrap.hpp, vm.cpp (fork) | WP7c | `test_linux_process.py`; the full gate with 4-vCPU repeats | Unchanged |
| **WP7d Lifetime handlers** | section 1-10.2; flip the rows of the sections above to unlocked; replace the `check_bkl` of the lifetime entry points with `task_table`/`task`/quiescer checks | scheduler.cpp (fork_process, create_thread_prepared, replace_image, finish_process, reparent, reap_process, setpgid, setsid), job_control.inc, console_input.inc, descriptions.cpp (drain), resource_drain.hpp, wait.cpp, loader.cpp, runtime.cpp, entry.cpp, linux_clone.hpp, linux_credentials.hpp, native_syscall_origin.hpp, native_vfs_stat_continuation.hpp, dispatch_policy.hpp | WP7d-0 | Full G with 4-vCPU repeats (four each on x86_64, aarch64, rv64); `BKL_FAMILIES process = wait = 0`; new host-thread models: two waiters reaping one child; fork vs `kill(-pgrp)` on the free kill; setpgid vs kill; exit_group vs a sibling's clone; exec vs a parent's wait4; `test_static_dispatch.py` rows | Bail-outs only |

**Top risks.**
- Exit and exec now hold only the frozen claim across `quiesce_group`, which releases the signal gate (W0). Everything read before the quiesce must be read again after it.
- Reap's nested holds: `retire_console_process` (tty), the signal gate and `release_resources` must run in rank order with no class A lock above them.
- The step's `syscall_deferred` path for a frozen thread's pending trap must also cover a lifetime call trapped free.
