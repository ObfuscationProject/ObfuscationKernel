# Shared memory and IPC join checks

The current contracts are in [System V IPC](../modules/sysv-ipc.md),
[POSIX message queues](../modules/mqueue.md) and [procfs](../modules/procfs.md).
The module ABI stays at 108 for this slice. Rebuild consumers of the
changed inline headers together with the SDK at integration.

## Hosted scope

| Fixture | Checks |
| --- | --- |
| linux_sysv_tests | Segment, creator real UID and global bounds, removal, generation reuse, semaphore vectors, message selection and wire layouts. |
| linux_sysv_calls in linux_pipe_tests | Ten Linux register and byte layouts, including IPC_INFO limits, time64 and the old ipc multiplexer where present. |
| native_shared_files_tests | Real page pool and shared file index with synthetic RAM. Fill a maximum segment in a 64 MiB pool and still reserve half the user quota. Check a larger pool, holes, failed reservations, alias reuse and final release. Run the C++ fixture directly for a build without sanitizers. |
| linux_sysv_runtime in module_file_signal_tests | Synthetic x86_64 traps, failed mapping updates, RLIMIT_AS, fork of cold pages, first access, shared frame identity, SHM_INFO, split detach, SEM_UNDO through the exec retirement hook and exit. Check interruption, timeout before a late wake, and SIGKILL with a System V receiver and a POSIX sender blocked in one process. |
| linux_mqueue_abi_tests and linux_mqueue_tests | Ten sigevent layouts and a synthetic x86_64 runtime. Replay the musl socket, registration and blocking receive. Check copy faults, one shot, socket reuse, explicit cancellation, descriptor close, clock changes, signal restart and waiter cleanup. |
| linux_route_change_tests and linux_route_program_tests | Existing route message operations and datagram boundaries on the shared receive path. |
| procfs_tests | Both IPC trees, parent links, names, unique inode numbers, inventory RSS and exported limits. |

System V tickets use tag 0x56. Queue readiness uses 0x57 and queue
operations use 0x51 with separate timed and untimed keys. The System V
lock and page cache have rank 40. The queue and inotify locks have rank
41. Equal ranks are independent and cannot nest. The signal gate covers
the transfer decision and waiter retirement. The cookie path leaves the
descriptor and queue locks before entering the network gate. The runtime
fixtures compare lock violation counters with OK_HOSTED_LOCK_MODEL and
OK_LOCK_DEBUG enabled.

## Guest follow-up

Exercise musl pthread callbacks, cancellation and process replacement
on all ten profiles. Check MIT-SHM at 3840 by 2160 and database-style
shared buffers with multiple independent processes. On a 64 MiB guest
touch the reported maximum while another program allocates memory and
performs I/O. Compare ipcs and procfs with actual faults and exit.
Race fault, fork, detach, removal and signals on SMP. Hosted fixtures
cannot establish PTE visibility, hardware fault delivery, scheduler
progress under pressure or application compatibility.
