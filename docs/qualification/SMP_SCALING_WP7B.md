# SMP scaling WP7b: lifetime handlers and hotplug off the big kernel lock

## Scope

WP7b is the spec's section 7 row "WP7b Lifetime handlers": flip clone,
fork, vfork, execve, exit, exit_group, wait4, waitid, kill, tkill, tgkill,
setpgid, setsid, getpgid, getsid, getppid and the credential calls; run
`offline_cpu`/`online_cpu`, `hotplug_request` and `ok_smp_cpu_leaving` under
the hotplug turn instead of the big kernel lock (BKL); remove the shadow
predicate (spec 4.7). Its gate is the full matrix with native
child-wait/exec/signal/job-control lanes and user hotplug during stress.
The earlier packages hand it: the signal syscalls and timers (WP6
deviation: signal state was BKL state), the free SIGPIPE, ppoll/pselect6
with a mask and the wait continuations (WP7a, all signal state), the
WP4c/WP4d open items (robust-list and clear-child-tid words without `mm`,
the rescue kill's wait, the interruptible class recorded at park, a caught
signal at fork), and `remember_hangup`'s lineage. The spec gives the
multi-threaded and file-mapping map changes (WP6 bail-outs) and free calls
of multi-threaded callers (WP7a bail-outs) to no package.

Provenance: the wave C run implemented part of this row on the WP6 line, in
parallel with WP7a (ten commits, 38524a9..4677d48, with this file as an
uncommitted draft and its gates passing on that line). Here those commits
are replayed onto WP7a (926ebcf); the conflicts (the hotplug failure
report's `failed()` paths, the dispatch tables, the free-call dispatcher,
the static dispatch tests, the lock ranks and the terminal outbox drain)
are resolved by keeping both packages' changes, the signal gate and WP7a's
network gate get an order (below), and the matrix is run again.

The module ABI and UAPI numbers are not changed (smp-scaling takes ABI 84
when it merges main). Exported layouts change: `SchedulerState` (the
online mask is a `std::atomic<u32>`, the broken-affinity ring gains its
lock, `check_lookup`), `ProcessControlBlock` (`set_credentials` stores
words, `credential_word`), and `LockRank` gains `signal = 12` and
`affinity_report = 86` and moves `net_service` from 12 to 13; every OS
object is rebuilt against this SDK.

**This package delivers only part of its row.** These now run without the
big kernel lock (BKL):
- CPU hotplug, completely;
- the signal family, under a new signal gate;
- the process family's reads.

Fork, clone, vfork, execve, exit, exit_group, wait4, waitid, setpgid,
setsid and the credential setters still dispatch under the BKL. They take
the signal gate inside it. The reasons, and what converting them needs, are
under "Not done" below; WP7a's I/O state, which the wave C run named as the
blocker, is converted now, but these handlers were not converted in this
round. The gates therefore show `OK_SMP_KERNEL_BKL_FAMILIES`
at 0 for `hotplug` and `signal`; `process` and `wait` still read above 0.

## What it adds

- **CPU stop and restart run under the hotplug turn alone** (spec 6.6,
  `src/smp/bringup.cpp`, `src/smp/hotplug.cpp`).
  - `hotplug_request` no longer requires the BKL. It requires CPU 0, which
    owns the topology: `Kernel::tick`, the hotplug service and the
    `smp_hotplug_test` knob all run there.
  - `wait_unlocked` releases the BKL only if its caller holds it (rule W0).
    The knob and the boot check still hold it.
  - A leaving CPU's `leave()` takes no BKL any more. Its runtime hook
    (`ok_smp_cpu_leaving`) touches only that CPU's slot and records, and
    its line moves run under the router lock.
  - `hotplug_service_pass` runs without the BKL. CPU 0's kernel loop holds
    the lock at that point, so the pass releases it and takes it again, and
    only when a request is armed or a wedged CPU needs a check.
- **Scheduler side of offline and online** (`src/sched/scheduler.cpp`).
  - `online_cpus_` is a `std::atomic<u32>` with a single writer, CPU 0. The
    writer stores; selection on every CPU loads.
  - The `offline_cpu` precheck ("a process mask keeps an online CPU") reads
    each visible slot's affinity mirror under the task table. It stores the
    narrowed mask before releasing the table. Then it closes the queue and
    drains it, as before.
  - The broken-affinity ring (`affinity_broken_`, its counters,
    `take_affinity_broken`, `affinity_broken()`) gets a leaf lock,
    `affinity_report` (rank 86). Threads of different processes break
    under different task locks on different CPUs. Since WP6 every CPU's
    `put_prev` can reach `repair_affinity`, so the ring had several
    unlocked writers.
- **The cpuN/online write is free** (`entry.cpp` `route_descriptor` and
  `free_call`, `src/user/runtime/hotplug.cpp`, `wait.cpp`).
  - A `write` or `pwrite64` on a `cpu_online` description routes to the
    `hotplug` family, free. The free path checks the pinned description's
    write access (EBADF), decodes (fd, buffer, count) and calls
    `cpu_control_write`. The record table has its own leaf lock
    (`hotplug_request`), the wait is the writer's own registration, and
    every user copy of the route now goes through `uaccess` (it used raw
    `hw::copy_from_user`).
  - A finished request's result is taken at the owner's next pick without
    the lock: `free_owned_wait` and `resume_free_wait` handle a record in the
    writer's lease slot that the service marked done, consumed once by
    ticket.
  - The park's owner check knows the D-state wait (`cpu_hotplug` is never
    interruptible: `private_free_wait_admitted`). A kill still ends it
    through the pending exit.
  - Other calls on the attribute (`read`, `lseek`, `fsync`) are sysfs-node
    file I/O and stay bail-outs, as other sysfs and devfs nodes are since
    WP6.
  - `hotplug` joins `converted_families`.
- **Lineage writes take the task table** (spec 4.12). These writes now hold
  the task table:
  - fork's `add_child`;
  - setpgid's group change;
  - setsid's session and group change;
  - both reparent functions;
  - reap's `remove_child`;
  - `detach_completed_child_to_reaper`.

  `find()` and `processes()` accept the task table instead of the BKL
  (`check_lookup`, spec 3.2 (c)). Neither a reap's slot release nor a
  fork's publication runs while the table is held.
- **The process family's reads are free** (`dispatch_policy.hpp`,
  `dispatch()` in `entry.cpp`).
  - getppid, getpgid, getpgrp and getsid run under the task table (the
    native forms, and the Linux forms through the bootstrap's native
    callback).
  - getuid, geteuid, getgid and getegid (and their 32-bit Linux forms) read
    one word each (`credential_word`). `set_credentials` stores word by
    word with `__atomic_store_n`, so a sibling's setuid under the BKL does
    not race the free read of a word.
  - set_thread_area, arch_prctl and arm_set_tls write only the caller's own
    frame.
  - getresuid and getresgid stay under the BKL: they read three words,
    which a concurrent setresuid could tear.
- **Rescue kill never waits** (WP4d open item; spec 4.8).
  - `terminate_native_process` claims the exit with `quiesced_only`.
  - A group none of whose threads is on a CPU ends there, under CPU 0's
    claim, as before.
  - A group with a thread on a CPU gets a pending exit
    (`request_group_exit`). One of its own threads applies it at its next
    pick.
  - A transition in flight is left alone: another exit, or an exec. The
    exit claim records the pending exit that the exec's commit check
    finds.
  - In those cases the call returns `interrupted` at once, and
    `Kernel::kill_process` skips the immediate reap of a native process.
    The parent or the orphan sweep reaps it.
  - `wait_group_completed` (CPU 0 waiting for another CPU's exit) is
    deleted.
- **Robust-list and clear-child-tid words under mm** (WP4c open item; spec
  4.11).
  - `RobustUserAccess::load32` and `compare_exchange32`, and the
    clear-child-tid store, use the resolved word pointer only while holding
    the owner's `mm`.
  - A sibling's copy-on-write fault or munmap runs without the BKL (WP6),
    so the raw pointer could name a frame already replaced.
  - The futex wake that follows resolves its key itself, outside `mm`.
- **The shadow predicate is gone** (spec 4.7).
  - A parked wait is decided by the class its owner recorded when it parked
    (`settle_park`).
  - `private_signal_admit_blocked` no longer runs as the recorded class's
    shadow.
  - Every park of the kernel records a class. A parked wait without one is
    now a protocol fault: `admit_shadow_mismatch` counts it in freestanding
    builds, and the predicate decides it. The field keeps its name and its
    place in `OK_SMP_KERNEL_CHECKS` (no format change). The gate still
    requires 0.
  - An armed wait whose class is still unknown is provisionally
    interruptible until its owner settles the park. If the owner records
    an uninterruptible wait, it rechecks pending terminating defaults under
    the signal gate so a provisional admission cannot strand the process.
- **The signal gate** (spec 4.7, with a deviation: see below).
  - **What it covers.** All of the runtime's signal state is under one class
    B gate, `signal_gate`: a `ServingGate` at the new rank `signal` = 12,
    above the BKL (10) and below every other rank. The state it covers:
    - `private_signal_actions` (action tables, the shared queues,
      `group_kill`, `deferred_fatal`, the child-exit lineage);
    - the per-thread queues and altstacks;
    - the threads' signal masks;
    - `signal_waits`, `poll_signal_masks`, `jobctl_owed` and the timer
      tables.
  - **Holding it.** `SignalHold` (in `private.hpp`) enters the gate unless
    this CPU holds it already.
    - Accessors that check it (`check_signal_held`, counted in
      `held_asserts` once the runtime armed its checks):
      `private_signal_find`, `private_signal_process` and
      `private_signal_queue` (through it the table, shared-queue, pending
      and altstack accessors).
    - Holders:
      - the step, for every signal call (free) and every locked process or
        wait call;
      - delivery, the interrupted-wait resumes and the park's owner check
        (under the BKL);
      - the housekeeping turn;
      - generation and the kernel senders: `private_generate_signal`,
        `send_kernel_process_signal`, `send_kernel_group_signal`, the job
        control stop, settle and service, the terminal background checks
        and parks, SIGPIPE, timer signals;
      - `finish`, `deliver_pending_exit`, the rescue kill, thread
        retirement, fork's and exec's signal copies, reap's signal hook;
      - the poll signal masks (ppoll, pselect).
    - Rank order: the gate is taken after the BKL and before the task
      table. Generation therefore takes it before its task-table hold, and
      a group send takes it before enumerating.
  - **Waiting.** A group quiesce releases the gate together with the BKL
    while it waits for other CPUs (`RuntimeQuiesceHost`, rule W0), and
    takes both again in rank order. A sibling in a free signal call can
    therefore reach its `put_prev`.
  - **The sections' drains** now accept the gate beside the BKL
    (`require_drain_locks`). They are no-ops since WP6, but still check
    what their caller holds.
  - **Lookups.** `find_thread` and `find_thread_by_tid` accept the task
    table as well (`check_lookup`). `private_signal_process` tests a
    process's slot lock-free (`lifecycle_of`, `visible_process`) instead of
    calling `find`.
- **The signal calls are free** (`dispatch_policy.hpp`, `free_call`).
  - Rows: Linux rt_sigaction, rt_sigprocmask, rt_sigreturn, sigreturn, kill,
    tkill, tgkill, rt_sigpending, rt_sigsuspend, rt_sigtimedwait (both time
    formats), sigaltstack, rt_sigqueueinfo and rt_tgsigqueueinfo; native
    kill, rt_sigaction and rt_sigprocmask (a native process keeps no mask:
    the native table answers rt_sigprocmask, and rt_sigaction without
    `OK_PRIVATE_POLL_MASK`, with a no-op success).
  - The free path runs `private_signal_call` first, as the locked route
    does, then the Linux bootstrap (rt_sigprocmask).
  - kill, tkill and tgkill hold the task table for their lookups and their
    generation (`TaskTableLookup`). Nothing copies user memory under it.
  - A sigreturn with a bad frame inside a free call does not call `finish`,
    whose teardown still needs the BKL. It sets a SIGSEGV pending exit that
    the thread applies at its next pick (`private_signal_frame_fault`).
  - A blocking sigsuspend or sigtimedwait is armed without the BKL. Its
    resume still runs under it and counts as a bail-out.
  - `signal` joins `converted_families`.
- **Generation during wait construction** (spec 4.7).
  - Even a BKL holder can observe a free caller constructing its wait.
    A generator samples the state, placement, class and ticket together
    under `task` and leaves the wait object to its owner.
  - It probes a waiter by signal state alone: a signal wait always, any
    other interruptible waiter when a pending signal it does not block
    would interrupt it (`private_signal_interrupting`).
  - The resume re-evaluates the wait's own readiness and parks again what
    it does not end.
  - The exact-ticket probe decides placement again under `task`, so a
    concurrent park cannot lose the probe.
- **Integration with WP7a** (this round).
  - Ranks: the signal gate stays at 12 and WP7a's network service gate
    moves to 13. A signal holder may tear down socket state (process exit,
    exec, a UDP wait's signal interruption), and no network gate holder
    takes the signal gate: the post-call SIGPIPE of a free pipe or socket
    call stays under the BKL, taken after the free call released its
    gates.
  - The step holds the signal gate before it takes the network gate for a
    locked socket call or a socket wait's resume (the dispatch chain asks
    the signal calls first, and a socket call may raise SIGPIPE), releases
    the network gate before the signal gate, and a free call retried under
    the lock gives the signal gate back before it takes the BKL (which ranks
    below it) and holds it again after. `queue_pipe_sigpipe` owes a free
    call's SIGPIPE (a per-CPU word) before it would take the signal gate: a
    free TCP write reaches it holding the network gate. The first
    integrated `smp_sections=n` gates on aarch64 and rv64 counted 2305 and
    2130 lock violations (`held=13 wanted=12`) before these two fixes.
  - The terminal outbox drain keeps WP7a's rule (a free call leaves it to
    housekeeping) and holds the signal gate for its signals.
  - The cpuN/online write route (WP7b) sits before WP7a's network calls in
    `free_call`; the tables keep both packages' rows.
- **WP4c open item `futex_waits`**: already closed by WP6 (`FutexWaitIndex`,
  indexed by the waiter's lease slot with atomic identity words). Nothing
  more was needed.

## Deviations from the specification (not done)

Each item below names the BKL-only state the handler still touches. That
state is what a conversion has to put under a lock of its own first.

- **One signal gate instead of signal state under each `task` lock.**
  - The spec merges the signal state into the per-process class A `task`
    lock.
  - The code cannot hold a class A lock there. Delivery and the
    architecture sigreturn helpers (`*SignalReturn::restore` takes the
    queue, the action table, the mask and user read/write callbacks
    together) interleave user copies with state updates. The signal calls
    copy their arguments and results around the same updates.
  - Instead there is one global class B gate, which its holder may keep
    across user copies.
  - Free signal calls of different processes are therefore serialized
    among themselves, and against delivery, housekeeping and the locked
    process and wait calls.
  - They still run in parallel with everything else, the BKL's holders
    included. A per-process split, with the group-send and
    parent-notification orders the spec gives, is left for later.
- **Interruptible class recorded at arm**: not done.
  - The 22 arm sites do not know the class before they create their wait
    objects (WP4d). The class stays recorded at park and is now
    authoritative there.
  - Until the owner records its class, an armed wait is provisionally
    interruptible. Both locked and free generators probe by signal state.
- **A caught signal pending at fork does not abort the fork.**
  - Linux returns `-ERESTARTNOINTR`. That needs a fork restart: the
    syscall-restart adapters (`native_syscall_restart.hpp`) admit only
    captured blocking families. A new family would need its origin binding
    and its MIPS/PPC readiness publication on all ten profiles.
  - What already holds: the WP4d publication check (a pending exit aborts
    the publication), and a pending terminating default condemns the
    parent first.
  - The observable difference from Linux: the parent's handler runs after
    fork returns, not before it. In both kernels the child does not receive
    a group signal sent before it existed.
- **wait4 and waitid**: not converted.
  - The child scan and reap use the child-exit lineage in the signal state
    (now under the gate) and the `child_waits` table.
  - `reap_process` releases the zombie's resources under the BKL (only its
    lineage and slot release now take the task table).
- **fork, clone, vfork, execve, exit and exit_group**: not converted.
  - Their bodies copy or tear down the I/O state WP7a put under its own
    locks (the fd table and descriptions, the poll, pipe, PTY, UDP and
    child-wait objects, the VFS image read of exec, the console epoch),
    and they create, replace or finish process slots through the
    scheduler entry points that still require the BKL
    (`fork_process`, `replace_image`, `finish_process`, `create_*`,
    `exit_thread`), with the address-space and entry-stack teardown that
    WP4d's group transitions order under it.
  - Their signal parts (copy, reset, retire) run under the gate.
  - With WP7a in, converting them is a package of its own: the scheduler
    entry points need their own lock protocol first.
- **setpgid and setsid**: not converted.
  - Their lineage writes now take the task table.
  - Their console-epoch inheritance and cancellation (`console_input_`,
    `cancel_console_epoch`) is tty state under the BKL until WP7a.
- **Credential setters, getresuid and getresgid**: not converted.
  - Readers of another process's credentials (kill permission, affinity
    checks) run under the BKL with these setters.
  - getresuid and getresgid read three words.
- **ppoll/pselect6 with a mask, the post-call SIGPIPE, the wait
  continuations and the background-terminal signals** stay as WP7a left
  them (bail-outs, the BKL for SIGPIPE, retry under the lock). Their
  signal state is under the gate now, so they no longer need the BKL for
  it; flipping them needs each path's other BKL state audited (the poll
  object's mask binding and resume, the continuations' wait objects), which
  this round did not do.
- **Items with no package in the spec**: free calls of multi-threaded
  callers for the I/O families (WP7a), the multi-threaded and file-mapping
  map changes (WP6), the console's lease lookups (WP7a), a per-process
  split of the signal gate, and the lifetime calls above.
- **`BKL_FAMILIES` = 0** holds for `hotplug` and `signal`. `process` and
  `wait` read above 0 in every gate (see Validation).

## Audit of the flipped handlers

| Path | State | Protection |
|---|---|---|
| cpuN/online write | descriptor pin, description write access | `files` → `ofd_table` pin (WP6 route), the pinned description |
| | hotplug record of the writer's lease | `hotplug_request` (leaf) |
| | wait registration, completion | the writer's `task` lock; `complete_wait` by ticket |
| | user buffer | `uaccess` |
| | refusal state (CPU states, knob CPU, shutdown) | atomics |
| hotplug resume | the writer's record, consumed by ticket | `hotplug_request` |
| service pass (CPU 0) | records | `hotplug_request` (CS1/CS3) |
| | writer's wait | `ProcessPin` + `task` (CS2) |
| | stop/restart | the hotplug turn |
| | topology | CPU 0 only |
| `offline_cpu` / `online_cpu` | online mask | atomic, single writer (CPU 0) |
| | precheck | task table + slot affinity mirrors |
| | queue | `run_queue` (closed flag), drain under each thread's `task` |
| | broken-affinity ring | `affinity_report` |
| `leave()` | its CPU slot, step flag, idle flag | owner CPU (`put_prev` under `task`) |
| | lines | `irq_router` |
| | online mask | atomic |
| getppid, getpgid, getpgrp, getsid | lineage of any process | task table (every writer holds it) |
| getuid, geteuid, getgid, getegid | the caller's credentials | word loads / word stores |
| set_thread_area, arch_prctl, arm_set_tls | the caller's frame | owner |
| rescue kill | claim, pending exit | `task` (`claim_transition`, `request_group_exit`) |
| robust list, clear-child-tid | user words | owner's `mm` around the resolved pointer |
| rt_sigaction, rt_sigprocmask, sigaltstack, rt_sigpending, sigreturn | action table, queues, the caller's mask, altstack, timers' owed records, owed kernel signals | signal gate |
| | user copies | `uaccess`, under the gate (class B) |
| | the caller's frame | owner |
| | a bad sigreturn frame | pending exit (`request_group_exit`, `task`) |
| rt_sigsuspend, rt_sigtimedwait | signal-wait records, registration, deadline | gate; `task` → `deadline` |
| | origin binding | owner |
| kill, tkill, tgkill (Linux), kill (native) | recipient lookup, lineage, group enumeration | task table (`TaskTableLookup`) |
| | recipient signal state | gate |
| | stop, continue, probe, pending exit, kicks | `task`, `run_queue` (under the table) |
| | permission (credentials) | word stores of `set_credentials`; the setters stay under the BKL |
| | waiter readiness | not read: probe by signal state (`in_kernel_free`) |
| native rt_sigaction, rt_sigprocmask | `native_signal_action`; the no-op answer | gate |

## Tests

- `tests/host/wait_park_race_tests.cpp` (`test_wait_park_race.py`, ten
  profiles, `OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`): new
  `offline_versus_affinity`.
  - CPU 0 takes CPU 3 offline and online in a loop, without the BKL (as
    the hotplug service now does). CPU 1 changes three threads' masks
    between CPU 3 alone, CPUs 2-3 and any. CPUs 2 and 3 pick and put back.
  - Checks:
    - the closed, drained queue never holds an entry;
    - at the end every thread is queued once, off its CPU, runnable, with a
      mask that CPU 1 set or the reset of a broken one;
    - the ring reports what it counted;
    - no lock or queue check fired.
  - Example run, x86_64: 2.8 M offlines, 2.5 M mask changes, 0.3 M broken
    masks. Since the integration it runs until every side made progress
    (`race_coverage.hpp`'s `run_until_covered`, as the WP4/WP5 time-bounded
    races do) instead of a fixed 1.5 s.
- `tests/host/native_exec_eviction_tests.cpp`: `kill_never_waits` replaces
  `kill_waits_for_exit_in_flight`. It checks:
  - the rescue kill returns `interrupted` at once while CPU 1 holds the
    group's exit claim, and the process is reaped after CPU 1's exit;
  - with a thread of the group on CPU 1, the kill sets a SIGKILL pending
    exit and returns at once, and that thread's delivery after its
    `put_prev` ends the group;
  - a group none of whose threads is on a CPU ends at once.
- `tests/host/native_exec_eviction_tests.cpp`:
  `exit_group_releases_signal_gate`.
  - CPU 0 runs exit_group holding the BKL and the signal gate, as the step
    dispatches a locked process call.
  - Meanwhile the sibling on CPU 1 makes a signal call that needs the gate,
    without the BKL, and then leaves its CPU through `put_prev`.
  - The quiesce releases the gate with the BKL (rule W0). The exit
    completes and CPU 0 holds the gate again afterwards.
  - With the gate release removed from `RuntimeQuiesceHost`, the test hangs
    (checked: the runner timed out after 400 s).
- `tests/host/static_dispatch_tests.cpp`: the WP7b rows (the reads, the
  signal calls) are unlocked on every profile, Linux and native. setsid,
  setpgid, setuid, setresuid, getresuid and the lifetime and wait rows stay
  locked.
- Not added: host-thread models for fork vs kill(-pgrp) on the free kill,
  wait4 vs a concurrent reap, and setpgid vs kill. WP4d's
  `test_group_transition.py` (fork against a group kill under the task
  table, exit beats exec) still covers the locked orders. The free kill
  takes the same table and gate holds as a locked one.
- Hosted runners rerun after the gate went in, on top of the full suite:
  - `test_native_job_control.py`, `test_native_process_signal.py`,
    `test_native_group_signal.py` and `test_native_child_exit_runtime.py`
    (x86_64);
  - `test_native_exec_eviction.py` and `test_group_transition.py`
    (aarch64);
  - `test_kernel_section_protocol.py`;
  - `test_static_dispatch.py` (ten profiles).
  - Before the generator's free-context rule keyed on `in_kernel_free`
    (instead of "not holding the BKL"), two of them failed, because the
    hosted models generate without the BKL: `native_job_control` (owed
    kernel signals) and `native_process_signal` (`blocked_fatal`).
- OS (`9676901`): `scripts/test_smp_stress.py` adds `signal` to
  `CONVERTED_FAMILIES` (beside WP7a's I/O families) and refuses a
  cpuN/online write under the BKL (`CONVERTED_OPTIONAL_FAMILIES`: never
  under the lock, free only when a run writes the attribute);
  `tests/tools/test_smp_stress_runner.py` and `docs/qualification/SMP_STRESS.md`
  follow. `~/.cache/smp-scaling/waveC/WP7b/checks-on-wp7a.py` is the
  scratch `scale/checks.py` with the same two rules (the shared copy is left
  to the packages that change the evidence lines).

## Validation

Kernel sources `ad0a5b6` (the replayed wave C commits, the WP7a
integration, the hosted model change and the two lock-order fixes; later
commits change documentation only); OS `9676901`. Logs stay outside the
tree (`~/.cache/smp-scaling/waveC/WP7b/logs/{s1,s2,s3}`); receipts in
ObfuscationEvidence. The host was unstable during these runs: python3
segfaults (`dmesg`: `python3[...]: segfault ... in python3.12`), a gcc
internal compiler error and a corrupt object file made some build steps
fail; each such step was rerun and the reruns are what is reported.

- **First integrated pass (`s1`, `7d9d7e6`)**: every gate passed except
  `smp_sections=n` on aarch64 and rv64: `lock_violations=2305` and 2130,
  `OK_SMP_KERNEL_VIOLATION ... kind=0 held=13 wanted=12` (the network gate
  held when the signal gate was asked for), fixed in `ad0a5b6`.
- **Stress gates (`s2`, `ad0a5b6`)**, the WP7a matrix: on x86_64, aarch64 and
  rv64 debug `--user-hotplug` at 2 and 4 vCPUs, release at 2 and 4,
  `futex_smp_atomic` at 2, `smp_sections=n` at 2, `smp_hotplug_test` with
  `--require-hotplug` at 2 (aarch64, rv64); x86_64 also the stress probe at
  `-smp 1` and the CPU sysfs probe at 4; arm32 (UP) the stress probe and the
  CPU sysfs probe at 1: 26/26 pass, `checks-on-wp7a.py` ALL-OK (every check
  counter 0, `max_lock_depth` at most 7, `unqueued=0`, every converted
  family, `signal` included, never under the BKL, `hotplug` never under it).
  Release runs whose OS configuration failed on the host (python3 crash in
  `kernel_sdk.py validate`) were rerun (`rel2b`, `rel4b`, rv64 `off2b`).
  x86_64 at 4 vCPUs: `free_syscalls=75997 bkl_syscalls=29855
  free_concurrent=33625 max_free_parallel=4` (WP7a: 66577 free, 41011
  locked); locked families `process` 3387, `wait` 3418, `other` 11106;
  `signal` 8772 free, `hotplug` 334 free (the user hotplug writes).
- **x86_64 `smp_hotplug_test` gate: not run.** The OS distribution kernel
  of an x86_64 debug `smp_hotplug_test=y` build is 8,391,576 bytes, 2,968
  over the 8 MiB BIOS payload extent (`kernel payload too large: 8391576 >
  8388608` in the OS `kernel_sdk.py assemble`); the same configuration at
  WP7a was 8,371,096. Every other x86_64 configuration fits, and the knob
  gates pass on aarch64 and rv64. Resolved after this package by raising the
  BIOS loader extent to 16 MiB (`376a6b7`, OS `cc9ec30`): the x86_64 gate
  set, `smp_hotplug_test` with `--require-hotplug` included, then passed
  (11/11 with arm32, ALL-OK; logs in `~/.cache/smp-scaling/waveC/BIOS16`).
- **4-vCPU repeats (`s3`)**: debug `--user-hotplug` at 4 vCPUs, four runs
  each on aarch64 and rv64 (on top of `s2`'s): 8/8 pass, ALL-OK.
- `xmake test` at `-smp 1` on the ten profiles and at 2 and 4 on x86_64,
  aarch64 and rv64: 16/16 `OK_TEST_PASS`.
- Distro boots of the ten profiles at `-smp 1`: 10/10 (i386 after a rebuild:
  its first SDK build failed on a corrupt `boot16.o`).
- OS net probe (x86_64, arm32, ppc), clean and with 10% TCP loss: 6/6
  `verdict=pass`.
- OS terminal lanes (x86_64, arm32, ppc): `test_tty_sessions.py` (two runs of
  the 20-case TTY probe) and `test_oksh_jobs.py` (oksh job control at the
  maintenance console): 6/6 pass. The getty/login lane
  (`test_getty_login.py`) was not run: it needs the pinned Linux journal
  activation image (`--linux_journal_image`), which is not on this host.
- Hosted suite on `ad0a5b6`: 179 pass, 0 fail, 59 not run (inputs,
  quarantine, ext4 fixture). An earlier pass on `4cb1f86` had one failure,
  a gcc internal compiler error while building `test_native_futex_bucket.py`
  (`native_udp.cpp:302:1: internal compiler error: Segmentation fault`),
  which passed on rerun.
- `test_net_runtime.py --sanitize`: 18/18. `test_native_futex_bucket.py`,
  `test_native_exec_eviction.py`, `test_wait_park_race.py`,
  `test_static_dispatch.py` and `test_kernel_section_protocol.py` pass.
- OS `tests/tools/test_smp_stress_runner.py`: 7 tests OK.
