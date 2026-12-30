# Hosted Linux syscall comparisons

From the worktree root on x86_64 Linux, run

```sh
mkdir -p .codex-tmp
TMPDIR="$PWD/.codex-tmp" python3 scripts/test_linux_file_io_equivalence.py --differential-only
```

The default is 32 sequences per group. Pass `--sequences 512` for a longer
run. Omitting `--differential-only` also runs the ten-profile comparison
of the two kernel dispatch paths. The Linux comparison needs a host with
4 KiB pages, a writable private test directory supporting FIFOs and hard
links, and permission to create an 8192-byte pipe and exec the test binary.
Run as an ordinary user. The metadata tests use recent Linux headers and
syscalls including fchmodat2. The network fixtures use only 127.0.0.1.

[The generator](../../tests/host/linux_differential.cpp) uses a fixed
Mersenne Twister seed per area. It runs each step on the local host and
through the x86_64 Linux dispatcher with hosted user-copy and mapping
backends. It compares negative errno or successful results and samples
state after each operation. Descriptor numbers, addresses, identities
and resource ceilings are local to each side. Compare their effects,
such as the inherited open descriptors, relative addresses, credentials
of the sender and whether a new soft limit took effect.

On a mismatch the runner drops the suffix and replays with fresh fixtures,
deleting one earlier step at a time until no single deletion preserves the
failing final operation and observation. It prints the reduced sequence,
flags and both values and exits unsuccessfully. Named cases run before
generation in each area and are excluded from the printed counts.

| Area | Sequences per iteration | Observations and scope |
| --- | ---: | --- |
| Pipes and FIFOs | 9 | Both endpoint masks, unread bytes, capacity, epoll readiness and returned events, read payloads, splice offsets and output bytes. Includes nonblocking reconnects, level, edge and one-shot registration. |
| Local sockets | 2–5 | Stream and datagram pairs, peeks, payload and control truncation, passed descriptors, CLOEXEC and readiness. Host permissions determine whether shutdown, sendto, two SO_PASSCRED groups and the bind/listen group run. The runner prints skips. |
| Event descriptors | 4 | Dup, fork, close, epoll rearming, eventfd writes, absolute timer expiry, signalfd mask replacement and inotify records. No signal injection. |
| Files and directories | 1 | Names, mode, link count, open-file contents, same-owner sticky directory operations, symlink loops, invalid directory fds, trailing slash and length errors. |
| Memory | 3 | Anonymous, private memfd and shared memfd mappings. Check page occupancy with msync and file size and tail bytes after changes. No CPU memory accesses through these mappings. |
| Processes | 1 | waitid including WNOWAIT, wait4, child process groups and sessions, soft descriptor limits and CLOEXEC. Linux execs the helper. The model forks through POSIX and applies the descriptor close pass. |
| [Regular files](../../tests/host/linux_differential_files.cpp) | 4 | Three comparisons and one extent policy check. Scalar, vector and positioned transfers near EOF, append, sparse writes, truncation, allocation, copy_file_range and sendfile. Compare both files, offsets and flags across dup, dup3, F_DUPFD and independent opens. Check flock, POSIX and OFD conflicts with an inherited descriptor in a short-lived child. Vary open flags, umask, permissions and directory-relative calls. |
| [PTY](../../tests/host/linux_differential_tty.cpp) | 1 | Open ptmx, unlock and open the numbered slave. Compare canonical and noncanonical reads, echo, custom erase, input and output conversions, VMIN/VTIME with nonblocking I/O, flush, window sizes, and both hangup directions. Named cases cover the 4095-byte canonical payload limit and packet mode. |
| [Clocks and timestamps](../../tests/host/linux_differential_time.cpp) | 3 | Clock reads, resolution and sleep arguments, timerfd and POSIX timers, alarm and all three itimers, utimensat on names, links and descriptors. Check named clock IDs 0–12 including holes and the six negative self CPU clock IDs. A separate 18-case model matrix checks non-owner access with each timestamp explicit, NOW or OMIT. |
| [TCP and UDP](../../tests/host/linux_differential_net.cpp) | 2 each | Bind collision, address reuse, short addresses and connection state. TCP listen with backlog 0–128, one or two pending connections, blocking and nonblocking connect, refusal, half-close, EOF and reset. Both protocols exercise options, peer and local addresses, receive flags and epoll edges. UDP checks datagram truncation and the pending error after peer close. |

With two local socket groups the default runs 1,024 generated sequences.
The extension contributes 384. Where host loopback is denied, 864 compare
Linux and the model, 32 check the two extent policies independently, and
128 run against model expectations only. At 512 iterations those numbers
are 13,824, 512 and 2,048. The runner prints host skips and the applicable
counts. A model-only pass provides no Linux comparison for that family.

## What the observations mean

- The fixture binds the same shared file storage as the runtime and uses
  an unprivileged owner in a private directory. A fixed table tries all
  64 combinations of APPEND, TRUNC, EXCL, DIRECTORY, NOFOLLOW and PATH
  on a file, a symlink and a create target. A second table exercises 56
  access, status, ownership and mode requests with the applicable flags.
  The forked lock probe
  executes one nonblocking operation before exit. Lock owners are classified
  as self, another process or an open description. After a directory change
  the interrupted scan must still produce valid records. Only a complete
  scan after rewind is compared, with names sorted and cookies ignored.
- A poll on Linux allows delivery before inspecting a queue. PTY output
  can arrive in fragments, so the reader collects the complete record.
  No elapsed duration, wakeup count or packet boundary is compared for
  a stream. Ports are compared by endpoint identity. The model feeds a
  synthetic trap to the socket capture and dispatch path. It uses neither
  a host socket backend nor a guest network device.
- Clock results must be normalized timespecs and resolutions must be
  positive. Sleep requests are malformed, zero or already due. A sentinel
  detects writes to the remainder on these returns. Timers use distant
  deadlines or zero, comparing armed state, intervals and old settings.
  Only explicit file timestamps must match exactly. NOW uses the local
  clock and a link traversal may itself update link atime on Linux.

## Named regressions from this extension

| Regression | Change |
| --- | --- |
| `directory required on final symlink` | Check O_DIRECTORY before reporting a final no-follow symlink loop. |
| `no-follow symlink mode` | Refuse chmod of a RAM symlink with EOPNOTSUPP. |
| `link retained descriptor`, `unlinked descriptor cannot be rescued` | Honor AT_EMPTY_PATH using the pinned node across rename. Require a live link. |
| `scan across creation and deletion` | Admit regular mknodat and apply the caller's umask. |
| `clock IDs including alarm clocks`, `wake alarm sleep permission` | Read the underlying clock and check wake privilege for sleep after validating its arguments. |
| `timer capabilities` | Return EOPNOTSUPP for timer creation on raw and coarse clocks. |
| `disarmed timerfd interval`, `disarmed CPU interval` | Retain the interval on disarm for timerfd, VIRTUAL and PROF. |
| `timerfd bad input before flags` | Copy the new setting before checking flags. |
| `omit both bypasses lookup`, `descriptor timestamp flags`, `timestamp name before malformed nanoseconds` | Handle two omitted fields before lookup, reject flags on a null path and check ordinary nanoseconds on the resolved target. |
| `cwd empty timestamp path`, `cwd null timestamp path`, `path-only futimens` | Use the held working directory for an empty string with AT_EMPTY_PATH. A null path needs a real descriptor and excludes O_PATH. |
| `non-owner utimensat` | Require ownership for mixed NOW/OMIT. This uses model credentials. |
| `mutual address reuse`, `TCP half close edge` | Permit mutual reuse before listen and report requested read hangup after FIN. |
| `TCP discard and peek`, `UDP waitall ends at datagram` | Count TCP TRUNC bytes without copying and accept UDP WAITALL at one record boundary. |

The four network changes were checked against model expectations where
the host refused AF_INET. Run the same generator on an unrestricted
loopback host to compare them with Linux.

## Host permissions

A sandbox may refuse shutdown, sendto, SO_PASSCRED and bind. Run the
comparison outside one before a release. The first such run found four
more differences, now repaired: the end of a stream carries the
credentials of nobody, a datagram socket with both halves shut reports a
hang-up, a nonblocking datagram receive after a read shutdown answers
EAGAIN, and a stream socket without a connection polls as writable and
hung up.

## Deliberate boundaries

- [Pipe capacity](../abi/linux-pipes.md) has a 64 KiB ceiling, a per-UID
  page budget and a 4 KiB fallback. Packet and notification pipes are
  unsupported. [Splice](../abi/linux-seek.md) copies between a file and a
  pipe. It rejects pipe-to-pipe transfers and always announces writer
  space on consumption. The test uses separate input and output files
  because Linux can retain references to file pages. Writer edge tests
  use ordinary reads. There is no tee entry.
- [UNIX sockets](../abi/linux-unix-pathname.md) omit seqpacket and explicit
  user-supplied credentials. Queues hold eight datagrams and 4096 payload
  bytes. Listen clamps the queue length to 1–16. The comparison uses a
  single pending connection and checks truncated names, including an
  abstract name with an embedded NUL.
- [Desktop descriptors](../modules/desktop-abi.md) gather a split eventfd
  word across iovecs. Scalar counts are compared separately. The signalfd
  readiness scan, restricted signal fields and unsupported timer clock
  cancellation remain outside the comparison.
- [File operations](LINUX_PROGRAMS.md) omit EXCHANGE and WHITEOUT.
  [Writable O_TMPFILE](../abi/linux-legacy-open.md) returns EOPNOTSUPP.
  The test covers malformed requests and supported renames. A missing
  source lets the runner check all eight renameat2 flag combinations
  without creating a whiteout. The
  optional openat2 interface remains unrouted. The filesystem flag matrix
  excludes execution and mount operations.
- [Extent seeking and allocation](../abi/linux-seek.md) leave SEEK_DATA
  and SEEK_HOLE at EINVAL on the model. Linux may describe the whole file
  as data. Check valid bounds and the duplicated offset separately.
  Page-backed RAM has no unwritten extents for ZERO_RANGE and cannot
  KEEP_SIZE beyond committed pages. `shared zero range` and
  `keep size after truncate` check EOPNOTSUPP and the resulting contents.
- [Checked ownership](EXT4_MOUNTED_METADATA.md) requires effective UID
  zero even for fchownat with both IDs unchanged. The flag matrix checks
  this refusal independently of Linux's same-owner success.
- [PTY policy](../modules/tty.md) returns ENOTTY for TIOCPKT. The packet
  case checks the Linux zero data prefix and the model refusal separately.
- [Clock sleeps](../modules/syscalls.md) exclude absolute REALTIME and
  return EINVAL for the current thread's CPU clock. Linux can return
  EOPNOTSUPP for that clock. [POSIX timers](../abi/linux-timers.md)
  exclude BOOTTIME, TAI and alarm clocks. [Timerfd](../modules/desktop-abi.md)
  refuses CANCEL_ON_SET and has no wake-alarm privilege. On the tested
  Linux host a disarmed SIGEV_NONE timer could report its prior remainder.
  The quiet timer check keeps the model's zero readback. Reproducing a
  stale time would violate the disarm contract. Generated set/get traces
  use SIGEV_SIGNAL with deadlines well beyond the run.
- [Private mappings](../modules/memory.md) take snapshots. Dropping a
  pinned memfd page fails with EBUSY. Shared truncations keep the mapped
  pages. The tests avoid W+X, fixed remap moves and file-backed
  [DONTNEED](../abi/linux-seek.md#allocation-and-access-hints).
- Resource ceilings are kernel-specific. Each trace restores its soft
  descriptor limit. No child executes guest code in this model.

A guest should check blocking wakeups and concurrent PIPE_BUF writers,
FIFO reconnects and SIGPIPE, ancillary credentials and descriptor lifetimes,
timer and signal delivery, sticky directory checks across UIDs, mapping
faults after truncation, and descriptor inheritance and reaping across
real exec. Also exercise editor save and package extraction on writable
ext4, lock contention and release on process exit, and terminal job control,
blocking VMIN/VTIME, window and hangup signals. Check connect and accept
wakeups under backlog pressure, epoll rearming after FIN, peer resets and
UDP errors on guest loopback. Interrupt sleeps to check the remaining time,
deliver periodic timer signals and verify timestamps with distinct users.
