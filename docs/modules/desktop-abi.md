# Linux desktop ABI (feat/linux-desktop-abi)

The calls a Wayland compositor and its clients need from the Linux
personality, found missing by ObfuscationOS WT3.2 (`feat/compositor`, its
`docs/COMPOSITOR.md`): seat0 from musl programs, epoll, eventfd, flock,
mremap, the usual AF_UNIX address and transfer forms, and resizable,
unsealed memfds.

| Area | Calls and behavior | Where |
| --- | --- | --- |
| seat0 | Linux `ioctl` on a display, input or seat node goes to the native route (the UAPI records are fixed-width and its request numbers are the UAPI's own); `read`, `mmap`/`mmap2` and `poll` of those nodes already shared the native paths | `ok/user/linux_bootstrap.hpp`, `src/user/runtime/display.cpp` |
| epoll | `epoll_create`, `epoll_create1` (`EPOLL_CLOEXEC`), `epoll_ctl` (ADD, DEL, MOD), `epoll_wait`, `epoll_pwait` (with a signal mask where the private poll mask is built) | `ok/abi/linux_desktop.hpp`, `src/user/runtime/desktop.cpp`, `src/user/runtime/wait.cpp`, `src/sched/desktop.inc` |
| eventfd | `eventfd`, `eventfd2` (`EFD_CLOEXEC`, `EFD_NONBLOCK`, `EFD_SEMAPHORE`); `read`/`write` of 8 bytes, blocking or not; readiness for poll, select and epoll | same |
| flock | `LOCK_SH`, `LOCK_EX`, `LOCK_UN`, `LOCK_NB`; blocking requests park; locks belong to the open description and go with its last close | same |
| mremap | `MREMAP_MAYMOVE`: shrink in place, grow in place or move | `src/user/runtime/vm.cpp` (`native_mremap`) |
| AF_UNIX | `bind`/`connect` take a pathname that ends at its first NUL or at the address length (Linux `unix_mkname_bsd`); `sendto`/`recvfrom` (musl's `send`/`recv`) on a stream socket | `ok/abi/linux_unix_pathname.hpp`, `ok/user/unix_pathname.hpp`, `ok/user/unix_pathname_operation.hpp` |
| memfd | created without `MFD_ALLOW_SEALING` (it then carries `F_SEAL_SEAL`, as in Linux); sizes are bytes; `ftruncate` any number of times; `mmap` without seals | `ok/user/native_shared_files.hpp`, `src/posix/fd.cpp`, `ok/abi/linux_memfd.hpp` |

The syscall numbers, the EPOLL/EFD/LOCK/MREMAP constants and `struct
epoll_event`'s layout (packed 12 bytes on x86_64, 12 on i386 with its 4-byte
`u64` alignment, 16 elsewhere) are generated from the pinned musl 1.2.5
archive by `scripts/generate_linux_desktop.py` (`docs/abi/linux-desktop.json`);
a profile without a call (no `epoll_wait`, `epoll_create` or `eventfd` on the
generic-syscall profiles) has it unavailable. The native personality gains no
syscall number and the public UAPI is unchanged.

## Objects and locking

An epoll instance or eventfd counter is an open description whose `desktop`
handle (`ok/sched/desktop_objects.hpp`) names a slot of the scheduler's
`DesktopObjects`: 16 epoll instances of up to 32 registrations (one per
descriptor of a process), 32 eventfd counters and 64 flock locks. The table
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

## epoll_wait

`epoll_wait` reads the instance's enabled registrations and runs the common
readiness wait (`begin_poll`) with an `EpollOutput`: the wait retains each
registered open description by ID (not through the caller's table), reports
ready registrations as `epoll_event` records in registration order, at most
`maxevents`, and returns how many it wrote. Events are poll's bits plus
`EPOLLRDHUP` on a hangup; `EPOLLONESHOT` disables a registration once
reported until `EPOLL_CTL_MOD`. The timeout is milliseconds (negative:
forever).

## Not implemented

- Edge-triggered (`EPOLLET`) and exclusive (`EPOLLEXCLUSIVE`) registrations
  are refused with `EINVAL`; registrations are level-triggered.
- Nesting: an epoll instance cannot be registered in another (`EINVAL`), and
  polling an epoll descriptor never reports it ready (it re-evaluates on the
  poll retry timer).
- Regular files, directories and memfds cannot be registered (`EPERM`, as
  Linux refuses files without poll).
- `MREMAP_FIXED` and `MREMAP_DONTUNMAP`; growth must keep one kind of mapping
  (anonymous private, anonymous shared, or consecutive pages of one shared
  file) and stay within the file's pages.
- A memfd shrink that would drop a page some mapping or pin still holds is
  refused with `EBUSY` (Linux would allow it and deliver SIGBUS later; there is
  no file-fault path).
- `sendto`/`recvfrom` with flags or an address transfer immediately (up to a
  pipe's capacity) and never park: `EAGAIN` where a blocking socket would wait.
  Without flags and address they are the descriptor's ordinary `write` and
  `read`.
- The legacy `socketcall` forms of `sendto`/`recvfrom` on AF_UNIX sockets.

## Evidence

- Model: `scripts/test_linux_desktop.py` (`tests/host/linux_desktop_tests.cpp`:
  the actual Linux bootstrap and runtime with a hosted copy backend -- epoll
  flags, errors, layout, capacity, oneshot, park and resume, purge on close;
  eventfd counting, overflow, semaphore, readiness, park and wake; flock
  conversion, EWOULDBLOCK, park, release on close; AF_UNIX flagged and plain
  transfers, peer address, EISCONN and unterminated pathnames; memfd flags,
  byte sizes, repeated ftruncate and seals) and `scripts/test_native_vm.py`
  on ten profiles (`check_mremap_anonymous`,
  `check_resizable_unsealed_shared_file`).
- Guest: ObfuscationOS `scripts/test_compositor.py`, whose compositor (static
  musl, Linux personality) now opens seat0 itself and runs libwayland's epoll
  event loop, and whose clients grow wl_shm pools.

## ABI

The branch changes exported declarations (`include/ok`: `OpenFileDescription`
gains `desktop`, `SchedulerState` gains the table and its calls,
`PollRequest` gains `EpollOutput`, new `ok/sched/desktop_objects.hpp`,
`ok/user/linux_desktop.hpp` and `ok/abi/linux_desktop.hpp`, and
`SharedMemoryFiles` gains `resize` and `file_page`). It takes module ABI 90 at
merge, restacked after `feat/shared-loader-support` (89); until then it
validates at main's 88 (`modules.md`). No UAPI header changes: the public
UAPI stays 0.17.0.
