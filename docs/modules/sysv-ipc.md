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

## Linux call paths

[linux_bootstrap.hpp](../../include/ok/user/linux_bootstrap.hpp) first
checks for a saved wait. New calls use the profile's
[SysvWire](../../include/ok/abi/linux_sysv.hpp) and
[sysv_call](../../src/user/runtime/sysv.hpp). Control requests go to
[sysv_control.hpp](../../include/ok/ipc/sysv_control.hpp).
The general lock covers dispatch. `sysv` has rank 40.

All ten profiles have direct shmget, shmat, shmdt, shmctl, semget,
semctl, msgget, msgsnd, msgrcv and msgctl numbers. A dash below means
no direct number in [the profile table](../../include/ok/abi/linux_profile_data.hpp).

| Profile | ipc | semop | semtimedop | semtimedop_time64 |
| --- | --- | --- | --- | --- |
| i386, ppc | 117 | — | — | 420 |
| x86_64 | — | 65 | 220 | — |
| arm32 | — | 298 | 312 | 420 |
| aarch64, rv64, loongarch64 | — | 193 | 192 | — |
| rv32 | — | 193 | — | 420 |
| mips | 4117 | — | — | 4420 |
| mips64 | — | 5063 | 5214 | — |

`SysvWire::size` selects the following control record sizes in bytes.
See `src/user/runtime/sysv.hpp` for input validation and copyout.

| Profile | Shared memory | Semaphores | Messages |
| --- | ---: | ---: | ---: |
| i386, arm32, rv32 | 84 | 64 | 88 |
| mips | 72 | 56 | 88 |
| ppc | 96 | 80 | 104 |
| x86_64 | 112 | 104 | 120 |
| aarch64, rv64, loongarch64, mips64 | 112 | 88 | 120 |

For `ipc`, selectors 1–4 cover semaphores, 11–14 cover messages
and 21–24 cover shared memory. The multiplexer rearranges arguments.
In particular, legacy shmat writes the address through a result pointer.

## Storage and waits

The constants in `include/ok/ipc/sysv.hpp` bound all three tables.
The IPC lock serializes metadata, message selection, semaphore vectors,
undo adjustments and scheduler tickets. User copies take place outside
the lock. The wire codec uses the selected Linux profile, including the
old `ipc` argument permutations, target word size, byte order and split
timestamp fields. The supported control structures use IPC_64 layouts.

| Object | Limits | Lifetime |
|---|---|---|
| Shared segment | 16 segments, memory-dependent page limits below, 128 attachments across all processes | One shared file per segment. The page pool charges each backing frame once. A fork retains aliases and copies the attachment masks. Unmap and fixed replacement remove the affected pages from those masks. Exec and exit drop remaining attachments. |
| Semaphore set | 16 sets, 32 semaphores per set, 32 operations per vector, values through 32,767 | A vector commits all values and its adjustments together. Up to 128 process and set pairs can hold undo adjustments. Fork starts without adjustments. Exec preserves them. Exit applies them. SETVAL, SETALL and removal clear affected adjustments. |
| Message queue | 16 queues, 2,048 bytes per message, 8,192 bytes per queue, 64 messages across all queues | The kernel copies the payload before a sender waits. Selection supports FIFO, exact type, lowest eligible type, MSG_EXCEPT and nondestructive MSG_COPY with IPC_NOWAIT. MSG_NOERROR permits truncation. |

### Shared memory budget

Let U be the [native user page quota](memory.md) in 4096-byte pages.
At pool activation the kernel takes free frames after boot allocations
and subtracts the kernel object reserve. This excludes reserved RAM,
the kernel image and metadata. The limits stay stable as workloads
come and go. All divisions round down.

- One segment can use up to U/4 pages, capped at 32,768 pages (128 MiB).
  The cap bounds the attachment masks to 4 KiB each. A pool with 128 MiB
  of user capacity admits a 32 MiB segment.
- The creator's real UID can hold U/3 pages across processes and
  segments, including those awaiting last detach. IPC_SET changes
  permissions and ownership independently of this charge.
- All segments together can use U/2 pages, capped at the combined
  capacity of the 16 slots. A single maximum request on a 64 MiB
  machine therefore promises less than 16 MiB of data. Other users,
  ordinary mappings and kernel allocations still need free memory.

shmget rounds up to whole pages and buys one physical promise per page
from the native pool. The shared file index uses kernel object pages.
A segment larger than shmmax fails with EINVAL. Table or UID exhaustion
returns ENOSPC. Insufficient backing or metadata returns ENOMEM.
SHM_NORESERVE does not waive the charge. Each shmat consumes address
space under RLIMIT_AS. A process with MCL_FUTURE also applies
its [locking policy](memory.md#memory-locking). Fork copies cold records without promising the same pages again.

First access exchanges a promise for a zeroed canonical file frame.
Each mapping installs its own alias. Failed translation publication
drops the attempted alias and leaves the initialized page in the segment.
IPC_RMID releases remaining promises and frames after the last attachment
and in-flight attach retire. Frame pins can delay physical reclamation.
IPC_INFO and /proc/sys/kernel report shmmax in bytes and shmall in pages.
SHM_INFO counts promised plus resident pages in shm_tot and distinct
resident pages in shm_rss. /proc/sysvipc/shm reports RSS in bytes.
There is no swap backing.

### Blocking calls

Up to 32 calls can wait across the tables. A state change retries the
oldest satisfiable request first. The scheduler ticket must still be
live before a vector or transfer commits. Removal wakes blocked calls
with EIDRM. A normal receive removes the selected message before copyout. A bad
output address can therefore lose that message. A caught signal returns EINTR even with SA_RESTART. A
relative semtimedop timeout returns EAGAIN. Exhausting bounded request,
message or undo storage returns ENOMEM.

Shared memory supports SHM_RDONLY, SHM_RND and SHM_REMAP. Huge pages,
executable attachment, SHM_LOCK and SHM_UNLOCK are unsupported. A
segment cannot grow by mremap. The [procfs tables](procfs.md) expose
the configured limits and current objects.

## Verification

The object and layout models use `scripts/test_linux_sysv.py`.
`tests/host/linux_sysv_calls.hpp` in the pipe adapter fixture exercises the ten trap layouts and the module
file signal fixture steps waits, signal races, removal, undo and shared
page lifetime. The procfs fixture checks the directories and limits.

In each guest run the os-test basic sys_shm, sys_sem and sys_msg cases.
Check ipcs and ipcrm across UIDs, sharing on fork, detach on exec,
removal while blocked, interrupted timed operations and memory pressure.
Verify old ipc calls on i386, MIPS O32 and PPC, and timestamps beyond
2038 on 32-bit guests. Hosted fixtures do not execute guest code.
