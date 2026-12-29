# Linux desktop ABI (feat/linux-desktop-abi)

The calls a Wayland compositor and its clients need from the Linux
personality, found missing by ObfuscationOS WT3.2 (`feat/compositor`, its
`docs/COMPOSITOR.md`): seat0 from musl programs, epoll, eventfd, flock,
mremap, the usual AF_UNIX address and transfer forms, and resizable,
unsealed memfds; then (`feat/linux-desktop-abi-2`, for the compositor's
timers, signal sources and toolkits) timerfd, signalfd, edge-triggered and
nested epoll, eventfd vectors and blocking flagged AF_UNIX transfers.

| Area | Calls and behavior | Where |
| --- | --- | --- |
| seat0 | Linux `ioctl` on a display, input or seat node goes to the native route (the UAPI records are fixed-width and its request numbers are the UAPI's own); `read`, `mmap`/`mmap2` and `poll` of those nodes already shared the native paths | `ok/user/linux_bootstrap.hpp`, `src/user/runtime/display.cpp` |
| epoll | `epoll_create`, `epoll_create1` (`EPOLL_CLOEXEC`), `epoll_ctl` (ADD, DEL, MOD), `epoll_wait`, `epoll_pwait` (with a signal mask where the private poll mask is built); `EPOLLET`, `EPOLLONESHOT`, `EPOLLEXCLUSIVE` (a hint); an epoll descriptor is pollable and may be watched by another instance, four deep | `ok/abi/linux_desktop.hpp`, `src/user/runtime/desktop.cpp`, `src/user/runtime/wait.cpp`, `src/sched/desktop.inc` |
| eventfd | `eventfd`, `eventfd2` (`EFD_CLOEXEC`, `EFD_NONBLOCK`, `EFD_SEMAPHORE`); `read`/`write` of 8 bytes and `readv`/`writev` gathering them, blocking or not; readiness for poll, select and epoll | same |
| timerfd | `timerfd_create` (`CLOCK_REALTIME`, `CLOCK_MONOTONIC`, `CLOCK_BOOTTIME`; `TFD_CLOEXEC`, `TFD_NONBLOCK`), `timerfd_settime` (relative or `TFD_TIMER_ABSTIME`, intervals, the old setting), `timerfd_gettime`, both with the time64 forms on the 32-bit profiles; `read` of the expiration count, blocking or not; readiness for poll, select and epoll | same |
| signalfd | `signalfd`, `signalfd4` (`SFD_CLOEXEC`, `SFD_NONBLOCK`; a new mask for an existing signalfd); `read` of whole `signalfd_siginfo` records from the calling thread's pending signals the mask selects (thread queue, then process queue, as `rt_sigtimedwait`), blocking or not; readiness for poll, select and epoll | same, `src/user/runtime/signals.cpp` |
| flock | `LOCK_SH`, `LOCK_EX`, `LOCK_UN`, `LOCK_NB`; blocking requests park; locks belong to the open description and go with its last close | same |
| mremap | `MREMAP_MAYMOVE`: shrink in place, grow in place or move | `src/user/runtime/vm.cpp` (`native_mremap`) |
| AF_UNIX | `bind`/`connect` take a pathname that ends at its first NUL or at the address length (Linux `unix_mkname_bsd`); `sendto`/`recvfrom` (musl's `send`/`recv`) on a stream socket, flagged forms included, which block unless `MSG_DONTWAIT` or `O_NONBLOCK` | `ok/abi/linux_unix_pathname.hpp`, `ok/user/unix_pathname.hpp`, `ok/user/unix_pathname_operation.hpp` |
| memfd | created without `MFD_ALLOW_SEALING` (it then carries `F_SEAL_SEAL`, as in Linux); sizes are bytes; `ftruncate` any number of times; a write past the end grows the file (zeros between, `EPERM` under `F_SEAL_GROW`); `mmap` without seals; `MAP_PRIVATE` maps a snapshot (private frames with the file's bytes at mmap, as Wayland clients map a keymap) | `ok/user/native_shared_files.hpp`, `src/posix/fd.cpp`, `ok/abi/linux_memfd.hpp` |

The syscall numbers, the EPOLL/EFD/LOCK/MREMAP constants and `struct
epoll_event`'s layout (packed 12 bytes on x86_64, 12 on i386 with its 4-byte
`u64` alignment, 16 elsewhere) are generated from the pinned musl 1.2.5
archive by `scripts/generate_linux_desktop.py` (`docs/abi/linux-desktop.json`);
a profile without a call (no `epoll_wait`, `epoll_create` or `eventfd` on the
generic-syscall profiles) has it unavailable. The native personality gains no
syscall number and the public UAPI is unchanged.

Linux `msync` is handled separately in `ok/user/linux_bootstrap.hpp`.
On [cached durable ext4](memory.md#ordinary-shared-files) both timing
modes wait for the filesystem sync barrier. The hosted checks cover
syscall validation in `scripts/test_linux_desktop.py` and provider
write-back in `scripts/test_mapped_files.py`.

## Objects and locking

An epoll instance or eventfd counter is an open description whose `desktop`
handle (`ok/sched/desktop_objects.hpp`) names a slot of the scheduler's
`DesktopObjects`. The table holds 16 epoll instances of up to 1024 registrations each
(`max_process_fds`), 32 eventfd counters and 64 flock locks. The table
is open-description state under `ofd_table` (rank 32): every operation takes
that lock briefly, and a description's last release, in its locked phase,
removes it from every epoll set and releases its locks (Linux
`eventpoll_release` and `locks_remove_file`), and retires its own object.

Waits use `ThreadWaitReason::device_read` with keys above the display nodes'
(`eventfd_wait_key`, `flock_wait_key`). A parking read, write or flock
registers its wait in the same `ofd_table` hold as the check that found it
must wait, and every producer owes the channel's wake from before its change
until `wake_waiters` returned (spec 4.10), so a wake can neither fall between
the check and the link nor go unaudited. The calls carry no generated free
row and run under the kernel lock; eventfd and epoll descriptors are also
routed to it for `read`/`write` (the console rule of `route_linux`).

## Timers and signals

A timerfd keeps its next expiration and interval in nanoseconds
and accounts expirations when it is read, polled or set (Linux counts them
in its hrtimer). It has no interrupt of its own: a parked read arms its
wait's deadline at the next expiration (`DeadlineAction::retry`), and a poll
or epoll wait that watches a timerfd arms that deadline too, beside the
timer's channel, which `timerfd_settime` wakes. The final readiness check
collects the earliest expiration after linking all channels, including
nested epoll targets. A setting whose wake preceded the link is visible then.
Readability, the expiration stamp and the next deadline come from one
locked observation, so a one-shot expiry either reports or leaves a retry.
Relative CLOCK_REALTIME timers use monotonic time. Absolute settings use
the sampled wall clock. Poll and blocking reads project remaining time onto
the monotonic clock and recheck after a successful clock setting. Periodic
timers count elapsed intervals from the supplied deadline.

A signalfd stores its mask; reads and readiness consult the reading or
polling thread's pending signals under the signal gate. No wake channel
follows a signal's enqueue, so a parked read and a poll that watches a
signalfd re-check every 10 ms (as poll's other channel-less sources do).

## Edge-triggered and nested epoll

Ordinary anonymous pipes and eventfds announce readiness to each interested
instance. ADD and MOD test current readiness. A subsequent producer wake
advances the registration's serial and queues it once, even if several
writes precede a wait. The waiter rechecks readiness. A stale sample can
remove a quiet entry or consume an `EPOLLET` edge only if its serial still
matches. A newer announcement stays queued. A complete one-shot report
disables the same registration until MOD, including when the target is
still ready. A ticket identifies the insertion and MOD version so a late
report cannot change a replacement.

The separate `scan_list` contains FIFOs, sockets, timers, signals, nested
instances and other providers that still need a probe. For these sources
`EPOLLET` compares the latest channel wake serial sampled before readiness
with the last report. Buckets are hashed, so collisions can report early.
A timerfd uses its expiration total. An uncovered source such as a signalfd
reports while ready. MOD clears the stamp.

An epoll descriptor polled, or watched by another instance, evaluates its
own registrations one level deeper (Linux `ep_eventpoll_poll`) and is
readable while one would report. Its waits link the instance and the
channels of scan sources recursively. `EPOLL_CTL_ADD` of an epoll target that is, or watches, the
instance itself is `ELOOP`, and so is one that would make a chain of more than
four links between instances. The check adds the longest chain above the
instance to the longest one below the target, so the order in which a chain is
built does not matter. `poll` of the topmost instance reaches the last one, as
its `epoll_wait` does.

Registrations live on demand-allocated pages with separate insertion and
delivery orders, lookup by description and fd, and reverse links for final close.
An add uses a free resident slot before requesting another page. If a new
page is needed and unavailable, it returns `ENOMEM` without changing the set.
Only an unbounded inspection snapshot can grow in pages. The inspection
cursor follows insertion order even across deletion and slot reuse.

Each instance has a readiness generation. A registration edit
or a timer expiration advances it and each enabled ancestor once under
`ofd_table`, including expirations accounted by a read or gettime. A nested
edge pairs the latest wake of the channels with that generation after
evaluating the children. All channels take their wake serials from one
counter, so a channel that leaves the set neither makes an edge nor hides a
later one.
An entry that a report consumed (`EPOLLET`, `EPOLLONESHOT`) or that a close
removed is counted apart: it makes a sleeping owner's snapshot stale but is
no edge for the sets around the instance. The poll audit takes a nested
edge that moved only the generation for an expiry, not for a lost wake.

## epoll_wait

`epoll_wait` pins its instance. Registrations, delivery batches, nested
probes and channel walks take no references on watched descriptions.
Duplicates, inherited descriptors and other genuine file owners still
keep a watch alive. Last release unlinks every reverse watch, including
pipe links, under `ofd_table` before recycling the slot. Pipe EOF and socket
teardown can therefore proceed while the waiter sleeps or copies a report.
The separate pinned inspection snapshot remains available to kernel callers.

Under `ofd_table` a probe checks the instance generation, insertion order
and MOD version and copies only provider identities and poll fields. It
keeps no description or registration pointer after unlocking. Providers
sample under their own locks. Timer expiry, which changes state, also
checks the timer handle under the table lock after sampling the clock.
The waiter checks tickets after probing and again for later records after
user copies. A close before admission discards that result. A close during
copy can let the admitted record finish. The commit checks the same ticket
under the lock, so it cannot disable or rotate a replacement. Nested
results and channel walks distinguish instance generations across reuse.

The two lists share one turn counter per open instance across threads,
`dup` and `fork`. The wait merges their heads in turn order up to the
counter sampled at the start of the pass. A successful level report
appends to the tail, past this cutoff. ADD appends, MOD preserves a queued
turn if still eligible, and DEL removes it. Polling an instance never
consumes a turn. The kernel lock serializes delivery, and `ofd_table`
protects queue changes and ticket validation across user copies.

### Publication and wake ordering

Eventfd updates, registration changes and queue insertion share
`ofd_table`. Pipe registration publishes interest with release ordering
before sampling under the pipe lock. A producer changes the pipe under
that lock, drops it and checks interest with acquire ordering. If the
producer locked first, the registering sample observes the change. If the
sample locked first, the pipe lock orders publication before the producer's
check. The producer then takes `ofd_table` and samples the pipe in the
same lock order as ADD. Only the table holder can clear an empty list's
interest flag. No producer retains a registration pointer after unlocking.

The producer queues and records an owed wake for each distinct instance
before dropping the table lock, then wakes its generation-qualified key.
Even an empty instance has a channel. An owner publishes its links,
checks each instance revision and rechecks readiness before sleeping.
An announcement before linking is visible to that check. A later one
finds the link. A control edit crossing the link pass forces a retry even
if the new target is quiet. A competing consumer can remove readiness
before the check, in which case sleeping again is valid.

For a fixed set of R ready registrations and capacity M, all report in
at most `ceil(R/M)` successful waits with normal storage and no copy faults.
If the queue has N entries when one becomes continuously reportable,
it reports within N successful nonempty waits even with edits. Each wait either
reports it or moves at least one predecessor behind it. New registrations
cannot overtake it. This bounds service across callers, regardless of
which waiter runs. Linux poll, select and native poll return all matching
positions or bits in the supplied request and have no separate output cap.

The return count, edge stamps and one-shot disables cover complete copies
only. A fault on the first record returns `EFAULT`. A later fault returns
the copied count and leaves the failed record eligible. Events are poll's
bits plus `EPOLLRDHUP` on a hangup. `EPOLLONESHOT` stays disabled until
`EPOLL_CTL_MOD`. The timeout is in milliseconds, with negative values
waiting indefinitely.

A caught, unmasked signal interrupts a pending Linux `epoll_wait` or
`epoll_pwait` with `EINTR`, even with `SA_RESTART`. No event records are
written on interruption. The wait checks readiness and timeout first and
uses the temporary mask of `epoll_pwait` where supported.

### Page pressure

Edge checks take the latest wake serial as they walk the channels.
Nested readiness uses eight inline entries per level on the kernel stack,
bounded by `max_epoll_depth`. Immediate waits use no snapshot or report
pages, even for a full 1024-event return. Before releasing the table lock
each batch saves its last turn and the next index in each list. Deleting
the last entry leaves both successors intact. If a successor was deleted
or reused, the walk resumes at the first later turn within the original
cutoff. A stale candidate costs no output slot. The wait continues until
the output fills or the pass ends. A quiet wait checks every candidate
before sleeping and retains the earliest timer deadline.

Channel collection deduplicates the nested set and releases any scratch
pages after linking. If collection or linking runs short of pages, epoll
keeps the available links and arms a 10 ms retry, with an earlier timer
or timeout taking precedence. Rearming tries full coverage again. If even the wait
object is unavailable, a stack check can still complete a ready or
immediate call. A quiet call that must park then returns `ENOMEM`.
Its pins, signal mask binding and ticket need a persistent owner across
dispatches. The page pool has no blocking allocation or reclaim service.

## Not implemented

- A private memfd mapping does not follow later writes to the
  file (POSIX leaves that unspecified; Linux would until the first write).
- A process holds at most 4096 VM areas (contiguous runs of mapped pages with
  one access and sharing; `sched::max_memory_areas`, 16 before this branch,
  which the compositor's heap, scene, dumb buffer, keymaps and client pools
  exceeded on the 32-bit profiles: mmap failed with `ENOMEM`).
- Regular files, directories and memfds cannot be registered (`EPERM`, as
  Linux refuses files without poll).
- `EPOLLEXCLUSIVE` wakes every waiter (each re-evaluates); Linux wakes one.
- timerfd: `TFD_TIMER_CANCEL_ON_SET`
  (`EINVAL`), the alarm clocks (`EPERM`), and `TFD_IOC_SET_TICKS`.
- signalfd: readiness and parked reads re-check every 10 ms; the
  `ssi_utime`, `ssi_stime`, `ssi_addr` and fault fields stay zero.
- `MREMAP_FIXED` and `MREMAP_DONTUNMAP`; growth must keep one kind of mapping
  (anonymous private, anonymous shared, or consecutive pages of one shared
  file) and stay within the file's pages. Named files under /dev/shm and
  [ordinary shared files](memory.md#ordinary-shared-files) cannot grow
  with `mremap`.
- A memfd shrink that would drop a page some mapping or pin still holds is
  refused with `EBUSY`. Named files in /dev/shm support invalidation and
  [SIGBUS on access past EOF](memory.md#linux-file-mappings).
- Flagged `sendto`/`recvfrom` move at most 4096 bytes per call;
  `MSG_WAITALL` returns once some data is there rather than all of it.
- The legacy `socketcall` forms of `sendto`/`recvfrom` on AF_UNIX sockets.

## Evidence

- Model: `scripts/test_linux_desktop.py` (`tests/host/linux_desktop_tests.cpp`:
  the actual Linux bootstrap and runtime with a hosted copy backend -- epoll
  flags, errors, layout, rotation across parked owners and aliases, edits,
  copy faults, DEL at a batch boundary with no spare pages, oneshot,
  park and resume, pipe and UNIX peer EOF, close and reuse during delivery,
  edge-triggered reports per wake, parking on a reported edge, oneshot with
  edges, exclusive, nesting, poll of an epoll descriptor and ELOOP; eventfd
  readv and writev; timerfd clocks, flags, relative and absolute settings,
  intervals, gettime, epoll edges, park and wake; signalfd masks and the read
  contract; blocking flagged AF_UNIX receives;
  eventfd counting, overflow, semaphore, readiness, park and wake; flock
  conversion, EWOULDBLOCK, park, release on close; AF_UNIX flagged and plain
  transfers, peer address, EISCONN and unterminated pathnames; memfd flags,
  byte sizes, repeated ftruncate, growth by write, pwrite64 and O_APPEND,
  and seals), `scripts/test_native_shared_files.py` on ten profiles (the file
  store, with host threads growing and sealing one file together) and `scripts/test_native_vm.py`
  on ten profiles (`check_mremap_anonymous`,
  `check_resizable_unsealed_shared_file`).
- Guest: ObfuscationOS `scripts/test_compositor.py`, whose compositor (static
  musl, Linux personality) opens seat0 itself, runs libwayland's epoll event
  loop with its timerfd timers and its signalfd SIGCHLD source, and whose
  clients grow wl_shm pools and repeat keys with a timerfd. The hosted model
  runs without the signal runtime, so signal delivery through a signalfd is
  covered by the guest.

## ABI

The branch changes exported declarations (`include/ok`: `OpenFileDescription`
gains `desktop`, `SchedulerState` gains the table and its calls,
`PollRequest` gains `EpollOutput`, new `ok/sched/desktop_objects.hpp`,
`ok/user/linux_desktop.hpp` and `ok/abi/linux_desktop.hpp`, and
`SharedMemoryFiles` gains `resize` and `file_page`). It takes module ABI 90,
restacked over `feat/shared-loader-support`'s 89 (`modules.md`). No UAPI
header changes: the public UAPI stays 0.17.0.

`feat/linux-desktop-abi-2`, stacked on it, changes exported declarations
again within the same unmerged generation 90: `DesktopKind` gains `timerfd`
and `signalfd` and `DesktopObjects` their tables, `EpollEntry` gains the
edge stamp, `SchedulerState` gains the timerfd, signalfd and epoll-loop
calls and the wake-sequence counters (its layout changes), `EpollOutput`
gains `edges`, `ok/user/linux_desktop.hpp` the timerfd and signalfd calls
and `ok/abi/linux_desktop.hpp` their numbers, and `sched::max_memory_areas`
grows to 128 (`ProcessResources`' layout changes; shared-loader-support's
89 had raised it from 16 to 64). No new bump:
both branches merge as 90. UAPI stays 0.17.0.

The idle-deadline worktree moves registration snapshots out of
`EpollOutput`. It now describes only the instance and output layout.
The scheduler owns the readiness generation and the retained snapshot
operation. These header changes join the worktree's merge-time ABI bump.

The ready lists change `EpollRegistration`, `EpollObject::Page`,
`EpollObject`, `DesktopObjects`, `EpollCursor` and `EpollSnapshot`.
`SchedulerState` adds pipe watch heads and uses `epoll_finish` with an
`EpollTicket` in place of prefix rotation. Each page still holds 32
registrations. The UAPI and module ABI number are unchanged in this worktree.

The close fix adds the instance slot and generation to `EpollTicket`,
changes the embedded tickets in `EpollSnapshot` and adds the generation
to `EpollCursor`. `PollSource` is a new value type. The scheduler and POSIX
service gain operations without additional stored state.

## Advisory file locks

The description table lock protects the live flock count. Last close skips
the cleanup scan when there are no locks and the description has no epoll
watches.

A flock conversion drops the old lock before competing for the new one.
A failed nonblocking upgrade therefore releases its shared lock. Duplicates
and forked descriptors share the same flock owner.

Linux fcntl record locks use process ownership and a separate table of
128 byte ranges and 128 wait registrations. F_GETLK returns the first
conflict with its PID or F_UNLCK. A zero length covers the rest of the file.
A negative length covers the preceding bytes. F_SETLK reports EAGAIN on
conflict. F_SETLKW checks the graph of pending requests against all
conflicting owners for EDEADLK before parking. Exhaustion returns ENOLCK.
Splits and replacements commit together under `ofd_table`. Closing any
descriptor for that file releases the process's record locks, including on
dup replacement, exec close and exit. Fork does not copy record locks.

Both blocking calls retain the original open description in one per-thread
continuation. A wake retries the saved operation. F_SETLKW uses the original
absolute range even if the guest changes its request, file position or size.
The descriptor must still name the pinned description at grant or the call
returns EBADF. Flock stays with the pinned description across replacement.
A UNIX socket keeps its lock identity across connect. Interruption, exec
and exit drop the continuation. A caught signal uses the descriptor restart
binding for EINTR or a new syscall under SA_RESTART.

The last 32 ranges, 32 record waits and 16 flock slots are reserved for
system accounts (effective UID below 1000) and the kernel. Each ordinary
effective UID can hold up to 32 entries in each table across processes.
Only growth requires space. A split that would exceed a limit fails with
ENOLCK and preserves the original range.

On MIPS O32, legacy fcntl locks copy all 36 bytes, preserving the system ID
and padding on F_GETLK. The wide commands have their own layout.

The guest must exercise handler delivery and retry. See
[UNIX streams](../abi/linux-unix-pathname.md) for socket options and shutdown.
