# Locking

This document describes the kernel's lock order: the classes, every rank, the
paths that still take the big kernel lock (BKL) and the checks that enforce
the order. `docs/modules/smp.md` covers the CPU side (bring-up, IPIs,
interrupts, hotplug). `docs/qualification/SMP_SCALING_WP*.md` records how
each package of `feat/smp-scaling` moved its state under these locks.
[Lock order in short](locks.md) is the summary.

[RCU readers](rcu.md) borrow immutable objects on one CPU. No serving
acquisition, user copy, wait or switch may occur inside a reader. The
rank-49 coordinator lock is absent from reader entry, exit and checkpoints.
Blocking gates and faultable user accesses refuse a reader before touching
protected state. The mm, signal, mapped file and network scopes borrow an existing hold
only on its owning CPU. Otherwise they must acquire or trap. Infallible
blocking lock, quiescence and switch paths trap on reader misuse. Try
operations remain available. Lock-debug builds also refuse class A holders
at wait admission, including RCU synchronization and barriers.

## Classes

Every ranked lock is an `ok::smp::LockRank` (`include/ok/smp/lock.hpp`). A CPU
takes ranked locks in strictly increasing rank. Ranks below `files` (30) are
class B and ranks from `files` up are class A (`lock_class`,
`first_spin_rank`).

- **Class B (serving).** The holder may wait: for a device, for a user copy
  (`copy_*_user`), for `quiesce_root`, or for a higher-ranked class B gate. A waiter
  spins with the CPU marked `SPINNING` and serves its pending interrupts on
  every pass, so a holder waiting for a device line routed to the waiting CPU
  is not stalled behind it. Re-entry on the owning CPU returns
  `Status::busy`. `ServingGate<R>` and `SharedGate<R>`
  (`include/ok/smp/gate.hpp`) implement the pattern; the BKL's serving acquire
  (`lock_kernel_serving_interrupts`) and the ext4 operation gate follow it as
  well.
- **Class A (spin).** A `RankedSpinLock<R>`. The holder touches memory for a
  bounded time only. It never waits for a device, a gate, another CPU or a
  user window, and never runs `copy_*_user`. The one exception is
  `uaccess::with_user_word` (one word, no fault, inside its own kernel window),
  which futex compare-and-queue uses under a bucket lock. `lock()` does not
  serve interrupts.
- **I1:** no class B acquisition while any class A lock is held.
- **I2:** no device wait, user copy, quiesce or hotplug wait while any class A
  lock is held.

  Both follow from the ranks (every class B rank is below every class A rank)
  and are also counted on their own (`class_asserts`).
- **W0:** a wait that another CPU must end releases the BKL and the signal
  gate first, if its caller holds them, and takes them again in rank order
  afterwards (`wait_unlocked`, `quiesce_group` through
  `RuntimeQuiesceHost`). The waiter revalidates what it found before the
  wait.

`FineLock<R>` is the real `RankedSpinLock<R>` on profiles that start secondary
CPUs and in hosted race tests (`OK_HOSTED_LOCK_MODEL`). On the seven UP
profiles it is `UpLock<R>`, which keeps the owner word and the order checks
under `OK_LOCK_DEBUG` and compiles to nothing otherwise. UP paths need only
flag swaps and loads and stores, including on i386.

On SMP, a `SharedGate` reader publishes on its own cache line and rechecks
the ticket counters before entering. A writer takes a ticket before checking
all reader flags. Sequentially consistent publication and checks keep the
two sides from missing each other. A reader arriving behind a writer also
takes a ticket. It publishes its flag before passing the turn, so adjacent
readers may run together and the next writer must wait for them. Try calls
cannot jump the queue. Waiters continue serving interrupts. Native modules
import `fs::name_gate`, so `shared_smp_state` selects the same layout and
ticket operations for a module without the kernel's startup define.

## Rank table

| Rank | Lock | Class | Instances | Protects |
| --- | --- | --- | --- | --- |
| 10 | `big_kernel` | B | 1 | The BKL paths listed below |
| 12 | `signal` | B (shared gate) | 1 | Signal actions, queues, masks, altstacks, signal waits, poll masks, owed kernel signals and POSIX queue transfers |
| 13 | `timer_owner` | B (gate) | per process slot | Interval and POSIX timer state on the CPU using the row |
| 13 | `net_service` | B (shared gate) | 1 | UDP and TCP services, their waits, the link poller, delayed NIC IRQ binding and the interface configuration (WP7a; net-config) |
| 14 | `socket` | B (gate) | per UDP receiver or TCP pair | Queue ownership or both transport rings while copying |
| 14 | `vfs_namespace` | B (shared gate) | per VFS | Mount table and mount crossing, exclusive for mount changes and archive import |
| 15 | `net_publish` | B (gate) | one per protocol | UDP message allocation or a TCP work tree update |
| 15 | `ram_names` | B (shared gate) | 1 | Shared for RAM, ext4 and FAT name commits, exclusive for the final attempt after four conflicts |
| 15 | `storage_poll` | B (gate) | 1 | Registered device waits and exact ticket completion |
| 16 | `ofd_position` | B | per description | Offset and append mode during one file slice or seek |
| 17 | `file_write` | B (gate) | 127 | Chunks within a file write slice across open descriptions |
| 18 | `mapped_file` | B (gate) | 1 | Ordinary shared mapping index, provider data I/O, size changes and write-back |
| 19 | `fs_provider` | B (gate) | per filesystem | Every node operation of ext4, journalled ext4, simplefs and FAT |
| 20 | `block_request` | B | per block device | One in-flight virtio-blk or virtio-rng request (OS drivers) |
| 21 | `shm` | B (gate) | 1 | Named mapping owners, mapping publication, fork, teardown and truncate invalidation |
| 22 | `mm` | B (gate) | per process | VM records, `native_space` publication, brk, memory limits, `dead`; held across `quiesce_root` |
| 23 | `console_writer` | B (gate) | console | A whole write or writev through its last flush, and the echo around it. Input only tries it. Page resolution runs outside the gate (`tty.md`) |
| 24 | `audio` | B (gate) | single output | Playback lease, open records, counters and driver calls. Poll loads a 32-bit ready mask. User copies and pinned file wakes run outside the gate. |
| 30 | `files` | A | per process | Descriptor table, reservations, cwd, umask |
| 32 | `ofd_table` | A | 1 | Description allocation and references, per-UID pipe capacity, POSIX record locks and their wait graph, AF_UNIX endpoints, rights records and their garbage collection marks (shutdown checks live endpoints and reservations under one hold); the desktop objects (epoll registrations, eventfd counters, timerfd timers, signalfd masks, flock locks, `desktop-abi.md`), whose parking calls register their wait (task, wait_hash) inside the hold; a timerfd reader arms its wait deadline (deadline) after the hold |
| 34 | `pipe` | A | per pipe | Ring, sender ranges, shutdown, reader and writer counts, prefix revision and on-demand pages (inner lock `page_pool`) |
| 36 | `tty` | A | 1 | PTY transport, every terminal, console input, terminal namespace |
| 38 | `net_stack` | A | 1 | Ethernet executor and outgoing queue |
| 39 | `ram_topology` | A | per owning VFS | Parent links, entry lists, hash buckets, list cursors and the hard link entry pool of its RAM trees, index construction and locked lookup fallback |
| 40 | `page_cache` | A | separate | Mapped file reverse links, dirty lists and deferred retirement. A separate lock serializes weak archive page publication. The ext4 storage cache itself stays under `fs_provider` |
| 40 | `event_queues` | A | 1 | Which event queues exist; one queue's lock (`event_queue`) nests inside |
| 40 | `sysv` | A | 1 | System V segments, semaphore sets, queues, messages, their waiters and undo rows. Never nested with a page cache lock. Inside it ticket completion (`task`) and segment pages (`shared_files`, `page_pool`). User copies run outside |
| 41 | `mqueue` | A | 1 | Queue names, status, page reservations and notification ownership. Copies and wakes run outside. |
| 41 | `inotify` | A | 1 | Weak watches, staged records and instance queues. Never nested with the window lock. Copies and wakes run outside. |
| 41 | `event_queue` | A | per queue | One event queue's operations and its reader (`event-queue.md`). Attempts, copies, epoll registration and wakes run outside |
| 41 | `window` | A | 1 | The window service: connections, desktops, windows, buffer records, unread events (`window-service.md`); inside it a file reference (`module_files`) or the lock deadline sample (`monotonic_clock` on UP) |
| 42 | `futex_bucket` | A | 64 | Bucket list and sequence; compare and queue in one hold |
| 43 | `futex_bucket_second` | A (via `lock_as`) | | The higher-index bucket of WAKE_OP or CMP_REQUEUE |
| 44 | `module_maps` | A | 1 | Driver-backed user mappings: the areas of module file mappings, their generations, pins and zap counts (`module-files.md` row 15); inside it a file reference (`module_files`) and the backend's translation writers (`arch_spaces`, `page_pool`) |
| 45 | `module_files` | A, leaf | 1 | Native modules' character regions, device nodes and module files: slots, generations, reference counts (`module-files.md`) |
| 46 | `task_table` | A | 1 | Slot allocation and release, id counters, lineage (parent, children, process group, session, controlling terminal), group enumeration, snapshots, the audit |
| 47 | `file_requests` | A | 1 | Sleeping position and writer owners, wait registration and removal |
| 47 | `driver_domain` | A, leaf | 1 | The graphics service of a driver domain: requests, open files, mappings, page sets and the damage of the picture (`liblinux.md`). Copies, wakes, page allocation and descriptor changes run outside |
| 48 | `device` | A | per driver | Driver rings and UART FIFO access, the lowest rank a bottom half takes |
| 49 | `module_rcu` | A | 1 | Kernel and module [RCU](rcu.md) membership, grace periods and callback lists |
| 50 | `wait_hash` | A | 64 buckets, one link allocator and one lock per entry stack slot | Bucket links; page free lists of the links; pipe continuation publication. The three kinds are separate holds that never overlap. The per-channel wake-sequence counters (EPOLLET, `desktop-abi.md`) are lock-free atomics `wake_waiters` bumps before it takes a bucket |
| 51 | `module_workqueue` | A (word lock) | per work queue | A module work queue's items, running slots and workers |
| 52 | `task` | A | per process slot | The PCB's dynamic state and up to 32 TCBs: run state, `on_cpu`, `queued_cpu`, probe, frozen, pending exit, affinity, CPU residency, user time and reaped child totals |
| 53 | `timer_index` | A | 1 | Changes to wall timer and review membership |
| 53 | `module_wait` | A (word lock) | per object | A module wait queue, completion or mutex |
| 54 | `deadline` | A | 1 | Thread deadlines and the expiry cursor |
| 55 | `timer_queue` | A | one per slot partition | Process deadlines and that partition's published minimum |
| 55 | `module_tasks` | A | 2 | Kernel task states, registry and run queue. A separate lock covers work queues and module submission counts. |
| 56 | `run_queue` | A | per CPU | Active tree, virtual clock, handoff hint, closed flag and count mirror |
| 57 | `module_timers` | A | 1 | Native module one-shot timers (a deadline-ordered list) |
| 58 | `ipi` | A | | Reserved |
| 60 | `entry_stack` | A | 1 | Kernel entry-stack lease records |
| 62 | `mm_retire` | A | 1 | Address-space quarantine; entries are popped here and destroyed after unlocking |
| 63 | `tlb` | A | | Reserved |
| 64 | `arch_spaces` | A | per backend | Address-space slots, space ids, TLB generations (x86_64, aarch64, rv64) |
| 66 | `shared_files` | A | 1 | memfd and named file tables, mount charges and retirement ledgers |
| 68 | `object_pool` | A | per pool | Pages and bitmap |
| 69 | `kernel_mappings` | A | 1 | Native modules' kernel mapping window bitmap and records |
| 70 | `page_pool` | A | 1 | Native page pool quotas, counters, descriptors, pins |
| 71 | `module_pages` | A | 1 | Native modules' page-run reference counts (`module-services.md`) |
| 72 | `slab` | A | 1 | Slab allocator |
| 73 | `reclaim` | A | per allocator | Idle file caches, provider exclusion and clean eviction. Drop the frame lock before taking this lock |
| 74 | `frame` | A | 1 | Frame bitmap, per-CPU free index hints, counts, promises and generation |
| 75 | `promise` | A | per CPU per allocator | Reserved user credit, reusable backing and recalled active promises |
| 80 | `irq_router` | A | 3 | Separate locks for routing, timer histograms and seat posts, the lowest rank a top half takes |
| 82 | `realtime_clock` | A | 1 | Realtime anchors |
| 84 | `monotonic_clock` | A | 1 | Clock initialization; every sample on the UP profiles |
| 86 | `affinity_report` | A, leaf | 1 | The scheduler's broken-affinity ring (WP7b) |
| 88 | `hotplug_request` | A, leaf | 1 | The CPU hotplug request records |
| 90 | `console` | A | 1 | The runtime's console writer |
| 92 | `runtime_status` | A, leaf | 1 | Runtime failure snapshots and publication, including network release errors; whether the runtime failed is an atomic flag |
| 94 | `driver_abi` | A, leaf | 1 | Driver ABI wait queue and slab internals |
| 95 | `pci_message` | A | 1 | Endpoint MSI masking and message destination changes under the IRQ router |
| 96 | `pci_config` | A, leaf | 1 | The PCI configuration address and data registers, taken with interrupts masked (`ok/arch/pci_config.hpp`) |

The lock-debug builds in `scripts/test_smp_locks.py` check this table
against every `LockRank` and its class. Equal ranks never nest. In
particular, `file_io::poll_gate` and the namespace commit gate both use
15. A checkpoint readiness probe may enter the provider and device
gates. It drops them before completing the ticket. The file request
lock (47) protects the ownership queue and never surrounds device I/O.
The window lock drops before a zap, a user copy or a wake. A zap drops
`module_maps` before waiting for CPU windows to close.

Two deviations from the specification's table are in force. The signal state
is under one global class B gate (`signal`, 12) instead of each process's
`task` lock, because delivery and sigreturn interleave user copies with state
updates (`SMP_SCALING_WP7B.md`). The network services are under one class B
gate (`net_service`, 13) instead of `net_stack` alone (`SMP_SCALING_WP7A.md`).
A signal gate holder may tear down socket state, and no network gate holder
takes the signal gate: a free call's SIGPIPE is owed to a per-CPU word and
raised after the call released its gates. A terminating default on a Linux
UDP receive keeps the selected signal under the signal gate and leaves
`net_service` before group exit can drop and retake the BKL and signal gate.

When a signal interrupts a wait, the owner keeps the signal gate from
the interruption decision through handler delivery. Before committing an
interruption the owner checks queue order again under that gate. A preceding
default stop preserves the sleep or poll, its original timeout and the probe
that continue will requeue. This protection starts when the stop is decided,
even while a sibling still holds a file claim. A sibling performing
`rt_sigtimedwait` cannot take the shared occurrence after the owner commits
`EINTR`. The gate is released before user entry and before resuming a
still-pending syscall that may poll a module.

Signal generation publishes the occurrence under the signal gate. Each
task-locked wait snapshot orders it against registration and pick. An
interruptible ticket gets a probe, including while its owner is arming it.
The owner checks pending signals at park and preserves a concurrent probe.
A later pick sees the queue. CPUs already running the group get a return
veto and a remote kick. Only a new pick clears the veto. It applies even
after a repeated call committed its result, up to the user entry check.
An owed kernel signal for an uninterruptible wait gets another attempt
on selection. Only the recipient consumes a delivery ticket.

Both service domains use the ticket order of `SharedGate`. A pending
exclusive request blocks new fast readers. A local holder never upgrades
in place. A timer access that needs the signal queues leaves both locks
and repeats the lookup under exclusive signal ownership. Signal generation,
dequeue, retirement and disposition changes exclude local timer users.
The owner row follows the selected process on migration. Expiry takes
exclusive signal ownership and the timer row before generating a signal.
A signal aimed at a sibling takes task_table for the target lookup. On
dequeue, release the queued-record indication so the next ordinary read
can use shared admission again.
No socket operation nests under a timer row. Changes to the review or
wall-clock sets take 53 and release it before a wake.

Process keys use slot modulo queue count. A setter publishes its queue
minimum at 55 and then checks the other published heads before interrupting
idle. Thread waits keep their tree at 54. Expiry alternates threads with
processes, rotating through the process queues under 54 and taking at most
one 55 at a time. Each tree selects the oldest eligible insertion. Detached
keys carry no ownership across a slot reuse. Service checks the current
owner and expiry time again. CPU 0 remains responsible for parked timers.

The socket path in `net/socket_io.hpp` takes shared admission at 13 and
one receiver or pair at 14. Neither socket path takes the namespace gate
under 14. Lifetime, binding, error reporting, device service and wait
registration take exclusive admission. The OFD and selected CPU slot
remain pinned across a direct transfer. A UDP receiver keeps one of its
two guaranteed slots when empty. The first allocation takes 15. Only
the receiver touches that slot until close or a serialized burst.
TCP checks reciprocal links before using the smaller endpoint index.
It publishes a changed work-tree leaf under 15 and uses atomic bit updates
for shared readiness words. Neither protocol holds 15 during a user copy.
Under shared admission, an empty TCP queue or a UDP service without
receivers permits direct channel wake. Otherwise the exclusive service
delivers the edge before return. A changed TCP deadline also requests
service. No shared holder upgrades while retaining its reader slot.
See [network](network.md) for fallback and counter bounds.

The serialized loopback pass copies UDP into the destination
queue directly. TCP completes the transmit ticket before processing the
segment at its peer. Each reply waits for another iteration, with at most
32 sends per pass. The pass samples time once and checks table deadlines
once. Socket calls can advance both ends on one CPU. Under the same
gate, they wake changed TCP channels once per transfer attempt,
including on a partial write before it parks. The scheduler handles remote
CPU notification. The network poller continues any remaining packets and
handles native stream wait deadlines. A native stream wait also arms a
scheduler probe when its absolute millisecond deadline fits in nanoseconds.
This bounds idle while leaving the network pass to check readiness before
timeout. Linux socket waits use scheduler deadlines. Service callbacks
cannot recursively enter a local transfer. TCP
connections use the object allocator under the service gate. Blocking
TCP calls take the signal gate before the network gate, retain the open
description, link the poll wait and recheck readiness. Dispatch drops
both gates before sleeping. The owner
checks the descriptor installation, endpoint generation and exact wait
ticket before continuing. Accept holds no child reservation across a sleep.
A losing waiter links a new ticket under the same gates.

**Lineage lookup.** With `task_table` (46) held, a PID miss in getpgid
or getsid tests live TIDs under each candidate's `task` (52), one at a
time. The table protects lineage while the task lock protects retirement.
Affinity lookup by TID also holds one task lock at a time. The kernel
lock keeps the returned thread record in place. The scheduler checks
placement and the effective mask while holding `task` for the mask change.
It kicks an excluded remote CPU after releasing `task`.

**Wait observation.** `wait_snapshot` takes the task lock once for thread
identity, state, placement, class, ticket, channel and result. A completed
ticket retains its channel for descriptor binding. Console revocation
completes only the sampled ticket. Thread timers check the sampled TID and
liveness. Pruning checks the stored process lifecycle and the owner's slot,
TID and state. UDP scans keep `net_service` for socket ownership and take
this snapshot for scheduler state.

`observe_wait` asks the same snapshot about one ticket and channel. Fields
read one by one can show a wait that was completed in between as a
replaced one, and its call would start again.

Signal admission treats an armed wait of unknown class as provisionally
interruptible, even under the BKL. Only the owner inspects the continuation
under construction and records its class at park. `probe_wait` checks the
ticket and chooses the current placement under the same task lock. It queues
a parked waiter or leaves the probe for the armed owner's `put_prev` and
kicks a remote owner after unlocking.

**Pipe and UNIX stream waits.** Each entry stack slot publishes a handle,
direction, channel and ticket together. The atomic pid is a scan hint.
Only the owner or its quiescer uses the mutable request, original description
pin and restart binding. A waker needs only the scheduler ticket. The signal
audit uses the recorded class. The owner checks readiness and the origin
under the signal gate before interrupting a call.

CPU 0 prunes before taking the BKL. It takes `task_table`, the publication
lock and one `task` snapshot in that order. A live owner on another CPU may
be rearming and keeps its record. A replacement thread in the same slot
cannot keep a departed owner's pin alive. Exit and exec detach quiesced
owners by identity. The publication lock never nests with a wait bucket.
Detach precedes ticket completion, dropping the pin and freeing the object,
all outside the scan locks.

**Signal interruption.** Generation uses signal state and a wait snapshot
to probe a ticket. Parent notification can hold `task_table` here, so
provider readiness checks such as UDP receive run outside generation.
Under the waiter's `task` lock, `signal_wait`
checks the ticket and either wins, observes a completed matching ticket,
or rejects a stale ticket. A competing completion keeps its wake source
and queues the thread only once. A signal path that already published
EINTR or restart state finishes retiring its continuation. A path that
claims first leaves a competing result to the waiter. User copies and
signal frame publication stay outside the task lock.

**Descriptor tables.** The files lock protects installed pointers, tokens and
bitmaps. Missing leaves are allocated outside the lock and published after
a recheck. Only process teardown frees a published leaf. Shared pins acquire
`ofd_table` inside `files` before taking the reference. Fork uses the same
order for its snapshot. Close drops both locks before provider callbacks.

**AF_UNIX receive.** Preview and commit take `files`, `ofd_table` and
`pipe` in order, dropping all three for copyout. The pipe revision advances
on consumption or removal of a queued rights record. Tail writes leave the
prefix intact. Commit still checks the revision and each reserved slot.

**File locks.** A record grant checks the pinned description under `files`
and holds it through the `ofd_table` update. The runtime keeps the pin
across waits. When a relative lock parks on a range, free and locked
admission use the same task-locked wait snapshot. A competing wake
can complete the ticket while the owner prepares to park.
Whole-file locks use the pinned description directly.
Status flags use one atomic word, so a pipe caller takes no position
lock into wait registration.

**Names in RAM, ext4 and FAT.** The shared `name_gate` (rank `ram_names`) covers
every name change, including direct node calls and trees mounted through
another VFS. RAM takes it before `ram_topology` and the directory locks.
Both ext4 providers take it before operation or update admission, including
for creation and symlinks. FAT takes it before its provider gate for
creation and removal. A device callback re-entering the same FAT or
block ext4 volume returns `busy` before it can wait on the lower-ranked
name gate. After four conflicts the VFS takes the gate exclusive for
the fifth walk through commit. That commit uses the existing hold. Other
RAM, ext4 and FAT name changes can wait across device I/O. Waiting writers
hold off new readers and waiters serve interrupts. Only the number of
attempts is bounded.

In RAM, under `ram_topology` and the locks of the directories being changed:

- `attach_child` refuses a removed parent and a name that exists. The creator
  holds a reference on the node before it has a name. Without one, another CPU
  could remove the file and the creator would return the slot's next file.
- `detach_child` and `move_child` are given the nodes the caller found under
  the names (or none, for a free rename target). A name that has another node
  now changes nothing, and `VirtualFileSystem` resolves and checks again. Each
  repetition means that another CPU's change succeeded.
- `link_checked` is given the inode. As on Linux, the source name may change
  after it was resolved.
- The directory locks cover a fresh check of write and search permission
  for creation, hard link, removal and rename. Removal also locks the victim.
  Rename holds both parents and the source and replacement, taking each
  distinct lock once. Sticky checks see the current owners under those locks.
- A failed creation gives its node up with `discard()`, under the node lock:
  statistics and allocation on other CPUs read the same link count.
- A directory index is withdrawn after every check and before the first
  change, under the same directory locks. Its storage is queued for
  reclamation after the locks and the name gate are released. A refused or
  conflicting change keeps the index.
- A lookup can pass a list position to the same operation's commit. The
  retained directory's revision must still match under the locks before
  any use of the pointer. An edit advances the revision and drops the cursor.
- Only a holder of `ram_topology` can wait for a RAM node lock while holding
  another. An indexed lookup holds the directory lock and only tries the
  lock of the child.
  Enumeration takes `ram_topology` and no directory lock. Full metadata
  requires each child's lock. Name, type and inode need only topology.

A VFS rename calls `rename_checked` with the retained source, the retained
target or its absence, and the callers' access contexts. A mounted RAM tree
uses its owner's topology lock and reports a conflict to the outer VFS.
Both ext4 providers also report changed entries before any mutation. The
VFS repeats resolution and access checks on a conflict. Provider admission,
I/O and cleanup errors end the operation.

A VFS removal passes the retained victim to the provider. Both ext4
providers and FAT check the entry under their operation or update gate.
A different victim triggers a fresh walk before the VFS can remove it.
A provider with only a name-based removal cannot perform this operation.

The ext4 operation gate also covers parent permission checks for creation,
hard links and removal, including the current sticky bit and victim owner
on removal. The mounted metadata provider checks creation and unlink
during update admission before preparing any writes.

`openat` applies the same rule to device nodes whose slot is used again (ptys
and module nodes): it takes the node's generation before the access check, and
the open is refused when the slot has another one. For module nodes the
identity captured during the walk and both answers around the access
metadata query must agree. A second walk checks the name after the first
generation read. The table checks the generation under `module_files`
when it opens the file. A withdrawn module slot has generation zero,
which cannot be used for a checked open.

**Memory pressure.** CPU 0 uses a try-only mm hold per owner under the
housekeeping token. Translation withdrawal drains old windows before
reading the victim's bytes. Check futex buckets one at a time, release
them, then isolate the exact frame under the pool lock. Packed bins
and codec scratch share one `page_cache` lock (40). A bin can return a
frame through `page_pool` (70) and `frame` (74). The inverse path never
enters a bin. The wait-time accumulator takes its own rank 74 lock
outside the allocator locks. Checkpoint submission and the kernel log
file mirror run in the main loop outside reclaim.

**Named shared memory.** A retained RAM node keeps its backing handle
stable. RAM nodes release their leaf locks before entering the store,
including on last close and unlink. Directory listing on this mount holds
`ram_topology` while looking up the sizes of linked files. Truncation holds
`shm_gate` across the mapping walk, resize and any rollback. It takes one
process's `mm` at a time and drops it before moving to another. Rollback
checks the space and translation sequences under `mm` before reusing a
saved directory.
File faults release `mm` after the first lookup, take `shm_gate`, then
recheck the record under `mm`. Shared futex lookup drops its own `mm`
hold for this recovery and rechecks access before taking a key. An
operation that holds `mm` across one or two words looks for revoked records
under that hold; it drops `mm`, restores them and retries, a bounded number
of times.
No shared file spin lock spans a translation update or wait.
The file table reserves mount capacity and marks the file as sizing under
`shared_files`. The sizing owner alone can extend the index beyond the
published page count. It stages index pages, frames and new contents outside
the lock. Readers and mappings can use the old extent and change alias counts
in place. For a long overwrite, reads wait while the writer copies into the
old extent after all fallible checks. The writer publishes the root and size
together under the lock. If the last owner leaves during staging, the sizing
owner rolls back and retires the file.

**File writes.** A runtime transfer first claims the description position
for sequential access and the inode or memfd for writing. A seek or
a record lock relative to SEEK_CUR also claims the position. Record
locks release that claim after sampling the base, before waiting on a
range. Truncation claims the writer. The rank 47 lock protects a FIFO of
owners and contenders. Each request acquires both claims together when
no older request conflicts. A departing request wakes its successors.
The lock drops before provider calls. Only the request record holds
claims between slices. When this queue is empty, a scalar RAM write of at
most one transfer buffer can claim the same keys using its syscall pin.
It publishes the owner under rank 47, checks stop admission and wakes
contenders on release. A blocked admission or an older request uses the
ordinary continuation path. RAM sync completes under the descriptor pin.

Fork checks reference capacity and retains its descriptor snapshot under
one hold of `files` then `ofd_table`. A failed fork drops the snapshot
outside those locks. Unpublished open reservations stay with the parent.

The descriptor lookup releases `files` and `ofd_table`
before taking any serving lock. Ordinary writes take `ofd_position` and
then one writer gate. Linux positioned writes hold `ofd_position` only
to sample `O_APPEND`, releasing it before taking the writer gate. Native
positioned writes take the writer gate directly. No writer takes a
position lock inside that gate.

The retained node address or memfd slot selects the gate. Independent
opens of one node share it. A collision makes unrelated writes wait.
The gate spans the chunks of one slice, including intermediate copies.
Each provider releases its own locks before the next user copy. Fault
recovery can therefore take `mm` (22) and must release it before the
next provider operation (19). A copy fault ends the request and releases
the gate with only the completed prefix written.

The extension shutdown preflight reads link ownership under `net_service`
so a concurrent first link activation cannot change it during the callback.

Interface configuration (net-config's `EthernetInterface::set_ipv4`,
`clear_ipv4`, `add_route4`, `remove_route4` and `set_up`, reached through
the Linux interface and routing ioctls on a socket) is network service state.
The executor, the UDP source selection and the TCP runtime read it under
`net_service`, so it is written there too. A Linux ioctl is an `fd`-family
call that runs free, so `linux_bootstrap.hpp` enters the gate around the
request (`ServiceScope` nests on the locked path, which already holds it).
The request copies `ifreq`, `ifconf` and `rtentry` records from and to user
memory under the gate, which a class B gate allows. It takes no other lock:
the interface's address, routes and neighbour table have no lock of their
own, and the transmit backlog (`net_stack`, 38) is not touched.

**Module memory (GPU plan K1).** `ModuleMemory` (`module-services.md`):

- a module's heap account is charged only under `slab` (72), and its page
  account only under `frame` (74);
- a page run's reference count changes under `module_pages` (71), whose
  last release returns the run under `frame` (74) inside it. It is a lock,
  not a compare-exchange, for i386.

Module code may call these from any CPU, outside interrupt top halves.

**Module mappings (GPU plan K1 row 3).** `KernelMappings` takes
`kernel_mappings` (69) alone, for the window bitmap and the records; it
writes window entries and invalidates TLBs outside it, and a shootdown's
wait for other CPUs holds no lock.

**Blocking contexts (GPU plan K1 rows 8 to 11).** The objects a module
embeds (wait queues, completions, mutexes) carry a word lock
that `WordLock<rank>` takes with an atomic exchange and records under its
rank in lock-debug builds, so their layout does not depend on the build.
A wake takes `module_wait` (53) and inside it `module_tasks` (55). One
`module_workqueue` word lock (51) covers the items, runs and cancels of every
work queue, because an item can go from one queue to another. It is held
while a new item wakes a worker, and around `module_timers` (57) while
delayed work is armed, disarmed or handed over by its timer, so an item is
always with its timer or on a queue. `module_timers` is not held across a
wake; timer, work and RCU callbacks run with no lock held; no lock is held
across a task switch. The IPI to the task CPU is sent after `module_tasks` is
dropped.

**Macros and layouts.** `FineLock` is a spin lock where `OK_ARCH_SMP_START` is
defined and a smaller word elsewhere, so the macro decides the layout of
exported objects such as `memory::FrameAllocator`. The SDK carries it since
2026-12-29; the export stops when the library has a macro the SDK lacks.
Every freestanding unit that includes `kernel.hpp` refers to
`CurrentKernelLayout::agreed`: with other sizes than the kernel's it does
not link.

**Module files (GPU plan K2).** `ModuleFileTable` (`module-files.md`) takes
`module_files` (45) alone, a `RankedSpinLock` on every profile (its layout
does not follow `OK_ARCH_SMP_START`).
Module operations and wakes run after the lock is dropped. A fresh ioctl,
scalar or vectored transfer on a module file runs free even beside sibling
threads. The route pins the description.
The handler takes a file reference and calls the module with no kernel lock
held. The module serializes itself with its own mutexes and spin locks.
The description's last release drops the file's reference in its unlocked
phase, so a module's `release` runs with no scheduler lock
(it may run under the BKL at process teardown). An interruptible wait inside
a module call asks whether its calling thread must take a signal
(`module-files.md` "Signals"): the pending exit flags and the signal queues'
lock-free hint, then the signal gate (12) taken only by `try_enter`, never
waited for: its holder may be a teardown that waits for the module's own
mutex.

**PTY fields.** The window node pins the master under `files` and
`ofd_table`, drops those locks and acquires `tty` (36) before `window`
(41). Activation can then check membership under `task_table` (46) and
`task` (52). Terminal changes revoke a matching
field synchronously under `window` before publishing the change under
`tty`. Activation publishes the watched group before its final live
member check. A departure looks for that group under its usual table
or task lock. If it misses the watch, the membership check observes the
change. On a match it drops the lock, takes `tty`, checks for survivors
and revokes without holding task locks. It retakes the original lock
and commits the change before releasing `tty`. File notifications
and PTY wakes for a conversion follow both spin locks. Neither key offers
nor engine reads acquire `tty`.

**Driver-backed user mappings (GPU plan K2 row 15).** `ModuleMappingTable`
(`ok/user/module_mappings.hpp`) takes `module_maps` (44). A fault holds the
process's `mm` (22) and `module_maps` to find and pin its area and again
to commit. The module's `fault` runs between, with no lock held. The
table acquires or releases a metadata page under `module_maps` through
`page_pool` (70) when all allocated pages are full or a page loses its last pin.
At commit, `insert_device_page` takes `arch_spaces` (64) and may
allocate a leaf table (`page_pool`, 70). A zap (`native_module_unmap_mapping_range`) holds
`module_maps` across the entire scan, clears translations with `clear_device_pages`
(`arch_spaces` inside) and runs `quiesce_root` after dropping it: it never
takes an `mm`, so a module that zaps while holding its own mutex cannot
deadlock against a fault that holds `mm`. `clear_device_pages` is the one
translation writer that runs without the owner's `mm`; it touches only pages
no record describes, and every other writer of those pages
(`insert_device_page`) holds `module_maps` too. `munmap`, exec, fork and
`mprotect` hold `mm` and take `module_maps` inside. Removal hides the area
under `module_maps` and drops its pin after quiescence, still under `mm`.
Each fault drops its own pin under `module_maps` after leaving `mm`.
The last pin holder runs `map_close` and the file put after dropping
`module_maps`, so removal never waits for a fault callback. A deferred
close runs without `mm`. Fork and range splits run `map_open` under
`mm` after dropping `module_maps`. Exit marks the address space dead under `mm`,
queues ordinary file retirement and drops the gate before detaching module
areas. Window callbacks take `window` after `module_maps` has been released.

`RankedSpinLock::lock_as<R>()` records a different rank for one acquisition,
like Linux `spin_lock_nested`. Only the futex bucket pair uses it.

## Ordinary file mappings

The global `mapped_file` serving gate serializes cached ext4 reads,
writes, truncate, mapping admission and write-back across mounts. This
also serializes unrelated cached file data operations. VM calls into a
provider reuse the hold. A provider still owns its own gate for each
operation. A counted write publishes its accepted bytes to the mapped
frame before giving up either gate. Truncate holds `mapped_file` from
revocation through publication of the new mapped size, including when
the mount must finish freeing blocks later. Both gates drop before a
scheduler wait. Poll and resume need only `fs_provider` because the checkpoint
borrows no VM frames. Never call a provider under `shm_gate`, `mm` or `page_cache`.
A volume that waits for the block slots of another mount holds its own
`fs_provider` gate and polls the parked checkpoint of the other one through
`try_enter_peer`. That entry never waits, so the two gates need no order.
The registry lock of `ok/block/contention.hpp` is a leaf.

A write fault holds mm and takes `page_cache` only to queue its page.
Admission and retirement update the alias links and per-process counts
under the same spin lock. Exit only queues file work. CPU 0 drains a
bounded batch after housekeeping returns, outside `HousekeepingTurn`,
`SignalHold` and the BKL. A caller-owned BKL is released and reacquired
around the drain. Other unlocked VM calls can help after dropping mm.
The periodic storage pass obeys the same budget and defers mapped work
when locked. The gather buffer and write progress belong to `mapped_file`.
The provider runs after the reverse-link walk drops `shm_gate` and mm.

A write-back or shrink walk holds `mapped_file` and `shm_gate`, excluding
alias creation by mmap and fork and keeping process owners alive. It
cannot reuse a retired alias during the walk. Write-back snapshots one
reverse link under `page_cache` and rechecks the slot and address under
the owner's mm. Shrink collects affected owners under `page_cache`, then
scans each live directory under its mm. It stages all revocations for that
owner in a single copy. Only one mm is held at a time. Translation updates
and quiescence finish before the provider write or truncate starts.
Recovery of a revoked page drops mm before taking the file and
shared-memory gates, then verifies the current record.

## Storage and other locks

**ext4 durable writer (storage-durable).** The batch, undo record, journal,
write-back page caches and their charge account are filesystem state under
`fs_provider` (19). Write-back allocates frames and slab entries under
`frame` (74) and `slab` (72) while holding the gate. The storage
housekeeping hook (`fs::run_storage_housekeeping`) runs in CPU 0's main loop
in the window where the loop has released the BKL, and enters the gate
through `commit_due()`; its hook pointer and last-run time are touched only
by that loop. The shutdown seal's `freeze_clean()` takes the gate under the
BKL after every other CPU stopped. The fixed address-space slot tables
(x86_64, aarch64, rv64) are released at shutdown retirement under
`arch_spaces` (64) by `release_idle_tables()`, once no space is live and no
CPU executes user code. A pending [checkpoint](ext4-storage.md#split-checkpoints-on-a-durable-mount)
releases the gate with the transaction frozen. Captured arrivals can help
that generation across turns. Non-parkable arrivals drain synchronously.

A serving gate at rank 15 protects the native list of parked storage
waiters. Registration and removal run outside the position, writer and
provider gates. The step poller tries the list gate and the mount gate,
polls the named device request and releases the mount and device gates
before completing the scheduler wait. Removing a waiter precedes reuse
of its ticket and release of its description.

The ext4 provider gate serializes node table growth and slot reuse.
The identity lock protects the hashes, free and idle lists, ready
orphans and reference counts. The provider binds new pages before
publication and clears an eviction candidate's file cache outside the
identity lock. A split checkpoint keeps every node index stable.

The clean metadata tags and images share the per-mount `fs_provider`
gate (19) with transaction lookup, staging, forget and checkpoint. No
tag or page pointer escapes a gate hold. The root directory owns these
pages for the mount lifetime. Reclaim follows `fs_provider` → `slab` (72)
→ `frame` (74), or takes `frame` directly under the gate. Allocator locks
are released before device I/O. Neither the allocator nor the identity
lock calls back into the metadata cache. Readers cannot pass a pending
checkpoint to inspect old home blocks.

With no staging, dirty pages or undo work, an empty set of ready detached
nodes, counted under `identity_lock_`, can open the provider gate
immediately. A last release therefore either precedes that check or finds
the gate open.
Operations that drain or commit still recheck under the lock.

At the end of each operation or checkpoint step the gate holder copies
the durable report, journal sequence, staged block count and cache state
under `identity_lock_` before releasing the gate. `durable_report()` takes
only that leaf lock and returns the last published snapshot. A diagnostic
can read it during a device wait without entering the gate.

**Inotify.** The RAM topology owner stages changes after dropping RAM
node locks. The ext4 provider takes `inotify` before the identity leaf at
gate handoff and releases it before opening the gate. Neither the
notification service nor the watch index enters a provider. Descriptor
installation and retirement can stage open and close under `files` and
`ofd_table`. Batches publish outside these locks. A blocking read takes
the task and wait locks for registration while holding `inotify`. The
queue head stays reserved during an unlocked user copy. An open lists its
name before it can wait, a creation under its provider's lock, and takes
`inotify` for it only if a watch may match. Event pages are taken and given
back under `inotify` (inner lock `page_pool`), for ext4 also inside the
identity lock. The allocator's reclaim skips the cache of a busy provider
and takes no provider lock. Publication
marks the owed device wake before unlocking and settles it after wakeup.

**Seat wake.** The BKL holder publishes leased input device pointers.
A bottom half on its own line can report newly staged records for one
of those devices. It exchanges the pending flag and sends CPU 0 a device
IPI without touching the seat or taking the BKL. CPU 0 consumes the mark by exchange before
polling the devices under the BKL. A rescue input poll cannot clear it.

**Unranked.** These are outside the order and the lock-debug record:

- The try-only tokens `hotplug_turn` and `housekeeping` (an atomic flag and an
  owner word). Nobody waits for them, so a holder may release and take the BKL
  again; `check_held` works through the owner word.
- The leaf locks that call nothing out: `RamNode::lock_`,
  `VirtualFileSystem::lock_`, `ram_pool_`, ext4 `identity_lock_`, the
  journalled filesystem's locks and `BlockSessions::lock_`.
- The spare channel list lock never nests with a channel bucket lock.
  Wait registration checks that its owner is running without an active
  ticket under the task lock, releases it to unlink stale channels and
  validates again at arm. A busy return preserves the original wait.
  The bucket lock protects both the channel heads and each FIFO. Removing
  its oldest entry promotes a successor under the same lock. Only copied
  tickets and the insertion cutoff pass to the waker after unlock.
  On SMP the empty-bucket wake exchanges zero for zero after publishing
  its serial. The first insertion exchanges in one under the lock before
  rechecking readiness. If the waker sees one it must take the lock.
  Last removal publishes zero. The task lock covers both ticket validation
  and completion. The waker sends one notification per destination CPU
  after each batch.
- Each pending wait bitmap has a writer lock. Readers use the published
  words and recheck the owner. A pipe slot lock can enclose a bit update.

## Process transactions

The selected CPU owns the calling thread. A completed group quiesce owns
the frozen siblings. `ProcessWork` releases signal then BKL and reacquires
BKL while serving interrupts, then signal. No finer lock crosses either
boundary. Forced dispatch, UP and calls without both outer holds keep
the old scope. Runtime steps remain active throughout shutdown admission.

| Section retaining the BKL | Invariant and independent work |
| --- | --- |
| Fork admission | The slot, PID, UID charge, cwd reference, parent identity, credentials and job admission are one reservation. An embryo remains invisible. A selected single-threaded owner copies a nontrivial map and descriptor snapshot under mm or files then OFD. Tiny empty snapshots stay in the admission pass. VM copying holds mm and keeps shm for named mappings. |
| Fork publication and rollback | Under task_table and task, recheck pending exit, freeze, shutdown and job seal before exposing the child, session and group. Vfork can freeze or resume a lender. A sibling can replace the caller's resources, so multithreaded staging retains the outer holds. |
| Exec preparation and commit | Resolve names, credentials, argument bounds and retirement reservations while owning the transition. Concurrent providers permit construction of the unpublished image outside the outer locks. Recheck a superseding exit before replacing threads, signal owners, descriptors, image and /proc state. A provider without concurrent I/O keeps the original scope. |
| Exit claim and cancellation | Claim the group once, settle waits, robust lists and clear-TID stores before tearing down translations. The selected non-borrower drains ordinary descriptions, empty descriptor leaves and the address space under their own locks. The named list stays under shm. Remote exits and borrowers retain the BKL to stabilize the caller and lender. |
| Exit commit | Recompute signal recipients and adoption after the unlocked interval. Retire stacks, terminal, job and special descriptors and publish the zombie and child status without an intervening wait, signal action or parent transition. |
| Wait and reap | Child selection, copyout, consumption, accounting and possible reparenting still form one transaction. The task table covers removing the parent link and unpublishing the child. A step holds up to four final pins until its BKL guard has left. Readers can extend the slot lifetime but cannot rediscover the child. Overflow uses the synchronous release path. |

## What still takes the big kernel lock

The native step (pick, signal delivery, user entry, capture, write-back,
`put_prev`) runs without the BKL on every CPU, CPU 0's userland step included.
An unlocked row in `src/user/runtime/dispatch_policy.hpp` still needs
run-time admission. See `route_linux` and `route_native` in `entry.cpp`. The BKL is taken on these paths:

1. **Boot and CPU configuration.** Boot until `secondary_admission` is set,
   `configure_cpus` and `start_secondary_cpus`.
2. **Modules and extensions.** Module load and unload, driver attach,
   and rebinding of the UDP, TCP and shared-memory services.
   Delayed NIC IRQ binding takes `net_service`. Delayed block and RNG
   binding take the device's `block_request` gate. Playback removal uses
   the audio gate or the BKL during unattached teardown.
   The native module loader (`NativeModuleLoader`: load, load by
   VFS path, unload, device publication, acquisition and release) checks it
   at every entry (`check_bkl("module.*")`); its code publication reaches
   the CPUs that run without the lock through the code generation
   (`docs/modules/native-module-loader.md`).
3. **Mount topology.** Mount, detach, archive import and read-only file
   creation, which also take `vfs_namespace` exclusive.
4. **Power and shutdown.** Shutdown admission, the native shutdown coordinator
   and reboot or poweroff. PID 1 validates PREPARE and COMMIT under the
   BKL on its current CPU. PREPARE checks the caller and producer capabilities
   while other CPUs can still issue requests under their own gates.
   COMMIT checks child quiescence before the native ownership report, since
   a running service updates its backend frame outside the BKL.
   Finish validation and queue the ticket under the BKL before taking
   `net_service` (13). The report may take `signal` (12), and signal
   teardown can enter the network gate. Never take them in reverse order.
   COMMIT then holds `net_service` across the release store of the one-way
   pending flag and the TX drain. The poller tests it inside the same gate.
   Unlocked steps read it with acquire ordering before dispatch or secondary IRQ
   draining. CPU 0 closes steps and waits for empty slots, then stops the
   secondaries through hotplug. Both waits drop the BKL. The slot wait
   samples the step-exit sequence before scanning, kicks active CPUs and
   waits to the original timeout. Exiting steps publish an empty slot
   before signalling. Park acknowledges
   completion of any bottom half that passed the flag check. Only then
   does CPU 0 close local IRQ drains and device waits before producer reset.
5. **CPU 0 rescue and the kernel GUI.** `Kernel::tick` (once native userland
   started it dispatches only `kernel_thread` records), the debug shell, the
   task manager, and GUI key events before native userland starts.
6. **The smp_hotplug_test knob and the boot hotplug check.** Their stop and
   restart waits release the BKL (rule W0). User hotplug runs under the
   hotplug turn alone (WP7b).
7. **Syscalls still marked `bkl_required`.**
   - The process lifetime calls: fork, clone, vfork, execve, exit,
     exit_group, wait4, waitid, child_events and the four [process job
     calls](process-jobs.md). They reach scheduler entry points
     that require the BKL: `fork_process`, `replace_image`,
     `finish_process`, `create_*`, `exit_thread` and `reap_process`.
   - setpgid, setsid, the credential setters, getresuid and getresgid.
   - reboot, the module calls, the mount calls and `clock_settime`, which
     also re-arms realtime timers.
   - System V IPC, POSIX queue calls, memory locking and the Linux
     scheduler attribute, policy and parameter calls. These use the
     default locked row. A sleeping caller leaves the dispatch step.
   - Route netlink transfers use the locked network path. A direct
     socket call can have no generated operation row. The runtime
     checks its socket kind before choosing the handler.
8. **Bail-outs.** An unlocked row is sent to the lock by a runtime check when
   its handler is not lock-safe for this call:
   - scalar or vectored I/O through a node without `concurrent_io()`.
     Both routes sample the live thread count once under `task`, release it
     before pinning the descriptor and inspect the pinned description.
     A desktop, seat or socket transfer reads its slot again under the
     lock, because a sibling may have replaced it while the call waited.
     Module transfers call the module directly and skip the node check.
   - a caller with sibling threads for mm changes or ordinary I/O, except
     scalar I/O on concurrent regular files and fresh module calls;
   - a file mapping;
   - a call in progress outside the retained pipe, UNIX stream and free
     file paths, or a poll of child events or process jobs;
   - console operations other than ordinary write and writev to a writable
     console, or a background terminal call requiring job control;
   - a desktop, display, input or seat descriptor (seat0's lease, buffers,
     present and input queues are BKL state, see `display-input.md`);
   - a signal mask for ppoll or pselect6;
   - another thread's affinity.

   A free handler that reaches BKL state before any side effect asks for
   the whole call to run again under the lock (`smp::request_locked_retry`).

The `OK_SMP_KERNEL_BKL_FAMILIES` and `OK_SMP_KERNEL_BAIL_FAMILIES` evidence
lines count calls by family on each of these paths.

**The `smp_unlocked=n` arm.** `xmake f --smp_unlocked=n` defines
`OK_BKL_DISPATCH_FORCED`. That build dispatches every row under the BKL and
runs the step under it, on every profile; the debug private futex peer
fixture does the same. Group quiesce and hotplug waits release the BKL, so
the arm stays correct, and the OS gate runs it as its A/B lane: with
`--smp-sections off` the gate requires that nothing ran free. The OS runner
keeps that flag name.

## Checks

`OK_LOCK_DEBUG` (debug builds) keeps a per-CPU record of up to 12 holds and
reports order, self-deadlock, owner, LIFO and nesting violations to
`lock_rank_violation`. The native runtime records the first violation per CPU
(`OK_SMP_KERNEL_VIOLATION`).

The BKL annotations (`include/ok/smp/kernel_work.hpp`) are armed by the runtime
just before it admits secondary CPUs (`arm_bkl_checks`):

- `check_bkl(site)` marks state that only a BKL holder may touch. It is
  counted in debug builds. Its sites are the scheduler entry points listed
  above, the syscall origin and VFS stat continuation tables, and
  `syscall::Table::dispatch`.
- `require_bkl(site)` is the same check in every build. `bind_platform_irq`
  returns denied on failure, even inside network service. `bind_device_irq`
  checks `net_service` for transmit and the binding's own request gate
  for block or entropy. All paths take `irq_router` to publish the handler.
- `check_owner_or_bkl(pid, tid, site)` marks a thread's lease-indexed
  records. The CPU that runs the thread may touch them without the lock;
  any other CPU needs it.
- `SchedulerState::check_lookup` accepts the task table or the BKL for
  `find` and `processes`.
- `count_bkl_violation(site)` counts a rule with its own condition:
  `PosixService` falling back to the boot resources during an armed dispatch
  for a user caller, or a CPU filling another CPU's slot.

These count `bkl_asserts`. A wait above `mm` counts `wait_depth_asserts`.
A caller that does not hold the lock it names in `check_held` counts `held`.
The full list of check counters is in `docs/qualification/SMP_SCALING_WP0A.md`. The
interrupt report prints them as `OK_SMP_KERNEL_CHECKS`, with
`OK_SMP_KERNEL_ASSERT` and `OK_SMP_CHECK_SITE` naming the first failed site
per CPU. The OS gate requires every counter and `lock_violations` to be 0.

## Tests

All of these are hosted model tests (scope=model). Host threads stand in for
CPUs; none is AP start, IPI or hardware SMP evidence.

| Runner | What it covers |
| --- | --- |
| `scripts/test_smp_locks.py` | Ranks, `try_lock` and `lock_as` order checks, gates and shared gates, host-thread races |
| `scripts/test_kernel_work.py` | The BKL checks, the mode bits, the free-work evidence and the retry request |
| `scripts/test_owed_wakes.py` | The owed-wake marks of the exact poll audit: a producer racing an auditor is never counted while its wake is owed, the same race without marks is, and a lost wake always is |
| `scripts/test_ext4_gate_concurrency.py` | Provider gates, concurrent VFS replacement and permission changes before ext4 commit |
| `scripts/test_shared_queue.py` | Two provider gates of one rank while one volume waits for the block slots of the other |
| `scripts/test_ext4_mounted_rename.py` | The mounted ext4 provider: conflicts, access and the name gate at the commit of a rename, creation or removal |
| `scripts/test_linux_file_io_equivalence.py` | Free and BKL file paths on ten profiles, plus hosted races over offsets, descriptor replacement, append and status flags |
| `scripts/test_wait_park_race.py` | Park against complete, steal against re-enqueue, idle against push, offline against affinity |
| `scripts/test_native_pipe_signal.py` | Pipe and UNIX stream owner, waker, signal, timeout, teardown and prune races, singleton checks against a held task lock, two writers on the console, a key during a write and at its end, and a writer waiting for a page |
| `scripts/test_wait_hash.py` | Wait channels: insert against wake, owner release, and the cutoff of a wake |
| `scripts/test_smp_scaling.py` | [Throughput and lock wait by rank](../qualification/SMP_SCALING.md) with one to eight hosted workers |
| `scripts/test_descriptor_races.py` | Files and IPC locks (`files`, `ofd_table`, `pipe`, `tty`, `ram_topology`) under free calls, pipe retirement during a wake, and the rights collector against the last pin |
| `scripts/test_ram_name_races.py` | Creation, removal, rename and enumeration in the RAM file systems, each stopped where another CPU's change matters, and random concurrent operations compared with a serial model. Hard links and nested paths can interleave after the first lookup. Relative symlinks resolve from their containing directory. `--controls` takes each safeguard out |
| `scripts/test_static_dispatch.py` | The `bkl_required` rows on all ten profiles |
