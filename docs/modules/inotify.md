# Linux directory and file notifications

## Interface

All ten Linux profiles implement `inotify_init1`, `inotify_add_watch` and
`inotify_rm_watch`. The older `inotify_init` is available on i386, x86_64,
arm32, mips, mips64 and ppc. The generic tables for aarch64, rv32, rv64 and
loongarch64 have no number for it. The numbers come from
[`generate_linux_abi.py`](../../scripts/generate_linux_abi.py).
There is no new native call.

An instance is a read-only open file description. `IN_NONBLOCK` sets the
shared status flag and `IN_CLOEXEC` sets the descriptor flag. Other init
flags fail with EINVAL. Dup and fork share the watches and the read
position. The last reference removes epoll registrations, wakes waiters,
discards unread events and returns all pages and charges.

| Resource | Limit | Exhaustion |
| --- | ---: | --- |
| Instances per creator real UID | 128 | EMFILE |
| Watches across those instances | 8192 | ENOSPC |
| Instances in the kernel | 256 | ENFILE |
| Ordinary records per instance | 64 | One reserved overflow record |

The procfs provider has no `/proc/sys/fs` directory. These limits are
fixed in [the notification service](../../src/fs/inotify.hpp).

## Watches and file lifetime

Lookup uses the caller's starting directory, search permissions and read
access to the target. `IN_ONLYDIR` requires a directory. `IN_DONT_FOLLOW`
selects a final symlink itself. One watch per instance and inode covers
all its hard links. A second add replaces the mask and returns the same
wd. `IN_MASK_ADD` merges masks. `IN_MASK_CREATE` returns EEXIST for an
existing watch. Combining those two flags or omitting all event bits
returns EINVAL. A watch covers immediate children only.

Watches contain weak identities. RAM assigns inode numbers independently
of reusable node slots. Device-backed ext4 keys on the mount object and
inode number, so eviction of an idle cache entry preserves a watch. FAT
uses the retained node slot for its supported operations. The mounted
metadata ext4 provider reports changes at its verified publication epoch
and retires an orphan's watch at reclamation. The provider retires the
old watch before a freed identity can be used again. A mount
detach produces `IN_UNMOUNT` and then `IN_IGNORED`. Explicit removal, final
deletion and the first matching event of an `IN_ONESHOT` watch also end
with `IN_IGNORED`. Watch descriptors increase within an instance, so an
unread event cannot be mistaken for one on a newly installed watch.

## Changes

* Create, link, mkdir and symlink report `IN_CREATE`. Unlink and rmdir
  report `IN_DELETE`. Named events carry the basename and set `IN_ISDIR`
  for a directory. Link count changes on files report `IN_ATTRIB`.
* Rename reports `IN_MOVED_FROM` and `IN_MOVED_TO` with the same nonzero
  cookie, even between directories. A watch on the moved inode gets
  `IN_MOVE_SELF`. A rename over another file leaves the old watch on the
  displaced inode. A watch on its parent sees the incoming name. Editors
  can use that name to install a watch on the replacement.
* Losing the last link leads to `IN_DELETE_SELF` when the final reference
  goes away. An open description remembers the particular parent and
  basename used to open it. A move updates that alias. After unlink the
  parent still gets handle events for that name unless the watch has
  `IN_EXCL_UNLINK`. Other hard links keep their own names.
* Successful opens, nonempty reads and writes, directory reads, truncation,
  mode, ownership and timestamp changes report `IN_OPEN`, `IN_ACCESS`,
  `IN_MODIFY` or `IN_ATTRIB`. The final close of a writable description
  produces `IN_CLOSE_WRITE`, including when no bytes were written. Other
  opens end with `IN_CLOSE_NOWRITE`. Path-only descriptors skip open and
  close events. The service does not trace individual memory-mapped stores.

## Publication and loss

The RAM topology lock and the [ext4 operation gate](ext4-storage.md)
order namespace commits. Only accepted changes stage records. An operation
copies names into preallocated queue slots under the [notification
lock](locking.md), then publishes after leaving the provider. A second
publisher that finishes first cannot expose records beyond an unfinished
batch. Each queue exposes only its contiguous published prefix. Wakes run
after unlocking.

Initialization reserves one file page for the instance and five for queue
storage. Failure returns ENOMEM and releases partial reservations. Adding
a watch grows storage by pages of 56 entries. A failed growth returns
ENOSPC. Removed slots are reused and the pages stay until final close.
Delivery needs no page allocation. Adjacent unread records coalesce when
wd, mask, cookie and name all agree. A head being copied is excluded.
On loss the queue reserves one `IN_Q_OVERFLOW` with wd -1 and cookie zero.
No second loss marker is inserted until that one is read. Rescan the
directory to rebuild state after loss.

Open publishes the alias in its description slot and checks a shared
interest word. A possible hit checks the inode and parent buckets before
taking the lock for exact matching. Hash collisions can take this slower
path. Changes to watches and names refresh the interest bits of existing
open descriptions. Read, write and final close check the slot bit. No
notification memory is allocated on these paths. The hosted counts cover
the notification checks, lock entries and page requests separately from
ordinary VFS and descriptor bookkeeping.

## Reading and waiting

Each record starts with four target-endian 32-bit fields, `wd`, `mask`,
`cookie` and `len`. A child name includes a NUL and zero padding up to
a multiple of 16 bytes. A self event has `len == 0`. The size is always
`16 + len`, independent of pointer width.

Read and readv transfer whole records. A short first buffer gives EINVAL.
A fault leaves the record queued. A completed prefix is returned before
a short buffer or a fault on a later record. The reader reserves the head,
releases the lock for copying, then consumes it only on success. An empty
nonblocking read gives EAGAIN. A blocking reader registers an interruptible
wait under the same lock as its empty check. The descriptor restart
binding supplies EINTR or a fresh read under SA_RESTART. Poll, select,
epoll and `FIONREAD` observe the same published bytes. After publication
the queue wakes the channel for that instance and generation. Epoll
queues the matching watches and rechecks the byte count before delivery.

## Checks

`scripts/test_linux_inotify.py` drives the hosted queue, descriptor and
provider models with all ten Linux record layouts. The rename adapter
test checks the target syscall registers, move records and `FIONREAD`
on every profile. The x86_64 desktop and signal models exercise user
copies, poll, select, epoll, blocking, interruption and page exhaustion.
The FAT32 orphan and mounted ext4 rename tests check their own provider
hooks. The debug kernel checks the configured record codec. These are
model checks.

Build [the guest program](../../tests/linux/inotify.c) with the target
Linux libc. Run it with a writable directory argument on RAM and ext4.
It saves a file by renaming a temporary file over it, checks readiness,
rescans after overflow and exercises signal interruption and fork. Run
the actual editor, file manager and language watchers in ObfuscationOS
as separate integration checks.
