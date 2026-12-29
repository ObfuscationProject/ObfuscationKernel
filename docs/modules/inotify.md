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
| Instances per creator real UID | 128, or half of the UID's pages | EMFILE |
| Watches across those instances | 8192, 56 to a page | ENOSPC |
| Instances in the kernel | 256 | ENFILE |
| Ordinary records per instance | 64, 12 without a further page | One reserved overflow record |
| Pages per creator real UID | An eighth of the object reserve | EMFILE, ENOSPC or overflow |
| Pages in the kernel | A quarter of the object reserve | ENFILE, ENOSPC or overflow |

The object reserve is the sixteenth of the free memory at startup, 256
pages at least, that user pages never take ([memory](memory.md)). A machine
with 56 MiB free at startup reserves 896 pages. All instances, watches and
unread events together get 224 of them, one user 112 and at most 56
instances. The smallest reserve gives 64, 32 and 16. From about 128 MiB on
the page share admits all 128 instances of a user.

[Procfs](procfs.md) has `/proc/sys/fs/mqueue`. It has no
`/proc/sys/fs/inotify` controls. See
[the notification service](../../src/fs/inotify.hpp) for the limits
and the `inotify` lock at rank 41.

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
uses the retained node slot. A rename also updates open descriptions
that used a case variant or short alias of the moved name. The mounted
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
* A directory reached as `.` or `..`, or through the empty path, reports
  to its parent under the name of its own entry. The name is looked up only
  while some watch exists. A directory opened that way before the first
  watch reports later reads and its close to its own watches only. A mount
  root and the namespace root have no parent to tell.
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

Initialization takes one page. It holds the instance, twelve records and
the loss marker. More unread events take pages of fourteen records, which
go back as soon as the queue is empty. When the quota or the pool has no
page left, or 64 records wait, the queue reports a loss. Its marker has a
place of its own, so this needs no memory. Adding a watch grows storage by
pages of 56 entries. A failed growth returns ENOSPC. Removed slots are
reused and the pages stay until final close. Adjacent unread records coalesce when
wd, mask, cookie and name all agree. A head being copied is excluded.
On loss the queue reserves one `IN_Q_OVERFLOW` with wd -1 and cookie zero.
No second loss marker is inserted until that one is read. Rescan the
directory to rebuild state after loss.

Open lists the alias in its description slot right after the lookup,
before anything that can wait: truncation behind a checkpoint, a FIFO peer
or a module. A new file's provider lists it in the same step that creates
the entry. From then on moves and removals change the listed name. The
open reports `IN_OPEN` only when the descriptor is installed. A failed or
cancelled open takes the alias off the list and reports nothing.

For an unwatched RAM open under the original name, the pending reference
keeps the node's name and inode alive. The slot records the parent and
borrows the node until a watch or name change needs the full alias.
Renamed entries and hard links with other names keep their own spelling.
A bitmap of listed slots lets a scanner skip empty description slots.
Publication sets the bit before sampling watch interest. Withdrawal clears
the pointer and bit before checking for a scanner holding the alias.

Between a lookup and the listing another CPU can change the name. A
move or removal that can affect an alias raises a count kept for its parent, after the
provider changed the entry and before the search for aliases. The lookup
notes the count first. If it has moved when the alias is listed, the open
looks the path up again. After sixteen collisions it goes on without a
name, and only the watches on the file itself hear of it. Path calls such
as chmod and truncate use a list of their own in the same way, chmod and
its kind only while watches exist. A checked RAM removal or move can skip
the count and alias scan when no watches exist and its retained operands
have no other references. An open in progress would hold another reference.

Listing checks a shared interest word. A possible hit checks the inode and
parent buckets before taking the lock for exact matching. Hash collisions
can take this slower path. Changes to watches and names refresh the
interest bits of existing open descriptions. Install, read, write and final
close check the slot bit. Without an interested watch no notification
memory is allocated on these paths. The hosted counts cover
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
provider models with all ten Linux record layouts. It renames and unlinks
files under parked opens, lets a rename in between a lookup and its
listing, reuses a slot in the middle of a scan and exhausts a small page
reserve. The rename adapter
test checks the target syscall registers, move records and `FIONREAD`
on every profile. The x86_64 desktop and signal models exercise user
copies, poll, select, epoll, blocking, interruption and page exhaustion.
The FAT32 orphan and mounted ext4 rename tests check their own provider
hooks. `scripts/test_media.py` checks paired exFAT move events and an
open name tracked through an alternate spelling. The debug kernel checks the configured record codec. These are
model checks.

Build [the guest program](../../tests/linux/inotify.c) with the target
Linux libc. Run it with a writable directory argument on RAM and ext4.
It saves a file by renaming a temporary file over it, checks readiness,
rescans after overflow and exercises signal interruption and fork. It
also renames a FIFO under a waiting opener, races opens against renames,
reaches directories through dots and fills the instance quota. Run
the actual editor, file manager and language watchers in ObfuscationOS
as separate integration checks.
