# SMP scaling WP7a: the I/O handlers off the big kernel lock

## Scope

WP7a is the spec's section 7 row "WP7a I/O handlers": flip the fd, VFS,
pipe, AF_UNIX, PTY/tty, console, poll/select, UDP/TCP and getrandom
syscalls and the native VFS continuations to unlocked rows, and run bottom
halves and the network poller without the big kernel lock (BKL); its gate
is the full gate matrix with `OK_SMP_KERNEL_BKL_FAMILIES` at 0 for these
families. The earlier packages hand it these items, all of which this
package covers or lists under the deviations: WP5's open items (the UDP and
TCP services, `TcpStreamWaits` and the poll's description releases outside
`net_stack`; `drain_platform_irqs`'s `require_exclusive`; the last tty read
attempt losing its bytes on a fault; terminal checks read without `tty`)
and WP6's (a free call's last pin release and device waits that poll
because bottom halves needed the BKL). Lock placement follows spec 3.6, 3.7,
4.3 and 4.13.

Provenance: the package was implemented in the wave C run on top of the
unintegrated WP6 branch (nine commits, 8974631..cf643ac, with this file as
an uncommitted draft); that run stopped with its 4-vCPU aarch64 and rv64
gates failing (the stress probe never finished in 600 s) and without a
review. Here the nine commits are replayed onto the integrated WP6 (c0e624b)
without conflicts, a pin's last release leaves the BKL (below), and the
whole matrix is run again (Validation).

Baseline: c0e624b (WP6 integrated). The module ABI and UAPI numbers are
not changed (smp-scaling takes ABI 84 when it merges main); exported
layouts change (`SchedulerState`, `TerminalNamespace`, `ok::smp::LockRank`
gains `net_service`, `syscall::Table` gains `dispatch_free`,
`TransmitBacklog::offer`, `PinnedDescription`'s documented contract), so
every OS object is rebuilt against this SDK.

## What it adds

- **Rows** (`src/user/runtime/dispatch_policy.hpp`): every Linux row whose
  family is `fd`, `vfs`, `pipe`, `poll` (and `unix`, `tty`, `net`, which the
  runtime names from the descriptor or the socket call) plus `getrandom` is
  unlocked on the ten profiles; the native table gains the same families
  (`close`, `dup*`, `fcntl`, `fstat*`, `ioctl`, `getdents*`, `readv`,
  `writev`, `open*`, `stat*`, `rename*`, `unlink*`, `mkdir*`, the metadata
  calls, `poll`, `select`, the socket calls, `pty_pair`, `getrandom`). The
  converted families are `identity clock file_io futex sleep mm cow_fault
  affinity fd vfs pipe unix tty net poll`. Socket calls have no generated
  Linux row: the route recognizes them (`linux_socket_family`: AF_UNIX
  pathname, pair and message calls are `unix`, the captured UDP, TCP and
  legacy socketcall calls `net`).
- **Route** (`route_io`, entry.cpp): a newly trapped call of an I/O family
  runs free when its caller has no sibling thread, owns no call in progress
  (a wait object, a console wait, a TCP immediate call, a VFS continuation)
  and names no console descriptor; otherwise it is a bail-out (to the lock,
  counted apart). ppoll and pselect6 with a signal mask stay bail-outs (the
  mask is signal state). A continuation of a converted family's call (a pipe
  or PTY wait's resume) runs under the lock and counts as a bail-out of that
  family (`refine_held_route`).
- **Free calls share the locked dispatcher** (`free_call`): the native
  dispatcher in its free mode, the Linux bootstrap with it, and for `net`
  calls the TCP immediate runtime and the captured Linux UDP operations, as
  the locked path calls them. The builtin syscall table serves a free call
  through its direct handlers only (`Table::dispatch_free`; registration now
  publishes the direct pointer with release order and nothing unregisters).
- **Retry under the lock** (`smp::request_locked_retry`, kernel_section.hpp):
  a free handler that reaches work still under the BKL before any side
  effect asks for the whole call to run again under the lock; the step drops
  the free result, takes the lock with the frozen check and dispatches the
  call as a bail-out. Used for: a background terminal call (job-control
  signal or park, `tty_check`), the terminal association requests
  (TIOCSCTTY, TIOCNOTTY, TIOCSPGRP, TIOCGSID, TIOCGPGRP:
  `terminal_request_gate`), a builtin number without a direct handler, a
  poll of a console descriptor, and a namespace operation that meets the
  exclusive holder (a mount) of `vfs_namespace` (`enter_operation`).
- **SIGPIPE** of a free pipe or TCP write is owed (`owe_free_sigpipe`) and
  queued by the step under the lock once the call returned, before the
  result is published (signal queues stay under the BKL until WP7b).
- **Network service gate** (new `include/ok/net/service_gate.hpp`, class B
  rank `net_service` 12, below `vfs_namespace`): the UDP and TCP services,
  `TcpStreamWaits`, the UDP receive owners, the TCP immediate runtime, the
  Ethernet executor and the link poller run under one gate instead of the
  BKL. Socket calls (free or locked), their resumes and signal
  interruptions, the housekeeping UDP prunes and scans, process exit and exec
  teardown of socket state, a last release of a socket description, socket
  readiness and poll channels, and `Kernel::poll_network` enter it
  (re-entrant per CPU: `ServiceScope`). Operation-local failure sinks publish under
  `runtime_status_lock` after the final description release. The transmit backlog stays under
  `net_stack`, taken inside the gate (`TransmitBacklog::offer` is the one
  try-transmit both the kernel and the model run).
- **Bottom halves and the poller**: `drain_platform_irqs` drops
  `require_exclusive` and drains inside free calls too; a free call's device
  wait halts on its line like a lock holder's (WP6 polled); a secondary
  CPU's step drains its pending lines without the lock once userland runs
  (before admission it still only tries the lock: boot attaches drivers
  under it); CPU 0's loop releases the lock around the drain and
  `ok_poll_network` once native userland started (not in the
  `smp_sections=n` arm).
- **Descriptions** (`descriptions.cpp`): the `check_exclusive` markers of
  allocate, install, retain, release, close, the reserved install and the
  pipe read/write go: their state is under `files`, `ofd_table` and `pipe`
  (WP5), a last release's provider, PTY, socket path and shared-file
  releases run under their own locks, and its TCP/UDP close under the
  network gate. The release failure record takes a leaf lock
  (`resource_failure_lock_`). The pipe endpoint audit scans the table only
  under `ofd_table` (the table moves without the BKL now).
- **Terminals** (WP5 open items): `terminal_job_facts`, `terminal_check` and
  `controlling_terminal` read under `tty`; the hangup record
  (`remember_hangup`) is written under `tty` with the session leader pinned
  (`ProcessPin` and its `task`), its readers moved under `tty`; the outbox is
  left to housekeeping in a free call (`tty_drain_outbox`), which wakes a
  master writer stopped at a full outbox. `/dev/pts` entries are copied
  under a leaf lock (`TerminalNamespace::lock_`).
- **Last tty read attempt** (WP5 open item): before the eighth attempt
  (which dequeues while it stages) the whole destination is checked again
  (`uaccess::user_range` with write, which resolves withheld pages); a bad
  buffer fails EFAULT with the input kept (`read_pty_prepared`'s new
  `writable` argument, the console read likewise).
- **Wait indexes** (`PollWaitIndex`, private.hpp): atomic identity words
  (object before pid, pid cleared first) and each thread's entry at its
  entry-stack lease slot (`lease_wait_slot`): a free arm writes only its own
  entry. Poll, pipe read/write, PTY, child and native UDP waits use it.
- **Origins** (`native_syscall_origin.hpp`): the UDP/TCP record calls check
  the network gate instead of the BKL; `resolve` ignores an empty identity
  before its owner check. `watch_channel` loses its BKL marker (the caller's
  own CPU slot is checked).
- **VFS**: `enter_operation` loses its BKL marker; RAM nodes report
  `concurrent_io` (data and metadata under the node lock), so RAM file I/O
  joins the WP6 free file path.
- **Console text**: each CPU stages its diagnostic text and the console takes
  it a whole line at a time (runtime.cpp `emit_text`, `flush_emit` at the end
  of every step and of the report). Free CPUs' `OK_NATIVE_*` lines otherwise
  split CPU 0's `OK_SMP_AFFINITY_BROKEN` lines (seen on aarch64 and rv64 at
  4 vCPUs: the runner found no line naming the pinned child).
- **Evidence**: new line `OK_SMP_KERNEL_FREE_FAMILY_CPUS scope=hardware
  <family>=<CPUs that ran it free>`.
- **A pin's last release without the BKL** (`drop_route_pin`, entry.cpp):
  WP6 took the BKL when a route's pin held a description's last reference (a
  sibling closed the slot during the call). Each part of that release now
  runs under its own lock (provider gates, `tty`, `ofd_table`, the network
  service gate), as a free close's does, so the step drops every pin
  without the BKL.

## Fixes in the integration round

- **A free poll published its wait before arming it** (lost wake). The
  wave C run's 4-vCPU aarch64 and rv64 gates timed out; replayed here, the
  aarch64 4-vCPU stress gate hung in 4 of 8 runs. A thread-state dump (a
  temporary, uncommitted report line) showed a stress worker blocked in
  poll with its registration active and no channel link, on a pipe that
  held its child's answer. `begin_readiness_wait` published its
  `poll_waits` entry before `arm_poll` registered the wait; housekeeping's
  `prune_poll_waits` (under the BKL on CPU 0, no longer serialized with the
  free arm) saw an entry whose ticket was not yet the thread's, took the
  poll for replaced and cancelled it under its arm, freeing the object and
  releasing the link the arm had just made. The entry is now published
  after the arm, as the pipe, PTY and child waits already do (their arms
  publish last). With the fix the same gate passed 6 of 6 repeats and the
  full matrix below.
- **`-Wdangling-else`** in the step's locked dispatch chain broke the
  hosted runners that compile the runtime without `OK_STEP_SIGNALS`
  (`test_linux_*`, `test_kernel_services.py`, `test_console_input.py` and
  others); the guard is now an empty free branch.
- **A pin's last release** leaves the BKL (above).

## Audit of the flipped handlers

| Path | State | Protection |
|---|---|---|
| route | the caller's slots, wait indexes, console epoch | own thread (single-threaded caller); atomic index words |
| descriptor table, descriptions | slots, references, reservations, endpoint counts | `files`, `ofd_table` (WP5); single-threaded caller for the runtime's raw slot reads |
| last release | provider node, PTY table and `/dev/pts`, socket path, shared files, TCP/UDP | provider locks or gates, `tty`, `ofd_table`, `shared_files`, network gate; failure record: leaf lock |
| pipes | ring, counts, rights | `pipe`, `ofd_table` -> `pipe` (WP5); waits: lease-slot index, `task`, `wait_hash` |
| AF_UNIX | endpoints, rights, GC | `ofd_table`, `pipe` (WP5); `collecting` claimed under `ofd_table` |
| PTY, tty | PTY table, terminals, job facts, hangup record, outbox | `tty`; leader pinned; outbox sent by housekeeping |
| console | lease, leader's record | bail-out (reads another process's record) |
| poll/select | poll objects, channel links, mask record | object pool lock, lease-slot index, `wait_hash`/`task`; mask record owner-indexed; ppoll/pselect6 with a mask: bail-out |
| VFS | namespace, RAM topology, providers | `vfs_namespace` shared (exclusive holder: retry), `ram_topology`, node locks, provider gates (WP5) |
| UDP/TCP | services, waits, executors, immediate runtime, origins | network service gate; `net_stack` for the backlog |
| builtin table | handler entries | direct handlers published with release order, never removed |
| signals | SIGPIPE, job control, terminal association | owed and queued under the lock, or retry under the lock |
| getrandom | entropy source | the source's own gate (OS virtio-rng `block_request`) |
| bottom halves | IRQ lines | router `running` flag per line (WP5), ranks from `device` up |

## Deviations from the specification

- **The network services are under a class B gate, not `net_stack`.** Spec 2
  puts them under the class A `net_stack` (38). The socket operation bodies
  copy user memory (and may resolve a withheld page under `mm`) between
  service calls, which no class A holder may do; one class B gate
  (`net_service`, 12) serializes every socket call, socket wait and the
  poller instead. Socket calls of different CPUs therefore do not run in
  parallel with each other, only with everything else. The rank is new; no
  ABI or UAPI number changes.
- **Callers with sibling threads bail out** for every I/O family. The
  runtime's descriptor paths (pipe, PTY, console, readv/writev, mmap of a
  file, the native dispatcher) read the caller's slots and keep raw
  description pointers; only the caller's own thread changes a
  single-threaded process's slots. Pinning every one of those paths is left
  for a later package; WP6's pinned file I/O path stays free for every
  caller.
- **The console stays under the lock** (bail-outs): its lease checks look up
  the lease leader's process record.
- **Continuations run under the lock**: a pipe, PTY, poll, child or socket
  wait resumes under the BKL (its wait objects, prunes and signal
  interruption are lock state until WP7b); they count as bail-outs.
- **Free calls ask to run again under the lock** (above) instead of taking
  it in the middle of a handler; the retried call counts as a bail-out.
- **The native VFS stat continuation** has no live begin/resume path in the
  runtime (only its capture records, which are lease-indexed and staged by
  the owner since WP4a); its prepare and cancel stay exclusive (exec, exit).
- **A sibling's unmap can still lose the last tty read attempt's bytes**
  between the destination check and the copy-out, as Linux's `tty_read`
  through its kernel buffer; a single-threaded reader cannot lose them.
- **No hosted model of the poll publication race.** The runtime's poll
  arm and `prune_poll_waits` run only in the full runtime harness, which has
  no multi-CPU mode; the fix is qualified by the 4-vCPU gate repeats above.
- **The UDP receive owner store's lookups** (`linux_udp_receive_object`)
  originally read identity words without the gate during syscall routing.
  Routing and exec preflight now take the network service gate because
  another CPU can publish or retire a member during the scan.
- **Housekeeping on CPU 0 sends the terminal outbox** for free callers, so a
  PTY ISIG signal or SIGWINCH arrives at CPU 0's next pass (a tick at most).
- **The spec row is not met in full**: the console and the native VFS
  continuations stay under the lock (above), and calls of a multi-threaded
  caller, continuations and ppoll/pselect6 with a signal mask are bail-outs.
  `BKL_FAMILIES` is 0 for the converted families because a bail-out counts
  apart (`OK_SMP_KERNEL_BAIL_FAMILIES`), not because every call of them runs
  free.
- **WP5 items not taken up here**: one `ram_topology` per VFS, no
  journalled-ext4 per-mount gate (nothing mounts it), ENOBUFS on a full
  transmit backlog, and the stress boot without a NIC (only `udp_nolink`
  rounds; the OS net probe exercises a link).

Left for the next packages: WP7b takes the signal state off the BKL, which
the free SIGPIPE, the background-terminal signals, ppoll/pselect6 masks and
the wait continuations (their signal interruption) wait for; pinning the
runtime's descriptor paths so that multi-threaded callers run free, and the
console's lease lookups, have no package in the spec yet (candidates for
WP7b with the process-record lookups, or a follow-up). WP7c deletes the
section machinery and renames the option.

## Tests

- `tests/host/descriptor_race_tests.cpp` (`test_descriptor_races.py`, ten
  profiles, `OK_HOSTED_LOCK_MODEL`, `OK_LOCK_DEBUG`): the close vs pinned
  read, pipe no-lost-wake, unix GC vs send and tty commit retry races now run
  with the kernel-lock check armed (`FreePaths`): a site that still needed
  the BKL counts `bkl_asserts` and fails (before WP7a the close and pipe
  paths did). New: `poll_watch_versus_wake` (a poll registers, links its
  channel through `watch_channel` from its CPU slot and then checks, against
  a writer's wake: never a lost wake, both orders occur) and
  `tty_last_attempt_keeps_input` (seven overtaken commits, then a failed
  destination check: EFAULT, every byte still readable).
  `close_versus_pin_drop` (WP6) runs armed as well, and its kept pin's
  reset runs the last release without the BKL.
- New `tests/host/net_service_gate_tests.cpp` (`test_net_service_gate.py`):
  `ServiceScope` nesting and rank; two senders offering datagrams through
  `TransmitBacklog::offer` under the gate and `net_stack` against a poller
  reaping the NIC ring and flushing: every frame delivered once or refused
  (ENOBUFS), per-sender order kept, counters consistent, never two CPUs in
  the gate.
- `tests/host/static_dispatch_tests.cpp`: the WP7a rows, families and native
  numbers.
- OS (patch): `scripts/test_smp_stress.py` requires the WP7a families at
  `BKL_FAMILIES = 0` (they join `CONVERTED_FAMILIES`) and, with two or more
  vCPUs, `fd vfs pipe unix tty net` free on two or more CPUs
  (`OK_SMP_KERNEL_FREE_FAMILY_CPUS`, `SPREAD_FAMILIES`); the probe's pipe
  round waits in `poll()` for each answer; `tests/tools/test_smp_stress_runner.py`
  and `docs/qualification/SMP_STRESS.md` follow; the virtio poll comment is
  corrected. The scratch `scale/checks.py` applies the same rules to runs
  that print the new line.

## Validation

Kernel sources: the replayed wave C commits plus this round's fixes
(`e21d6ab`, `0ec81a8`, `819eede`, `828c78b`; later commits change
documentation only); OS `c7c6a34` (the paired `test_smp_stress.py`,
`smp_stress.c` and virtio comment change). Logs stay outside the tree
(`~/.cache/smp-scaling/waveC/WP7a/logs/{r1,r2,r3,r4,diag}`); receipts in
ObfuscationEvidence.

- **The 4-vCPU hang** (aarch64, debug, `--user-hotplug`): before the poll
  fix 4 of 8 runs timed out (`RuntimeError('timeout waiting for the
  guest')` after 600 s; `r1` rep2 and rep3, `diag` d2 and e1); with it 6 of
  6 diagnostic runs and every gate below passed.
- **Stress gates** (`r3`, the WP6 matrix): on x86_64, aarch64 and rv64
  debug `--user-hotplug` at 2 and 4 vCPUs, release at 2 and 4,
  `futex_smp_atomic` at 2, `smp_hotplug_test` with `--require-hotplug` at
  2, `smp_sections=n` at 2; x86_64 also the stress probe at `-smp 1` and the
  CPU sysfs probe at 4; arm32 (UP) the stress probe and the CPU sysfs probe
  at 1: 25/25 pass and `scale/checks.py` ALL-OK (every check counter 0,
  `max_lock_depth` at most 6, `unqueued=0`, every converted family, the I/O
  families included, never under the BKL and free on every CPU, the bail
  families adding up to `bail_outs`, the `smp_sections=n` runs with nothing
  free). The aarch64 and rv64 streams started at `819eede` and
  `828c78b` (the console flush) landed while they ran, so `r4` repeats their
  debug `--user-hotplug` runs on `828c78b` (2 vCPUs once, 4 vCPUs twice):
  6/6 pass, ALL-OK. x86_64 at 4 vCPUs (`r3`): `free_syscalls=66577
  bkl_syscalls=41011 free_concurrent=29106 max_free_parallel=4
  bail_outs=10475` (WP6: 19738 free, 77743 locked); the locked families
  are `signal process wait hotplug other`, bail-outs `pipe` 5315 (callers
  with siblings, continuations), `mm` 4356, `file_io` 357, `affinity` 240,
  `tty` 123, `fd` 66, `vfs` 18.
- `xmake test` at `-smp 1` on the ten profiles and at 2 and 4 on x86_64,
  aarch64 and rv64: 16/16 `OK_TEST_PASS` (at `819eede`); the fast lane
  (x86_64, arm32, ppc) again on `828c78b`: 3/3.
- Distro boots of the ten profiles at `-smp 1` (`distro10.sh`, on `828c78b`): 10/10.
- OS net probe (fast lane x86_64, arm32, ppc; a NIC, `--net_probe=y`),
  clean and with 10% TCP loss: 6/6 `verdict=pass` (link, ARP, ping4,
  IPv6, ping6, TCP 8192 bytes echoed), on `828c78b` (and on the replayed
  commits before the poll fix).
- Hosted suite: 179 pass, 0 fail, 59 not run (inputs, quarantine, ext4
  fixture), counting the 22 runners rerun after the `-Wdangling-else` and
  console fixes (the first pass failed them on those two; one of them,
  `test_shutdown_cross.py`, also on an internal compiler error under load).
  `test_descriptor_races.py`, `test_net_service_gate.py`,
  `test_static_dispatch.py` and `test_group_transition.py` pass on ten
  profiles.
- `test_net_runtime.py --sanitize`: 18/18.
- OS `tests/tools/test_smp_stress_runner.py`: 7 tests OK.
