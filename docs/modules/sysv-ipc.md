# System V IPC

The Linux personality shares one IPC namespace. A key of zero creates
a private object. Otherwise each object class has its own key lookup.
Identifiers combine a slot and a generation. Removal invalidates the
identifier before slot reuse, except for shared segments with outstanding
attachments. Those lose the key immediately and keep the identifier
until the last detach.

The runtime uses effective UID, effective GID and supplementary groups.
The owner and creator can set attributes and remove objects. Effective
UID zero supplies the project's privileged override. There are no
independent Linux capability sets or IPC namespaces. The STAT commands
require read access except for the indexed STAT_ANY forms.

## Storage and waits

The constants in `include/ok/ipc/sysv.hpp` bound all three tables.
The IPC lock serializes metadata, message selection, semaphore vectors,
undo adjustments and scheduler tickets. User copies take place outside
the lock. The wire codec uses the selected Linux profile, including the
old `ipc` argument permutations, target word size, byte order and split
timestamp fields. The supported control structures use IPC_64 layouts.

| Object | Limits | Lifetime |
|---|---|---|
| Shared segment | 16 segments, 1 MiB each, 1,024 pages total, 128 attachments across all processes | One shared file per segment. The page pool charges each backing frame once. A fork retains aliases and copies the attachment masks. Unmap and fixed replacement remove the affected pages from those masks. Exec and exit drop remaining attachments. |
| Semaphore set | 16 sets, 32 semaphores per set, 32 operations per vector, values through 32,767 | A vector commits all values and its adjustments together. Up to 128 process and set pairs can hold undo adjustments. Fork starts without adjustments. Exec preserves them. Exit applies them. SETVAL, SETALL and removal clear affected adjustments. |
| Message queue | 16 queues, 2,048 bytes per message, 8,192 bytes per queue, 64 messages across all queues | The kernel copies the payload before a sender waits. Selection supports FIFO, exact type, lowest eligible type, MSG_EXCEPT and nondestructive MSG_COPY with IPC_NOWAIT. MSG_NOERROR permits truncation. |

Up to 32 calls can wait across the tables. A state change retries the
oldest satisfiable request first. The scheduler ticket must still be
live before a vector or transfer commits. Removal wakes blocked calls
with EIDRM. A caught signal returns EINTR even with SA_RESTART. A
relative semtimedop timeout returns EAGAIN. Exhausting bounded request,
message or undo storage returns ENOMEM.

Shared memory supports SHM_RDONLY, SHM_RND and SHM_REMAP. Huge pages,
executable attachment, SHM_LOCK and SHM_UNLOCK are unsupported. A
segment cannot grow by mremap. The [procfs tables](procfs.md) expose
the configured limits and current objects.

## Verification

The object and layout models use `scripts/test_linux_sysv.py`.
The pipe adapter fixture exercises the ten trap layouts and the module
file signal fixture steps waits, signal races, removal, undo and shared
page lifetime. The procfs fixture checks the directories and limits.

In each guest run the os-test basic sys_shm, sys_sem and sys_msg cases.
Check ipcs and ipcrm across UIDs, data sharing after fork and exec,
removal while blocked, interrupted timed operations and memory pressure.
Verify old ipc calls on i386, MIPS O32 and PPC, and timestamps beyond
2038 on 32-bit guests. Hosted fixtures do not execute guest code.
