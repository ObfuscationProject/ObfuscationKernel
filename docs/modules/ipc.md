# IPC

## Choose the interface

- Linux [System V IPC](sysv-ipc.md) uses integer identifiers. Shared
  memory, semaphore sets and message queues have separate key tables.
  See `include/ok/ipc/sysv.hpp` and `src/user/runtime/sysv.hpp`.
- Linux [POSIX message queues](mqueue.md) have names and pollable file
  descriptors. See `src/ipc/mqueue.hpp` and `src/user/runtime/mqueue.cpp`.
  SIGEV_THREAD delivers a cookie through [route netlink](network.md#route-netlink).
- Both personalities can use pipes, local sockets and shared files.
  See [process jobs](process-jobs.md) for the native job descriptor.
- The debug point in `tests/kernel/points/test_point.cpp` uses
  `IpcRouter`. Its 64 channels each accept up to 32 messages with
  128 inline bytes apiece. `MessagePayload` checks type and size.
  `DeliveryMode::shared_ring` is a label. The router only copies.
  It supplies no locking or user syscall path.

## Locking of the IPC paths

See [the ranked locks](locking.md#rank-table) for ordering.

| Path | Locks | Dispatch |
| --- | --- | --- |
| [System V IPC](sysv-ipc.md) | `sysv` (40), before `task` (52) and `shared_files` (66) | Locked Linux calls. User copies run outside the IPC spin lock. |
| [Route sockets](network.md#route-netlink) | Network service gate and description table | Locked transfers. Poll waits on `route_wait_key`. |
| [POSIX message queues](mqueue.md) | Signal gate for transfers and waits, `mqueue` (41) for metadata and lifetime | Queue syscalls retain the kernel lock |
| Pipes | `files` and `ofd_table` for the descriptors, then the pipe's own `pipe` lock (34) for its ring, counts and revision; readers and writers wait on `wait_hash` channels | Includes blocking transfers by single-threaded callers |
| [Named FIFOs](../abi/linux-pipes.md) | `ofd_table` for inode association, pipe lock for peer arrivals and buffered data | Linux blocking and nonblocking opens |
| [AF_UNIX datagrams](../abi/linux-unix-pathname.md) | `ofd_table` for addresses and rights, receiver pipe lock for the message queue | Linux direct calls and socket pairs |
| AF_UNIX stream sockets, pathname and abstract bindings | `ofd_table` (32) for the endpoints, rights records and the rights collection; the pipe lock for the stream ring | Includes blocking stream transfers by single-threaded callers |
| PTYs and terminals | `tty` (36), with prepare, copy, commit around user copies | Some console writes run unlocked. See [TTY](tty.md). |
| UDP and TCP | the network service gate (`net_service`, 13), then `net_stack` (38) | Eligible calls use the unlocked [socket paths](network.md). |
| Futex | 64 bucket locks (42, and 43 for the second bucket of a pair); WAKE_OP and CMP_REQUEUE also hold the caller's `mm` | Unlocked rows |
| Signals | the signal gate (`signal`, 12); kill's lookups and group enumeration under the task table | Linux signal calls and native kill have unlocked rows |
| Shared memory (memfd and files of the RAM filesystems) | `shm_gate` (21) for named mapping changes, `shared_files` (66) for the tables and ledgers | File mmap still takes the kernel lock |

A free call that would block parks its thread on a wait channel and returns
to the step; the waker completes the wait by ticket under the waiter's `task`
lock (`docs/modules/scheduler.md`). `scripts/test_descriptor_races.py` races
the pipe, AF_UNIX rights and PTY commit paths on host threads with the real
locks (scope=model).

A pipe or socket pair publishes both descriptor slots together under
`files` and `ofd_table`. Each closing description holds its buffers through
both channel wakes. The last close to finish checks the endpoint counts
under the pipe lock and retires an empty allocation under `ofd_table`.
Only then can its index be reused. Detached rights are released outside
both locks.

Sending rights keeps `files` through acquisition of the queue references.
A continuation pin is an external root until its final release. The UNIX
rights collector checks for remaining work and marks itself idle in the
same `ofd_table` hold. A concurrent release is visible to that scan or
can start another collection.

Pipes and UNIX stream and datagram queues copy contiguous runs up to
each backing page boundary. The logical position modulus stays fixed
when a pipe grows, and consecutive pages need not be physically adjacent.
User copies use a bounded scratch buffer so a fault cannot leave an
unpublished write in the ring or hold the queue lock across copyout.
Rights, credentials and record boundaries advance with the committed bytes.
With no queued records, stream reads skip the boundary and offset scans.
Each paged buffer counts live extension pages under the pipe lock. Draining
the base page alone resets the head without searching the extension array.
For a parked peer, the scheduler can [hand off the next pick](scheduler.md).

A blocked pipe or UNIX stream transfer retains the open description and
copied vector layout in the owner's entry stack slot. A wake retries the
same request, even if another reader took the data or another writer used
the room. A small atomic pipe write needs room for the whole request. One
free byte suffices for a stream write. The signal path checks the same
conditions, including EOF and peer loss, before publishing EINTR, a restart
or the count already written. An expired scheduler ticket returns EAGAIN
or the committed prefix. This adds no socket timeout option.
`scripts/test_native_pipe_signal.py` exercises these paths with hosted
spin locks and checks the dispatch and kernel lock counters.

An AF_UNIX receive holds the stream description and reserves descriptor
slots across user copyout. A plain write or rights send can extend the tail
during that copy. Commit consumes only the previewed bytes and rights.
Another reader consuming the head still invalidates the preview.

Pipe and PTY writes, including vectored writes, retain the original frame,
image and entry stack identity independently of restart authority. If the
wait or capture becomes invalid after bytes moved, the original caller gets
the committed count. Pruning leaves that result for the owner to publish.
A replacement frame or image receives no result from the old call.

The [pipe adapter](../abi/linux-pipes.md) describes resizing and atomic
writes. The [UNIX socket adapter](../abi/linux-unix-pathname.md) describes
names, half-close, credentials and the fixed transport limits.

Linux getsockopt at SOL_SOCKET returns the socket family for SO_DOMAIN
(AF_UNIX, AF_INET or AF_INET6) and 0, 6 or 17 for SO_PROTOCOL on Unix
streams, TCP or UDP respectively. The options use target-endian integers
through direct calls and socketcall selector 15. Route sockets have
a narrower option set. Both queries there give ENOPROTOOPT. SO_PROTOCOL and SO_DOMAIN
are 38 and 39 on the generic ABI, 0x1028 and 0x1029 at level 0xffff on
MIPS and MIPS64.
