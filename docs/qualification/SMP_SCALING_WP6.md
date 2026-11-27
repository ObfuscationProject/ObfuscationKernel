# SMP scaling WP6: the step skeleton off the big kernel lock

Skeleton package of the smp-scaling work (spec sections 1, 4.8, 4.10, 5, 7
WP6 and 8 "Subsumed in WP6"). The native step no longer runs under the big
kernel lock (BKL) on any CPU: selection, the resume of a thread whose wait
finished without a lock-protected record, user entry, capture, the
copy-on-write fault, the syscalls of the converted families, the write-back
and `put_prev` run without it, and the step takes it only for the work that
still needs it. Kernel sections are off (their code stays until WP7c), and
`OK_SMP_KERNEL` changes format once, with the paired OS parser. Baseline:
554470d (waves A and B integrated with kernel main e87567e). The module ABI
and UAPI numbers are not changed; exported layouts change (`PosixService`,
`CopyOnWriteStats`, `PendingSignals`, the new evidence arrays in
`kernel_section.hpp`), so every OS object is rebuilt against this SDK.

## What changed

- **The step's lock hold** (`src/user/runtime/step_lock.hpp`,
  `BasicStepLock`). A step starts without the BKL and takes it, with the
  serving acquire (`lock_kernel_serving_interrupts`), only for:
  housekeeping; a picked thread whose resume needs it (a pending exit, a
  probe, a kept trap, a pending syscall other than a finished futex WAIT or
  sleep, or a signal the lock-free hint may see queued); a trap that ends its
  process (enter failure, a contained fault); a syscall whose `bkl_required`
  row is true, a continuation or a kept trap; and the owner check at park
  when the wait is not a futex or sleep, or a signal may be pending. It is
  released before user entry. A caller that already holds the lock (the
  `smp_sections=n` arm and the hosted step models) keeps it throughout, and
  `enter_unlocked` releases it for user mode only then; otherwise
  `enter_unlocked` no longer unlocks or relocks.
- **Callers.** `ok_smp_secondary_step` drains pending bottom halves under the
  BKL (only when a line is pending) and steps without it. CPU 0's kernel
  loop releases the BKL around its userland step
  (`step_from_kernel_loop`). The `smp_sections=n` build (still the option's
  name until WP7c; `OK_BKL_DISPATCH_FORCED`) runs the whole step under the
  BKL as before and forces every row.
- **Dispatch** (`route_linux`, `route_native`, `free_call` in entry.cpp). A
  syscall trapped by this step is routed by the profile's lock table
  (`dispatch_policy.hpp`): a free row runs without the BKL inside a
  `FreeSyscallScope` (mode `KERNEL_FREE`, the overlap sample); every other
  call takes the BKL through `take_for`, which asks the frozen check (spec
  4.8) after acquiring: a frozen group's call is kept (`syscall_deferred`,
  its delay-slot exclusion) and the thread leaves through `put_prev`.
- **Unlocked rows** (the same on every Linux profile; the native table
  mirrors them):
  - identity: getpid, gettid;
  - clock: clock_gettime and clock_getres in every time format (native:
    also time, gettimeofday);
  - file I/O: read, write, pread64, pwrite64, lseek, _llseek, fsync,
    fdatasync on a regular file whose provider serves concurrent I/O (ext4).
    The route pins the descriptor (`pin_descriptor`, a reference when a
    sibling thread could close it) and binds the expectation
    (`PosixService::expect_description`): every lookup of that fd during the
    call resolves to the pinned description or to none, never to one a
    sibling installed meanwhile (`PosixService::pin` then takes no reference
    on another description). The step drops the route's pin
    (`drop_route_pin`) without the BKL only when its reference is not the
    description's last (`release_unless_last`); when a sibling closed the fd
    during the call, the pin's last release (the provider's, socket path's
    or terminal's release) runs under the BKL until WP7a. Any other descriptor goes to the lock and
    names its own family (pipe, tty, net, unix, hotplug, fd); another node
    (RAM, devfs, sysfs) is a bail-out;
  - futex, futex_time64, set_tid_address, set_robust_list, get_robust_list
    of the caller (another tid is a bail-out);
  - nanosleep, clock_nanosleep;
  - mmap (anonymous), mprotect, munmap, brk of a single-threaded caller (a
    file mapping or a caller with siblings is a bail-out: see the
    deviations), and every copy-on-write fault;
  - sched_getaffinity and sched_setaffinity of the caller's own thread (tid
    0 or its own tid, which `pthread_{get,set}affinity_np(pthread_self())`
    pass; both are answered from the CPU slot, `target_thread`), getcpu,
    native sched_yield.
  - `clock_settime` stays under the BKL (spec 1) and counts as `other`, so
    every row of a converted family is unlocked (`converted_families`,
    checked by `test_static_dispatch.py`).
- **Housekeeping** (`housekeeping()`, `HousekeepingTurn`): retirement
  retries, the CPU 0 affinity report, the clock publication, the UDP
  prunes and scans, the wait-table prunes, reaping, deadline expiry and the
  timer service, the tty outbox, the job-control service and settle, and
  every 256th CPU 0 pass the audit. CPU 0 runs them on every pass and waits
  for the BKL; another CPU only when a deadline is due and only by trying
  the BKL; the try-only `housekeeping` token comes second, so its holder
  always holds the BKL and one CPU at a time sweeps. A skipped turn is run
  by CPU 0's next pass.
- **Section admission is off** (spec 8): `start_sections` installs the
  commit handler and the spin service but no longer opens admission, and
  the step no longer calls `admit_section`/`run_section`. The per-process
  `smp::drain` at the dispatch choke point is deleted. The section code
  stays until WP7c.
- **The (pid, tid) scan and `legacy_select` are deleted** (the option, its
  `OK_LEGACY_SELECT` code in entry.cpp, `forget_cpu_cursor`,
  `mark_idle`, the legacy variant of `test_native_terminal_signal.py`, and
  the `last_pid`/`last_tid` resets of 22 hosted step models).
- **Shutdown waits on the CPU slots** (spec 1.4): once shutdown is pending,
  the outer boundary (`shutdown_outer_boundary`) waits, with the BKL
  released and serving interrupts, until no other CPU runs a step and every
  other CPU slot is empty (`wait_other_steps`; steps refuse to start once
  shutdown is pending). `runtime_step_active` is atomic. The wait first
  closes steps (`steps_closed`, sequentially consistent) and then scans the
  active flags, and a step publishes itself active before it checks the
  close, so a step that passed the plain shutdown check just before the wait
  is either seen active and waited for or sees the close and returns.
  `shutdown_admission_closed` is atomic.
- **Run-queue entries are numbered** (`ThreadHandle::sequence`, the
  thread's `queue_sequence` at the push). A CPU that popped an entry and had
  not yet validated it under the task lock, when a group transition forgot
  the thread and an unfreeze queued it again on the same queue, used to
  accept the old entry as the current one and leave the newer one behind as
  a duplicate; the old entry now carries an older number and is discarded.
  Found by `exec_quiesces_free_siblings` under host load (1 failure in 12 to
  18 loaded runs of `test_group_transition.py`, two threads queued twice;
  0 in 24 after the fix). The duplicate never ran a thread twice (on_cpu
  is set under the task lock and a later pop of it was discarded or taken
  as the only entry), but it held a queue slot and broke the one-entry
  invariant the audit and the models rely on.
- **Positioned O_APPEND writes** (Linux `pwrite64` on an `O_APPEND`
  description, which appends) use the provider's atomic `Node::append`, as
  `write()` does; reading the size and writing at it raced another
  description's free append on another CPU.
- **The capture of a multi-threaded process** holds its process's `mm` from
  the return from user mode until both observers ran
  (`BackendCapture::SpaceHold`): a sibling's mmap, munmap, mprotect or brk
  replaces the address space under `mm`, and without the BKL it could
  otherwise fall between the capture's reading of the live space and its
  observers' claims (seen as `enter=failed reason=... no shared owned
  capture stage` before the hold).
- **Own-thread lookups.** `find`, `find_thread` and `current_thread` answer
  the caller's own process and thread from its CPU slot without the BKL
  (spec 3.2 (b)); other lookups keep their `check_exclusive`.
  `register_current_wait`, `complete_wait` (by ticket index) and
  `wake_waiters` lose their markers (task, deadline and channel locks).
  The lease-indexed records (`SyscallOriginTable`, `VfsStatContinuation`)
  check owner-or-BKL (`check_owner_or_bkl`, the runtime's `runs_thread`
  hook) instead of the BKL alone.
- **Nothing a locked call creates or revives is picked before the call
  ends.** Picks no longer wait for the BKL, so a thread a locked syscall
  queues may start on another CPU while that syscall still runs. Exec's
  `replace_image` therefore hands the caller's CPU slot to the new leader
  instead of queueing it (the step's `put_prev` queues it; before, an exec at
  4 vCPUs could fail `VFS image cancellation found a replacement live wait or
  lease` when another CPU picked the leader mid-commit), and clone stores the
  PARENT_SETTID word and the creator's affinity before the new thread is
  queued (`install_thread`). Fork publishes its child last, as before.
- **The futex wait index** (`futex_waits`) is indexed by the waiter's
  entry-stack lease slot (spec 3.8) with atomic identity words
  (`FutexWaitIndex`); a thread without a lease (hosted models) takes the
  first free entry. Shared futex keys resolve their page record under the
  process's `mm`.
- **Device waits inside a free syscall poll** (`wait_device`,
  `drain_platform_irqs`, `count_device_wait`), as a section's did: bottom
  halves stay with the BKL until WP7a.
- **Runtime failure state** is written under `runtime_status_lock` without a
  BKL requirement (`bkl_sink` keeps one), and `started` is a plain atomic.

## The OK_SMP_KERNEL format change (spec 5)

Every profile prints, once the runtime armed its checks:

```
OK_SMP_KERNEL scope=hardware debug= online= free_syscalls= bkl_syscalls= free_steps= free_concurrent=
  free_witnessed= max_free_parallel= bail_outs= bkl_acquired= bkl_contended= lock_violations=
  max_lock_depth= cpuN=free:concurrent:witnessed:bkl_acquired:bkl_contended:bkl_syscalls ...
OK_SMP_KERNEL_FREE_SYSCALLS scope=hardware getpid= gettid= clock_gettime= clock_getres= read= write=
  pread64= pwrite64= lseek= fsync= fdatasync=
OK_SMP_KERNEL_FREE_FAMILIES scope=hardware identity= clock= file_io= fd= vfs= pipe= unix= tty= net= poll=
  futex= sleep= signal= timer= mm= cow_fault= process= wait= affinity= hotplug= other=
OK_SMP_KERNEL_BKL_FAMILIES scope=hardware (the same names)
OK_SMP_KERNEL_BAIL_FAMILIES scope=hardware (the same names)
```

The section fields, `OK_SMP_KERNEL_FAMILIES` and `OK_SMP_KERNEL_DECLINES`
are gone; `OK_SMP_KERNEL_CHECKS` is printed by every build (the
`OK_SMP_CHECKS` variant of a `smp_sections=n` kernel is gone).
`free_concurrent` counts free syscalls during which another CPU was
productive (at the start or the end, when neither spun), `free_witnessed`
those during which another CPU finished a BKL stretch or a free syscall,
`max_free_parallel` the highest 1 + productive others, `free_steps` the
steps that served a thread and never took the BKL, and `bail_outs` the
calls of an unlocked row that a runtime check sent to the BKL (they count
in neither the free nor the held family line, but by family in
`OK_SMP_KERNEL_BAIL_FAMILIES`, added in the review round so that a family
whose calls all bail out shows). Copy-on-write faults count in the family lines
only.

**OS parser** (`scripts/test_smp_stress.py`, OS patch): `check_sections` is
replaced by `check_free`: the same floors on `OK_SMP_KERNEL_FREE_SYSCALLS`
(`fsync >= files`, `read`/`write`/`lseek >= 2 * files`), `free_syscalls >
0`, the converted families (`identity clock file_io futex sleep mm cow_fault
affinity`) at 0 in `OK_SMP_KERNEL_BKL_FAMILIES` and each above 0 in
`OK_SMP_KERNEL_FREE_FAMILIES` (the probe exercises all of them), the bail
families adding up to `bail_outs`, and with two or more CPUs
free syscalls on at least two CPUs, `free_concurrent > 0` and
`max_free_parallel >= 2` (exempt at one CPU and on UP); every
`OK_SMP_KERNEL_CHECKS` counter must be 0 in both modes and
`max_lock_depth <= 12` (`RELEASE_ASSERTS` names the release subset:
`bkl_asserts quiesce_timeouts pin_asserts queue_asserts audit_repairs
poll_audit_ready`). `--smp-sections` defaults to on on every profile; off
(the `smp_sections=n` kernel) requires that nothing ran free and nothing
bailed out. The stress probe gains the `OK_SMP_MM` races every eighth round
(`mm=` in its PASS line): a thread reading a file into pages the worker
unmaps meanwhile (the reads succeed until one fails EFAULT), a fork storm
writing copy-on-write pages, and worker 0's eight processes churning their
address spaces; and, from the review round, a close racing a sibling
thread's free reads of the file (that thread first reads and sets its own
affinity by its tid; the reads succeed until one fails EBADF) and a worker
and its child appending 16-byte records with `pwrite` through two
`O_APPEND` descriptions at once (every record present once, none torn).
`tests/tools/test_smp_stress_runner.py` and `docs/qualification/SMP_STRESS.md`
follow. The scratch `scale/checks.py` reads both formats and applies the
WP6 floors to runs that print the free-work line.

## Audit of the flipped handlers

Every global a free handler touches, and what protects it:

| Path | State | Protection |
|---|---|---|
| step skeleton | CPU slot, run queues, task slots | `pick`/`put_prev` task and run-queue locks (WP4a); the slot pointers are the CPU-slot pin |
| prelude, park | the thread's own records (futex index entry, sleep deadline, wait registration) | owner CPU; registration under `task` |
| signal hint | thread and process pending queues | lock-free word loads (`maybe_pending`); delivery itself under the BKL |
| capture | lease-indexed origin and VFS records, backend entries | owner CPU (`check_owner_or_bkl`); `mm` held for a multi-threaded process |
| identity | caller binding | the CPU slot |
| clock | public clocks | `realtime_clock`/`monotonic_clock` locks, atomics |
| file I/O | descriptor slot, description, offset, provider | `files` -> `ofd_table` pin, the expectation, `ofd_position`, `fs_provider` (ext4 gate, `Node::append` for O_APPEND, positioned too), `block_request` (OS); a pin's last release under the BKL |
| futex | `futex_waits`, futex objects, buckets, frames | lease-slot entry with atomic ids, object pool lock, bucket locks, `page_pool` pin, `mm` for shared keys and WAKE_OP/REQUEUE, `task`/`deadline` for the arm |
| sleep | registration, deadline heap | `task` -> `deadline` |
| mm (single-threaded) | page records, spaces, quarantine, origin records | `mm` (writer order, windows, `quiesce_root`), `mm_retire`, `page_pool`; origin records: the caller's own only (other processes' records are only compared) |
| copy-on-write | page records, frames, statistics | `mm`, `page_pool`; statistics are word atomics |
| affinity | thread mask, process mask, credentials | `task` (`set_thread_affinity`), atomics; user copies through `uaccess`; the target is the caller's own thread (CPU slot) |
| step start, shutdown | `runtime_step_active`, shutdown admission | atomics; `steps_closed` before the shutdown scan |
| robust list, set_tid_address | the caller's `tls` | owner field |

Fixed by this package: the `futex_waits` free-slot scan (now the lease
slot), the shared futex key's page-record walk (now under `mm`), the
copy-on-write counters, `runtime_step_active`, the reported-once statics of
the step, the affinity copies (now `uaccess`, so a withheld page resolves),
and `set_thread_affinity` (now under `task`). Fixed in the review round:
a pin's last release without the BKL, the process-wide tid scan of an
affinity call naming the caller's own tid, the step-start versus shutdown
window, and the positioned O_APPEND write's size-then-write.

## Deviations from the specification

- **Signal and timer syscalls stay under the BKL; the WP6 row is not met
  for them and they move to WP7b.** The row lists
  rt_sigprocmask, sigaction, sigpending, sigaltstack, sigtimedwait,
  sigsuspend and the timers. Signal queues, action tables, masks and the
  per-process timer table are still written by generation, delivery and the
  timer service under the BKL alone, without the `task` lock (a WP4d open
  item handed to WP7b, "signal queues written under the task lock"); taking
  their syscalls off the BKL before that conversion would race those
  writers. `signal` and `timer` are therefore not converted families, and
  signal delivery itself runs in the step only when the lock-free hint sees
  a queued signal, under the BKL.
- **Map changes of a multi-threaded process go to the BKL** (bail-outs).
  A replaced address space rewrites the syscall origin records of every
  thread of the process (`SyscallOriginTable::commit_space`), and a
  sibling's own record writes run on its CPU without a lock. A
  single-threaded caller has no sibling records; its free mmap, munmap,
  mprotect and brk only compare other processes' records. Copy-on-write
  faults are free for every process. A file mapping is a bail-out (it reads
  its description outside the pin).
- **Housekeeping on CPU 0 runs on every pass**, not only when an event word
  is set (spec 4.10): the sweeps have no per-kind event words yet. CPU 0
  waits for the BKL for them; secondaries run them only when a deadline is
  due. `bkl_acquired` counts CPU 0's passes.
- **The capture holds `mm`** for a multi-threaded process (see above). The
  spec has the capture run lock-free; without the BKL its read of the live
  space and its observers' claims need the replacement excluded.
- **Device waits inside a free syscall poll** instead of halting, as a
  section's did, because bottom halves still need the BKL (WP7a). On the UP
  profiles a free ext4 call therefore polls its block device.
- **A free call's descriptor is held to the pinned description**: a sibling
  that `dup2`s over the fd during the call makes the call's later lookups
  fail EBADF; Linux keeps using the file it looked up.
- **The free resume of a finished futex WAIT or sleep needs
  `syscall_pending`** (always set for a trapped call). The hosted step
  models arm waits without a trap, so in hosted builds a resume without a
  pending syscall stays under the BKL.
- **`get_robust_list` of another tid and `sched_{get,set}affinity` of
  another thread** are bail-outs (the lookup scans every process).
- **`smp_hotplug_test`/user hotplug offline** still run under the BKL and may
  now overlap a leaving CPU's lock-free step; the closed queue and
  `put_prev` cover it (WP7b moves them under the hotplug turn).

## Tests

- `tests/host/group_transition_tests.cpp` (`test_group_transition.py`, ten
  profiles, `OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`):
  - `exec_quiesces_free_siblings`: siblings run the WP6 step (pick, user
    mode, the lock-free post-capture frozen check, free syscalls without the
    BKL) and take the BKL through the step's own `BasicStepLock::take_for`
    only for locked calls; CPU 0 claims exec holding the BKL and quiesces
    with it released. A locked dispatch never runs while its group is frozen,
    no sibling is on a CPU while the claim holds, and some locked calls are
    refused at the acquire (`acquire_skips`).
  - `housekeeping_token_exclusion`: four host CPUs take `HousekeepingTurn`
    (CPU 0 waiting for the BKL, the others trying) against locked dispatches:
    one sweeper at a time, always holding the BKL, CPU 0 never misses a turn,
    every secondary pass sweeps or skips. The skip is forced once (a
    secondary tries while CPU 0 holds its turn) because a host that
    serializes the threads need not collide in the contended run.
- `native_exec_eviction_tests.cpp` and `scheduler_wait_tests.cpp` follow the
  exec leader kept on the caller's CPU: after `replace_image` the leader
  occupies that CPU's slot, runnable and unqueued, and the step's `put_prev`
  queues it (before, exec queued it and cleared the slot).
- `tests/host/kernel_section_protocol_tests.cpp`: `check_free_evidence`
  (a free syscall is productive while it runs, counts its overlap only with
  another productive CPU or finished work, family, bail-out (by family) and
  copy-on-write counting, the report names).
- Review round:
  - `tests/host/descriptor_race_tests.cpp` `close_versus_pin_drop`: a pin
    dropped with `release_unless_last` against a sibling's close; a last
    reference stays with the pin until its reset, both orders occur.
  - `housekeeping_token_exclusion` now models a sweep that releases the BKL
    in the middle of its turn (as a fatal signal's quiesce does): a forced
    case where CPU 0 (waiting) and a secondary (trying) take the BKL and the
    token alone refuses them, and contended passes in which a fifth of the
    turns release the BKL; the one-sweeper check spans the release, and a
    turn refused with the BKL held must find another turn in its released
    window. With the token replaced by a no-op the model fails.
  - `tests/host/linux_positional_tests.cpp`: a positioned O_APPEND write
    goes through `Node::append` and lands at the end the provider finds,
    not at the size its capacity check read.
  - `tests/host/static_dispatch_tests.cpp`: every row of a converted family
    is unlocked; `clock_settime` is `other`.
  - `tests/host/native_power_dispatch_tests.cpp` (`test_native_shutdown_runtime.py
    --power`): the shutdown boundary closes steps, and the refused step
    leaves no active flag. The runner's two tests had not compiled since
    `runtime_step_active` became per CPU; they are repaired (the runner's
    default mode stays quarantined for its shared-memory reason).
- `tests/host/static_dispatch_tests.cpp`: the WP6 tables on ten profiles
  (exactly the converted rows unlocked, every other and every unknown number
  locked, the family map, the number-to-operation lookup).
- The legacy variant of `test_native_terminal_signal.py` is removed with the
  scan it tested; the queue-path variant (the step the kernel runs) stays.
- OS: the `OK_SMP_MM` races in `tests/musl/smp_stress.c` and
  `test_free_work_requirements` in `tests/tools/test_smp_stress_runner.py`.

## Validation

Kernel sources at `cb0de78`/`96e3f4f` (later commits change tests and docs
only); the OS side is the paired `test_smp_stress.py`/`smp_stress.c` change.
Logs stay outside the tree (`~/.cache/smp-scaling/waveC/WP6/logs`).

- Stress gates on x86_64, aarch64 and rv64 (`g2`): debug `--user-hotplug`
  at 2 and 4 vCPUs, release at 2 and 4, `futex_smp_atomic` at 2,
  `smp_hotplug_test` with `--require-hotplug` at 2, `smp_sections=n` at 2
  (x86_64 also at 4), `cpu_sysfs_probe` at 4 on x86_64 and at 1 on arm32:
  24/24 pass, every check counter 0, `OK_SMP_WAKE unqueued=0`, the free
  evidence meets the floors (for example x86_64 at 4 vCPUs:
  `free_syscalls=18533 free_concurrent=11838 max_free_parallel=4`, converted
  families 0 under the BKL) and the `smp_sections=n` runs report
  `free_syscalls=0`. The first round (`g1`, before the exec fix) failed
  aarch64 at 4 vCPUs and the x86_64 CPU sysfs probe with the exec race
  described above; five repeats of the failing gate after the fix were
  clean.
- Distro boots of the ten profiles at `-smp 1` against the exported SDK:
  10/10 pass.
- `xmake test` at `-smp 1` on the ten profiles and at 2 and 4 on x86_64,
  aarch64 and rv64: all pass.
- Hosted suite: 174 pass; the four failures were the two exec tests and the
  housekeeping model fixed above (pass on rerun) and the unchanged
  `test_wait_park_race.py` coverage floor (one interleaving of
  `park_versus_complete` not seen on one profile under host load average
  20+; failed on x86_64 and then aarch64, passed three later runs).
- `test_net_runtime.py --sanitize`: 18/18 pass.

### Review round

Kernel sources at `1b089fc` (the run-queue numbering; `r2`) with the OS
patch's review changes (`BAIL_FAMILIES` parsing and floors, the close,
own-affinity and positioned-append races in the probe). Logs under
`~/.cache/smp-scaling/waveC/WP6/logs/r1` (sources before the run-queue fix)
and `.../r2`.

- Stress gates (`r2`, and the same matrix in `r1`): on x86_64, aarch64 and
  rv64 debug `--user-hotplug` at 2 and 4 vCPUs, release at 2 and 4,
  `futex_smp_atomic` at 2, `smp_hotplug_test` with `--require-hotplug` at
  2, `smp_sections=n` at 2 (x86_64 also at 4); x86_64 also the stress probe
  at `-smp 1` and the CPU sysfs probe at 4; arm32 (UP) the stress probe and
  the CPU sysfs probe at 1: 26/26 pass, every check counter 0, `unqueued=0`,
  every converted family free and never under the BKL, the bail families
  adding up to `bail_outs` (for example x86_64 at 4 vCPUs:
  `free_syscalls=20122 free_concurrent=12618 max_free_parallel=4
  bail_outs=6128`, bail-outs `file_io` (other nodes), `mm` (callers with
  siblings) and `affinity` (another thread) only).
- Distro boots of the ten profiles at `-smp 1`: 10/10 (r1 and r2).
- `xmake test` at `-smp 1` on the ten profiles and at 2 and 4 on x86_64,
  aarch64 and rv64: 16/16 (r1 and r2).
- Hosted suite (r2): 178 pass, 0 fail, 59 not run (inputs, quarantine,
  ext4 fixture). In r1 the one failure was `test_group_transition.py`
  (`exec_quiesces_free_siblings`, the run-queue duplicate fixed in
  `1b089fc`).
- `test_net_runtime.py --sanitize`: 18/18 (r1 and r2).
- `test_native_shutdown_runtime.py --power`: 10/10 modes pass (run by hand;
  the suite keeps the runner quarantined for its shared mode, which still
  fails for its recorded reason).
- OS `tests/tools/test_smp_stress_runner.py`: 6 tests OK.
