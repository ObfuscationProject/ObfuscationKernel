# Linux POSIX message queues

The Linux personality shares one queue namespace. A libc strips the leading
slash before the syscall. The remaining name is a single component of at
most 255 bytes. The creator's effective IDs and file creation mask set the
owner, group and permissions. A subsequent open checks effective IDs and
supplementary groups. Only the owner or root can remove the name.
Unlink makes the name immediately reusable. Open descriptions, including
ones pinned by a waiter, keep the old queue alive.

| Operation | ABI |
| --- | --- |
| mq_open, mq_unlink | Target open flags and a NUL-terminated name |
| mq_getsetattr | Eight target longs, with four zeroed reserved words on output |
| mq_timedsend, mq_timedreceive | Native timespec on every profile except rv32 |
| mq_timedsend_time64, mq_timedreceive_time64 | Kernel timespec on all five 32-bit profiles, including rv32 |
| mq_notify | A 64-byte sigevent with a target-width value word |

The [generated numbers](../../include/ok/abi/linux_profile_data.hpp)
select the operation. The following entries are in syscall order for
open, unlink, timed send, timed receive, notify and getsetattr.

| Profile | Six ordinary numbers | time64 send and receive |
| --- | --- | --- |
| i386 | 277–282 | 418, 419 |
| x86_64 | 240–245 | — |
| aarch64, rv64, loongarch64 | 180–185 | — |
| arm32 | 274–279 | 418, 419 |
| rv32 | 180, 181, —, —, 184, 185 | 418, 419 |
| mips | 4271–4276 | 4418, 4419 |
| mips64 | 5230–5235 | — |
| ppc | 262–267 | 418, 419 |

`queue_call` in [mqueue.cpp](../../src/user/runtime/mqueue.cpp) uses
[QueueCodec](../../src/user/runtime/mqueue_abi.hpp). An empty name
returns ENOENT. A slash, `.` or `..` returns EACCES. O32 takes the fifth
argument from the caller's stack. Message priorities run from 0 through
32767. The queue keeps equal priorities in arrival order. The receive
buffer must cover the configured message size even for a zero-byte
message. Copying the payload and optional priority precedes removal.

Senders and receivers each wait in arrival order. A sender keeps a private
copy of its input while blocked. A receiver retains the output addresses.
Each wait owns a counted description reference and a scheduler ticket.
Only the head of each list can make progress. Retirement, including an
output fault, passes the turn on. Absolute CLOCK_REALTIME deadlines use
the scheduler deadline tree and are sampled again on wake or a wall
clock change. A caught signal interrupts a timed wait with EINTR even
under SA_RESTART. An untimed wait uses the usual syscall restart policy.

## File operations and notification

Each open has its own nonblocking bit and status read position. Dup, fork
and SCM_RIGHTS share the open description. Fresh descriptors have
FD_CLOEXEC. The regular-file status has size 80 and a link count of zero
after unlink. Reads return the Linux QSIZE, NOTIFY, SIGNO and NOTIFY_PID
line. Poll and select report data and space independently. Epoll tracks
both transitions across independent opens of the same queue.

A queue admits one registration. SIGEV_NONE consumes it silently.
SIGEV_SIGNAL supplies SI_MESGQ, the sender's process ID and real UID,
and the registering caller's value. A send into an empty queue fires it
unless a receiver is waiting. Signal queue exhaustion fails that send
with EAGAIN and leaves the registration in place. Closing any descriptor
for the queue in the registering process cancels the registration,
including descriptor teardown at exit. Other processes cannot cancel it.
For SIGEV_THREAD the musl 1.2.5 helper creates a close-on-exec raw
AF_NETLINK socket with protocol zero. The kernel takes a counted
reference to the route socket named by sigev_signo and copies 32 bytes
from the target pointer in sigev_value at registration. It reserves one
socket packet page, separate from queue payload storage. Delivery sets
the last byte to 1. Explicit removal and owner close set it to 2. Both
enqueue one datagram and wake the route socket after releasing the
descriptor and queue locks. A full socket reports its usual ENOBUFS.

The helper receives with MSG_NOSIGNAL and MSG_WAITALL. Datagram boundaries
still apply. The helper creates the thread and runs the callback in
user space. The kernel handles only the cookie exchange.

## Bounds and lifetime

The [limits](../../include/ok/sched/mqueue_limits.hpp) appear as decimal,
read-only files in `/proc/sys/fs/mqueue`.

| File | Meaning |
| --- | --- |
| queues_max | 256 queues, including unlinked queues still held open |
| msg_max, msg_default | 10 messages per queue |
| msgsize_max, msgsize_default | 8192 bytes per message |
| bytes_max | 8 MiB of queue and staged payload pages system-wide |
| user_default | Initial soft and hard RLIMIT_MSGQUEUE of 819200 bytes |
| waiters_max | 256 fixed continuation slots system-wide |

The page pool supplies one metadata page and the page-rounded product
of mq_maxmsg and mq_msgsize on creation. The creator's real UID owns
this reservation until the last reference and name are both gone.
An over-limit creation returns EMFILE. A blocked sender additionally
reserves page-rounded payload space against its real UID until completion
or cancellation. A failed reservation returns ENOMEM. This accounting
uses kernel page costs and can differ from Linux's byte charge for
headers and priority nodes. The queue and message ceilings also apply
to root. The scheduler's final resource drain removes unused names.

The signal gate serializes operations and waiter retirement. The `mqueue`
lock (rank 41) protects the namespace, page accounting, close cancellation and
metadata snapshots. Copies, signal generation and wakeups run outside
the queue lock. There is no mountable mqueue filesystem or /dev/mqueue
directory. Queue operations use the dedicated namespace.

## Checks

`scripts/test_linux_mqueue.py` builds the hosted layout and queue
models. Check a real libc helper, signal delivery and close races in
a guest. The [route socket](network.md#route-netlink) handles the cookie.
