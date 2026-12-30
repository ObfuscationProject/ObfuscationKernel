# Linux message queues on astra/5-mqueue

The parent measurement reported ten failures under `basic/mqueue` at
`mq_open`. The joined batch still lacked the generated operations, a
queue namespace, file operations, notifications and queue accounting.
The [implementation notes](../modules/mqueue.md) describe the limits
and lifetime rules.

## Hosted coverage and guest checks

Run `python3 -B scripts/test_linux_mqueue.py` for the ten-profile record
tests and the x86_64 runtime model with synthetic traps, user memory and
clock. The procfs checks run separately under `scripts/test_procfs.py`.
The debug kernel also checks the configured profile's queue record in
the Linux ABI roadmap test.

| Area | Change and hosted test | Remaining guest checks |
| --- | --- | --- |
| 1. Missing syscall numbers and records | Generated six operations and two time64 forms where available. Check target numbers, endian order, signed longs, padding, sigevent, siginfo, post-2038 time64 and O32 argument five. | Run all ten `basic/mqueue` programs on every profile. Check libc name handling, raw error returns on MIPS and PPC, and time64 on ILP32 including rv32. |
| 2. No queue or wait semantics | Check exclusive create, permissions, umask, independent opens, priority and FIFO order, zero bytes, EMSGSIZE, invalid addresses, unlinked names and reuse. Exercise two senders and two receivers, expired deadlines, a realtime jump, EINTR and untimed restart. | Race unlink, close, descriptor reuse, page faults and several producers and consumers on SMP. Check both timed calls with a real signal handler and SA_RESTART. |
| 3. No descriptor integration | Exercise shared flags and position, dup, fork, close-on-exec teardown, UNIX rights in flight, poll, select, edge-triggered epoll across opens, fstat and the status line. | Verify exec of another image, interprocess SCM_RIGHTS and blocking readiness wakeups. The synthetic inode has no filesystem timestamps. |
| 4. No notification path | Exercise one-shot NONE and SIGNAL, SI_MESGQ fields, EBUSY, explicit removal, close, exit, waiting receivers and pending-signal exhaustion. The [shared memory and IPC follow-up](astra-5-shmlimits.md) adds THREAD cookie delivery. | Check handler and sigwaitinfo delivery from another process, including MIPS signal codes. On signal queue exhaustion the send returns EAGAIN and preserves the registration. |
| 5. No limits or failure coverage | Charge the real UID and total page budget. Check prlimit64, queue count, global and user ceilings, eight read-only procfs files, and failures at slot, metadata, payload, description, publication, sender staging and wait admission. Check previous waiters, messages and registrations survive. | Exercise real frame pressure and final close after unlink. Charges use whole pages, including blocked sender buffers. Root has the same queue ceilings. A mount would need a separate VFS provider, so there is no mqueue mount. |

## Exported C++ changes

The module ABI number stays at 108. Rebuild the architecture and mode
specific SDK and its consumers together at integration.

- Eight appended `abi::linux_user::Operation` values grow
  `ProfileData::numbers` by eight u32 elements and move subsequent fields.
- `fs::ProcFileSystem::Kind` inserts ten entries, changing later ordinals.
  Its control array gains ten nodes. Inline owners grow with the filesystem.
- `sched::DesktopKind` and `posix::FileStatusProvider` append `mqueue`.
  `smp::LockRank` adds a name at rank 41. Their widths stay the same.
- The resource limit default and pending signal helpers change without
  growing either record. Open descriptions and the C UAPI keep their layouts.

The hosted results cover models only. Standalone boot, SDK consumption,
real signal frames and guest program execution remain integration checks.
