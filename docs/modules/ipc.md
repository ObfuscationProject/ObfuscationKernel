# IPC

`ok::ipc::IpcRouter` creates bounded message channels. Messages carry sender and
receiver process IDs plus up to 128 bytes of inline payload.

The templated `send_value` API accepts trivially serializable payloads and is
constrained by `MessagePayload`.

`DeliveryMode` keeps the IPC contract explicit:

- `copy`: bounded inline message copy.
- `shared_ring`: reserved mode for shared-memory ring transport.

`IpcRouter` has no caller outside its own model; its channels are plain kernel
state with no lock of their own and no SMP user.

## Locking of the IPC paths

The IPC that native and Linux processes use runs through descriptors, futex
words and signals. Each path has its own locks ([locking](locking.md)):

| Path | Locks | Without the kernel lock since |
| --- | --- | --- |
| Pipes | `files` and `ofd_table` for the descriptors, then the pipe's own `pipe` lock (34) for its ring, counts and revision; readers and writers wait on `wait_hash` channels | WP7a (single-threaded callers; a wait's resume runs under the kernel lock) |
| AF_UNIX stream sockets, pathname and abstract bindings | `ofd_table` (32) for the endpoints, rights records and the rights collection; the pipe lock for the stream ring | WP7a |
| PTYs and terminals | `tty` (36), with prepare, copy, commit around user copies | WP7a |
| UDP and TCP | the network service gate (`net_service`, 13), then `net_stack` (38) | WP7a |
| Futex | 64 bucket locks (42, and 43 for the second bucket of a pair); WAKE_OP and CMP_REQUEUE also hold the caller's `mm` | WP6 |
| Signals | the signal gate (`signal`, 12); kill's lookups and group enumeration under the task table | WP7b |
| Shared memory (memfd) | `shared_files` (66) for the tables and ledgers | Not yet: mapping a memfd is a file mapping, which still goes to the kernel lock |

A free call that would block parks its thread on a wait channel and returns
to the step; the waker completes the wait by ticket under the waiter's `task`
lock (`docs/modules/scheduler.md`). `scripts/test_descriptor_races.py` races
the pipe, AF_UNIX rights and PTY commit paths on host threads with the real
locks (scope=model).

Pipe and PTY writes, including vectored writes, retain the original frame,
image and entry stack identity independently of restart authority. If the
wait or capture becomes invalid after bytes moved, the original caller gets
the committed count. Pruning leaves that result for the owner to publish.
A replacement frame or image receives no result from the old call.

The [pipe adapter](../abi/linux-pipes.md) describes resizing and atomic
writes. The [UNIX stream adapter](../abi/linux-unix-pathname.md) describes
names, half-close, credentials and the fixed transport limits.
