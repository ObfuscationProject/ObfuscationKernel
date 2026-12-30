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
  The test covers malformed requests and supported rename flags.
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
real exec.
