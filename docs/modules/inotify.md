# Directory notifications

## Current behaviour

Linux inotify_init, inotify_init1, inotify_add_watch and inotify_rm_watch
are unimplemented (ENOSYS). The VFS retries pending operations and keeps
references for lookup, mount and provider lifetime. Those internal waits
carry neither committed namespace changes nor child names to observers.
Readiness of a directory descriptor does not indicate a change to its
children. A file manager must rescan. An editor watching only an open
file also misses replacement by a temporary file renamed over its name.

## Proposed implementation

1. Give each instance a pollable open file description, shared by dup and
   fork. Support NONBLOCK and CLOEXEC on init1. Account instances and
   watches by real UID and bound queue storage independently. Return
   EMFILE for exhausted instance quota and ENOSPC for watch quota.
2. Resolve with the caller's credentials and read permission. Key watches
   by filesystem instance and stable inode generation. Use a weak identity
   with a teardown callback so a watch cannot prevent unlink or unmount.
   Re-adding the same object reuses its watch descriptor. Implement mask
   replacement, MASK_ADD, MASK_CREATE, ONLYDIR, DONT_FOLLOW, EXCL_UNLINK
   and ONESHOT. Watches are per directory, without recursive descent.
3. At successful create, link, unlink, mkdir, rmdir and rename, record the
   retained parent identities and child basenames before releasing namespace
   serialization. Emit CREATE, DELETE and MOVED_FROM / MOVED_TO with one
   nonzero cookie per successful move, including moves between watched
   directories. Include ISDIR. A replaced target and an open unlinked file
   need their own link-count and lifetime events. Failed operations and
   rolled back updates publish nothing.
4. Carry parent and alias information on open handles for OPEN, ACCESS,
   MODIFY, ATTRIB and CLOSE_WRITE / CLOSE_NOWRITE. Include truncate,
   permissions, timestamp changes and last close. Report MOVE_SELF and
   DELETE_SELF for the watched inode. Emit UNMOUNT on detach and IGNORED
   on automatic removal, explicit removal or the end of ONESHOT. A watch
   on the old inode never silently follows a replacement.
5. Stage bounded event records under mutation ordering. Publish in order
   outside provider locks and wake readers after releasing the queue lock.
   Coalesce adjacent identical unread events. Reserve space for a single
   Q_OVERFLOW with wd -1 so consumers know to rescan after loss. Never
   allocate or fault on user memory in the provider path.
6. Encode wd, mask, cookie and len as four target-endian 32-bit fields
   followed by a NUL-terminated padded child name, or len zero for self
   events. Read whole records only. Return EINVAL for a short first buffer,
   EAGAIN for an empty nonblocking queue and preserve unread records on
   a failed copy. Implement interruptible waits, poll/select, epoll and
   FIONREAD on the same queue. Last close cancels waits and frees charges.

Ten-profile models should cover rename-over-save, cross-directory cookies,
hard links, unlink while open, failed provider mutations, watch deletion
during read, overflow and descriptor sharing. Guest tests must exercise a
real editor's atomic save and a file manager's rescan after overflow.
