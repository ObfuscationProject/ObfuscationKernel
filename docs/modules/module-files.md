# Module files: character devices, user copies, anonymous files, sysfs

Stage K2 of the GPU plan (`docs/plans/GPU.md`, branch `docs/graphics-plan`)
gives native modules what the Linux DRM drivers of ObfuscationOS need to
serve user processes: character devices with per-open state (row 12), copies
from and to the calling process (row 13), anonymous file descriptors (row
14), sysfs nodes for libdrm's device discovery (row 16) and driver-backed
user mappings (row 15). The kernel interprets
none of the DRM uAPI: it routes the calls of both personalities to the module
and supplies the file machinery the ioctls create.

This document is the design the implementation follows (written before it).
Status per row is in the table; "Not yet" lists what is left.

| GPU plan row | Status | Exports (`ok/core/module_files.hpp`) |
| --- | --- | --- |
| 12 Character devices | done | `native_module_register_chrdev`, `_unregister_chrdev`, `_chrdev_major`, `_chrdev_add_node`, `_chrdev_remove_node`, `_file_wake` |
| 13 User copies | done | `native_module_copy_from_user`, `_copy_to_user`, `_get_user`, `_put_user`, `_user_range` |
| 14 Anonymous files | done | `native_module_anon_file_create`, `_file_install`, `_file_get`, `_file_reference`, `_file_put` |
| 16 sysfs device nodes | done | `native_module_sysfs_device` |
| 15 Driver-backed user mappings | done (below) | `native_module_unmap_mapping_range`; `ModuleFileOperations::mmap`, `fault`, `map_open`, `map_close` |
| Decision 6 | done | `/dev/displayN` on 240 (`display-input.md`) |

## Objects

`ok::fs::ModuleFileTable` (`ok/fs/module_file_table.hpp`, header-inline, so
every kernel unit and hosted model that names a descriptor's module file has
it) owns three fixed tables. The kernel has one instance,
`kernel_module_files` (kernel state, `ok/core/kernel_state.hpp`); the exports
are in `src/core/module_files.cpp`.

| Object | Capacity | What it is |
| --- | --- | --- |
| Region (`ModuleCharRegion`) | 8 | A character major and a minor range a module registered, with its operations and driver data |
| Device node | 16 | A `/dev` node naming one minor of a region: `/dev/NAME` or `/dev/DIR/NAME` (one directory level, at most 4 directories) |
| File (`ModuleFile`) | 128, and 256 for the kernel | One open of a character device, or one anonymous file: the module's operations and private data, the kernel's reference count |

Records are named by slot and generation. A module holds pointers to its
regions and files; the kernel takes the pointer back to its slot and checks
the generation (a stale or forged pointer is refused). The table, regions,
nodes and files are kernel memory, not charged to a module: their number is
bounded by the capacities above.

The kernel's own services use the same table and page runs for their nodes
(`window-service.md`). They own slot 16 (`kernel_file_slot`,
`kernel_memory_slot`), which no module context can name, with files of their
own, so neither side can use up the other's. The window node refuses
ordinary opens once 220 of its 256 files are open, its services' included. Root and manager-designated
service opens can reach the reserve. The node checks authorization
again before taking a reserved file. Poll and epoll pass the waiting
process's identity to the window node even on a rescan from another task.

The table reserves misc 10:244 and the top-level name `audio0` for kernel
playback. Root may use checked chown and chmod on that node to assign a
dedicated mixer account. The table holds the credentials with the node,
so withdrawal clears them. Other module nodes retain their fixed access.

### The operations (a runtime boundary)

`ModuleFileOperations` is an abstract class the module implements, one
object per kind of file (the DRM device, a dma-buf, a sync_file). Files are
chosen at run time from whatever modules loaded, so this is virtual
(AGENTS.md); the helpers (copies, install, get) are plain exported
functions.

| Operation | Called | Default |
| --- | --- | --- |
| `open(file, call)` | A path open of a node (not for anonymous files); sets `file.private_data` | success |
| `release(file)` | Once, when the last reference went (last descriptor closed and every module reference dropped) | required |
| `ioctl(file, call, command, argument)` | `ioctl` with the raw request number and the raw argument word (a user pointer for DRM) | `-ENOTTY` |
| `read(file, call, buffer, size, position)` | `read` | `-EINVAL` |
| `write(file, call, buffer, size, position)` | `write` | `-EINVAL` |
| `poll(file, call)` | `poll`, `select`, `epoll`: the ready mask (Linux `POLL*` bits) | `POLLIN \| POLLOUT` |

Results are `i64`: a count or zero, or a negative errno in Linux's generic
numbering (`ok/uapi/syscall.h`'s `OK_E*`). The kernel calls `read` as if the
file were non-blocking: a module that has nothing returns `-EAGAIN`, and the
kernel parks a blocking caller on the file's wait channel until the module
calls `native_module_file_wake` (below). `ioctl` may wait in place (rows 8 to
11: the caller drives CPU 0's tasks or spins).

`ModuleFile` is an ABI struct with public fields the module reads and
writes, as Linux code uses `struct file`:

```cpp
struct ModuleFile {
    ModuleFileOperations *operations;
    void *private_data; // the module's, per open (set by open or at creation)
    void *driver_data;  // the region's (character devices); null for anonymous files
    u32 major, minor;   // 0, 0 for anonymous files
    u32 flags;          // access mode and O_NONBLOCK as opened (OK_O_*)
    u32 reserved;
};
```

### The call (`ModuleCall`)

Every operation that runs for a process receives a `ModuleCall`: the caller's
pid, tid, real and effective ids, its personality and the descriptor's
`O_NONBLOCK`, plus an opaque pointer to its address space. The call is valid
only during the operation; a module must not keep it. The user copies (row 13)
and `native_module_file_install`/`_get` (row 14) take it, so they always name
the calling process, never a global "current". `release` has no call: it may
run at process exit or from another process's close.

## Row 12: character devices

`native_module_register_chrdev(context, major, first_minor, count, name,
operations, driver_data)` reserves `count` minors (1 to 256) of `major`:

- `major` 0 picks a free major from 254 down to 234 (Linux's dynamic range),
  skipping 240;
- 226 (DRM) is allowed and is the reason for this interface;
- the kernel's own majors are refused (`denied`): 1 (memory devices), 4 and
  5 (terminals), 10 (misc, the seat), 13 (input), 136 (PTYs), 240 (displays);
- an overlapping range is refused (`already_exists`).

`native_module_chrdev_add_node(context, region, minor, path, mode)` publishes
a device node: `path` is `NAME` or `DIR/NAME` (`dri/card0`,
`dri/renderD128`), each component 1 to 31 bytes of `[A-Za-z0-9_.-]`. The
device filesystem lists and looks the node up from the table (a directory
appears while it holds a node); its metadata is a character device with the
region's major and the minor, mode `mode & 0777` (0666 for DRM; there are no
`video` or `render` groups yet), root-owned, inode `0x10000 + major * 256 +
minor`. `_chrdev_remove_node` withdraws it; an open description keeps working.

`native_module_unregister_chrdev` withdraws the region's nodes. It is refused
(`busy`) while a file of the region is open. A module must unregister in
`exit`; an exit that leaves a region makes the module defunct (like a
published device).

### Open

`PosixService::openat_limited` asks the node for its module device
(`Node::module_device()`, beside `terminal_node()` and `display_node()`).
The final path lookup captures the identity before querying the leaf.
Open compares it with both answers around the access metadata query and
resolves the path again with the same symlink policy. The second walk
must reach the same node and mount. A change of identity, even
from an empty slot to a device, fails with `ENXIO`. A withdrawn devfs slot
still identifies a module node. Its zero generation also fails with `ENXIO`
if metadata succeeded. Only a checked, nonzero generation reaches the table.
After the check:

1. the table allocates a file for the region and minor and takes a reference
   on the region (`ENXIO` if the region is gone, or the node withdrawn or
   replaced by another one in its slot,
   `ENFILE` when the file table is full);
2. the kernel calls `open(file, call)` with no lock held; a failure frees the
   file and is the open's result;
3. the open description records the node (so `fstat` reports the device
   number) and the file handle (`OpenFileDescription::module_file`); `O_TRUNC`
   and `O_APPEND` are ignored, as by Linux character devices.

### Routing in both personalities

| Call | Native personality | Linux personality |
| --- | --- | --- |
| `ioctl` | `module_file_ioctl` (src/user/runtime/module_files.cpp) before the display and terminal paths | forwarded before the display, interface and terminal paths with the raw request and the raw argument word (`a[2] & word_mask`), like display nodes |
| `read`, `write` | `module_file_io` before the display, desktop, PTY and pipe paths | through the shared native `read`/`write` |
| `poll`, `select`, `ppoll`, `pselect6`, `epoll_wait` | the file's `poll` in the readiness pass; the wait watches the file's channel | the same readiness pass (the Linux bits are mapped as for every descriptor) |
| `mmap` | `module_file_mmap` (row 15) before the display path, under the kernel lock like every file mapping | through the shared native `mmap` |
| `pread64`, `pwrite64` | the module's `read`/`write` with `position` = the offset (the description has no position); a blocking `pread64` parks like `read` | forwarded to the native calls with the decoded 64-bit offset |
| `readv`, `writev` | One module call per segment, skipping empty segments in a multi-vector request. The position advances by the bytes transferred. A blocking read can park on the first nonempty segment. After any progress, `-EAGAIN` or a short transfer returns the byte count. | same |
| `lseek` | Linux's `noop_llseek` (DRM's): 0 for `SEEK_SET`, `SEEK_CUR`, `SEEK_END`, `EINVAL` otherwise | `lseek` and `_llseek` the same in the adapter (`_llseek` stores 0) |
| `fstat` | anonymous files: anon_inode style (row 14) | the same status (`FileStatusProvider::anonymous_inode`), encoded for `fstat`, `newfstatat` and `statx` |
| `dup`, `dup2`, `dup3`, `fcntl(F_DUPFD)`, `SCM_RIGHTS`, `fork`, `close`, `close_range`, exec with `O_CLOEXEC`, exit | the open description's references: the file is released once, when its description's last reference goes | same |

Playback also tracks the opener's last descriptor independently of release.
Close, replacement and range close check for another descriptor naming the
same module file under the files lock. The removed description pins the
file while playback retires the lease and wakes polls outside that lock.
Final release still waits for the last reference.

A module file is never a console, terminal, pipe or socket, so no other path
sees it.

### Locking: off the big kernel lock

GPU ioctls can sleep for milliseconds. With unlocked dispatch enabled,
module transfers, ioctls and the driver mmap callback run without the big
kernel lock (`locking.md`). A continuation or a slot replaced with a module
file can enter a handler with the lock held. The handler drops it around
the driver call and reacquires it before updating kernel state. The file
reference survives the call. A resumed read validates its original module
handle and binds the retained description to dispatch.

- **The route.** Fresh `ioctl`, `read`, `write`, `pread64`, `pwrite64`,
  `readv` and `writev` calls run free even beside sibling threads. The route
  pins the description with a reference when a sibling could close the slot.
  Scalar and vectored transfers pass that description straight to the module
  handler, and held file routes keep the same pin. A missing description
  gives `EBADF`. The device node's `concurrent_io()` does not apply to the
  module's callbacks, which can wait for work on CPU 0. Linux ioctl
  forwarding and native handlers borrow the route pin through
  `PosixService::FileBinding`. A parked poll retains its own references and
  links channels before checking readiness. Epoll waits enter under the
  kernel lock because the set can change. Each epoll probe copies the
  module file handle under the description lock and acquires the file
  for the callback by slot and generation. The registration and waiter
  hold no reference to the watched description.
- **The handlers** take a reference on the file (under `module_files`), drop
  the lock and call the module with no kernel lock held: no BKL, no class A
  lock, no class B gate. The module serializes itself with its own mutexes
  and spin locks (rows 10 and 11). A handler that is reached under the BKL
  anyway (a continuation, the `smp_unlocked=n` arm) works the same way; the
  module must not assume either. A secondary holding the BKL cannot wait
  for CPU 0 to dispatch work. Check `native_module_may_wait()` and defer
  blocking work to an unlocked context when the check fails.
- **`module_files`** (rank 45, class A, one lock) guards the three tables:
  slot allocation, generations, reference counts, region and node state.
  It is a leaf: no other lock is taken inside it, no module code runs under
  it, wakes are sent after it is dropped. A count is a plain integer under
  the lock, not an atomic, for i386. The lock is a `RankedSpinLock` on every
  profile rather than a `FineLock`: a `FineLock`'s type follows
  `OK_ARCH_SMP_START`, which kernel units see and the SDK's flags do not, and
  the distribution's boot glue includes the table's header through the
  device filesystem, so the table must have one layout in both.
- **Release** runs from the unlocked phase of `release_description` (no
  scheduler lock held), which may be a free close, a locked close or process
  teardown under the BKL. The same wait restrictions apply to `release`.
- **Waits.** A read asks the module first. When a blocking read gets
  `-EAGAIN`, it links the caller's wait on the file's channel
  (`ThreadWaitReason::device_read`, key `0x4d46 << 48 | generation << 16 |
  slot`) and asks again: a wake between the first `-EAGAIN` and the link is
  seen by the second read (spec 4.3 A3), which either parks the caller or
  cancels the wait and returns. A read that finds data costs no wait.
  Close and replacement wake the old channel at descriptor retirement,
  even when a duplicate survives. After linking and again on redispatch
  the read checks the file slot and generation. A changed file gives
  `EBADF`. An unchanged file can park again. The thread stores only the
  identity, so interruption and exit retain no file reference.
  `native_module_file_wake(file)` wakes the channel; it takes the wait hash
  buckets (`wait_hash`, 50) and task locks, so it may be called from any
  context except an interrupt top half, holding no lock ranked at or above
  `wait_hash` (the row-10 word locks, `module_wait` 53, included).
- **The poll audit** (spec 4.10) cannot see a module's commit, so a wait that
  watches a module file is exempt from the exact audit (its channel still
  wakes it; its readiness is re-read on every wake). EPOLLET uses the
  channel's wake stamp for generic module files. The native window service
  wakes the specific connection after releasing its lock. Its wake can
  therefore queue the matching epoll watches under `ofd_table`. Generic
  module wakes retain the existing lock order and scan behavior.

### Signals

A module waits in place inside `ioctl`, `read` or `write` (rows 8 to 11: a
wait queue, a completion, a mutex), and a blocking `read` parks on the file's
channel. Both must end when the calling thread has to take a signal, as
Linux's `wait_event_interruptible` returns `-ERESTARTSYS` and the system call
then restarts or fails with `EINTR`.

**The calling thread of a wait.** A wait inside a module call runs outside
any kernel task (the caller's CPU drives CPU 0's tasks or spins,
`module-services.md`), so the wait has no task to stop. The runtime marks the
CPU for the duration of each `ioctl`, `read` and `write` call of a module
file operation (`ModuleCallScope`, a per-CPU record naming the calling
process and thread; none for `open`, `release`, `mmap`, `fault` and the
mapping calls, whose waits stay uninterruptible). The blocking-context
template asks its platform on every pass of an interruptible wait outside a
task (`TaskPlatform::interrupted`, static dispatch; the kernel's platform
calls the runtime's `module_call_interrupted`): the wait ends with
`interrupted` when the CPU's record names a thread that must leave the call:

- its process has a pending exit or a group transition (a fatal signal,
  `exit_group` or `execve` by a sibling, `kill -9`): every personality;
- a Linux process: a pending signal the thread does not block whose action
  interrupts a wait (a handler, or a terminating default that has not become
  an exit yet), the test the resume of a parked wait makes
  (`private_signal_interrupting`). The lock-free hint
  (`private_signal_maybe_pending`) is read on every pass; the exact test
  takes the signal gate with `try_enter` (a wait never blocks on the gate: its
  holder may be a teardown waiting for the module's own mutex) at most once a
  millisecond, and its answer is kept for the rest of the call.

The native personality has no caught handlers (`native_signal_action`
accepts `SIG_DFL` and `SIG_IGN` only): its fatal signals are pending exits,
its ignored signals are dropped, and stops never interrupt a wait (as Linux
job control). A wait in place holds its CPU (nothing preempts kernel code),
so the signal or exit that ends it comes from another CPU: a sibling thread,
another process, or a fatal decision taken there. On a profile that runs one
CPU nothing generates one while the wait lasts; the parked read below is the
case such a profile has. The condition is evaluated before the interruption on every
pass, so a wake that lands with a signal wins (a completion is consumed, a
mutex is taken), and an interrupted wait consumes nothing: the completion
count, the mutex and the queue's condition stay for the next waiter. A wait
of a kernel task still ends only on a stop request; an uninterruptible wait
ignores signals.

**What a module returns.** An interrupted wait returns `Status::interrupted`;
the module returns `module_restart_syscall` (`-512`, Linux `-ERESTARTSYS`)
from the operation, or `-EINTR` where Linux code does (`mutex_lock_interruptible`).
`ok/core/module_files.hpp` defines the constant and `OK_MODULE_FILE_SIGNALS`.
`-EINTR` reaches the caller as it is; other `-ERESTART*` values are not
interpreted (they read as `EINTR` with the restart rule below never applying).

**Restart.** The runtime turns `-ERESTARTSYS` from `ioctl`, `read`, `write`,
`pread64`, `pwrite64`, `readv` or `writev` (when no byte moved) into Linux's
outcome:

- a pending exit: `EINTR` (the thread exits before it sees it);
- a Linux process whose system call has a captured origin (the restart
  authority of the pipe, futex and terminal families,
  `docs/qualification/NATIVE_RESTART_PUBLICATION.md`): the call parks on the
  file's channel (`device_read`, the file's key) with a retry deadline of one
  millisecond and binds a `ModuleCallBinding` (ticket, descriptor, key) to
  its origin. A notification that completes the exact ticket READY before
  the deadline is installed leaves the same restart decision in force.
  The park's owner check finds the binding, so the wait is
  interruptible and the pending signal probes it at once; the resume
  (`ModuleCallAccess`, in the terminal signal family) then publishes the
  restart (the original frame, its program counter on the system call
  instruction) when the handler has `SA_RESTART`, `EINTR` otherwise, or ends
  the process for a terminating default. If the signal went away meanwhile
  (another thread took it, it became ignored), the deadline completes the
  wait and the call is dispatched again from its start: the transparent
  restart Linux makes when no handler runs;
- otherwise (the native personality, no capture, a binding refused): `EINTR`.

`ioctl` (every request that is not one of the terminal requests job control
restarts), `pread64` and `pwrite64` form the restart family `module_call` of
the origin table (`read`, `readv`, `write` and `writev` keep theirs); the
binding names the descriptor, and the captured frame must be the call on it.

**A parked read.** A blocking read that got `-EAGAIN` links its wait on the
file's channel and, in a Linux process with a captured origin, binds the same
`ModuleCallBinding` (a re-dispatched read rebinds each wait it arms, as a
console read does). If the post-link read returns `module_restart_syscall`
without progress, the caller retires the ticket and resumes running before
arming the restart wait, even if a notification already completed the first
ticket. A caught signal gives `EINTR` or the restart with `SA_RESTART`.
The resume never asks the module for data under the signal gate. A signal
that arrives with the module's wake wins over the data. The module still
holds the data for the next read and the interruption changes no module
state. A native
process's parked read ends only by its wake or its exit.

### Module lifetime

A region and every file take a hold on their module's slot. `unload` asks the
table first (`begin_unload`): it refuses (`busy`) while the module has a live
file, and otherwise marks the slot so that no open starts until `exit`
returned. An `exit` that leaves a region registered makes the module defunct.
A file whose `release` is running counts as live.

## Row 13: user copies

`native_module_copy_from_user(call, destination, source, size)`,
`native_module_copy_to_user(call, destination, source, size)`,
`native_module_get_user(call, source, value, size)` and
`native_module_put_user(call, destination, value, size)` (size 1, 2, 4 or 8,
naturally aligned) copy from and to the calling process's address space with
the kernel's checked copies (`ok/user/uaccess.hpp`): a withheld page
(copy-on-write) is resolved and retried under the process's `mm` gate; an
unmapped or protected byte, a range outside user space or a wrapped range is
`Status::fault`, which the module returns as `-EFAULT`. Nothing is partially
reported: on a fault the destination's contents are unspecified, as with
Linux's `copy_*_user` returning a residue. `native_module_user_range(call,
address, size, write)` is Linux's `access_ok`, but it checks the pages and first
brings in those the caller has not written yet; hold no spin lock.

A copy is a user access, so the module must hold no spin lock across it
(I2 in `locking.md`); its own mutexes are fine. A `ModuleCall` without an
address space (a kernel caller) makes every copy a fault.

## Row 14: anonymous files

- `native_module_anon_file_create(context, operations, private_data, flags,
  name)` creates a file not tied to a device, holding one reference for the
  module. `flags` are the access mode and `O_NONBLOCK`.
- `native_module_file_install(call, file, fd_flags)` creates an open
  description for the file in the caller's descriptor table, at the lowest
  free descriptor, with `O_CLOEXEC` if asked (Linux `get_unused_fd_flags` +
  `fd_install`). The description takes its own reference; the module keeps
  its own and drops it with `_file_put` when it no longer needs it.
- `native_module_file_get(call, fd, expected)` is `fget`: it returns the
  module file a descriptor of the caller names, with a reference, or
  `bad_descriptor` for a closed descriptor or one that is not a module file;
  `expected` (an operations object, or null for any) is Linux's
  `file->f_op == &dma_buf_fops` check and refuses another kind with
  `invalid_argument`.
- `native_module_file_reference` and `_file_put` are `get_file` and `fput`.
  The last put, whoever drops it, calls `release`.

The description is an ordinary one, so `dup`, `SCM_RIGHTS`, `fork`,
`close-on-exec`, `poll`, `epoll` and process exit need nothing new: they move
references to the description, and the description's last release drops the
file's reference. The description has no node; `fstat` answers as for Linux's
anon_inode files: no file type bits, mode 0600, root-owned, size 0 and one
inode (`fs::anonymous_module_file_inode`) shared by every anonymous module
file.

## Row 16: sysfs nodes for a module device

libdrm's `drmGetDevice2` and Mesa's loader find a DRM device from a node
with no udev:

1. `stat("/dev/dri/renderD128")`: major 226, minor 128;
2. `/sys/dev/char/226:128/device/drm` exists (`drmNodeIsDRM`);
3. `readlink("/sys/dev/char/226:128/device/subsystem")`: the bus, `pci`
   or `virtio` (libdrm then follows `device/..` to the PCI parent) or
   `platform`;
4. PCI: `device/uevent` holds `PCI_SLOT_NAME=0000:00:02.0`; `device/vendor`,
   `device/device`, `device/subsystem_vendor`, `device/subsystem_device`,
   `device/revision` hold `0x%04x` / `0x%02x` values;
5. the node names come from `/dev/dri` and `/sys/class/drm`.

`native_module_sysfs_device(context, region, description)` describes the
parent device of a region's nodes: the bus (`pci`, `virtio`, `platform`), the
PCI slot name or platform name, the PCI identity (vendor, device, subsystem
vendor and device, revision, class) and the driver name. The CPU sysfs
provider (`ok::fs::CpuSysFileSystem`, mounted by the distribution at `/sys`)
grows a device part, served from the table while the region lives:

| Path | Kind | Content |
| --- | --- | --- |
| `devices/<bus path>/` | directory | the parent: `pci0000:00/0000:00:02.0` (PCI), `platform/<name>` |
| `devices/<bus path>/{vendor,device,subsystem_vendor,subsystem_device}` | 0444 | `0x1af4\n` |
| `devices/<bus path>/{revision,class}` | 0444 | `0x01\n`, `0x030000\n` |
| `devices/<bus path>/uevent` | 0444 | `DRIVER=`, `PCI_CLASS=`, `PCI_ID=`, `PCI_SUBSYS_ID=`, `PCI_SLOT_NAME=`, `MODALIAS=` lines |
| `devices/<bus path>/subsystem` | symlink | `../../../bus/pci` |
| `devices/<bus path>/drm/<node>/` | directory | one per node of the region (`card0`, `renderD128`) |
| `devices/<bus path>/drm/<node>/dev` | 0444 | `226:128\n` |
| `devices/<bus path>/drm/<node>/uevent` | 0444 | `MAJOR=226`, `MINOR=128`, `DEVNAME=dri/renderD128` |
| `devices/<bus path>/drm/<node>/device` | symlink | `../../../0000:00:02.0` |
| `devices/<bus path>/drm/<node>/subsystem` | symlink | `../../../../../class/drm` |
| `class/drm/<node>` | symlink | `../../devices/<bus path>/drm/<node>` |
| `dev/char/<major>:<minor>` | symlink | `../../devices/<bus path>/drm/<node>` |
| `bus/<bus>/` | directory | the subsystem directory `subsystem` names |

Node directories are named after the device node's last path component.
Values are read from the table at read time; a withdrawn region's nodes
disappear from every listing and lookup.

## Row 15: driver-backed user mappings

DRM maps buffers by mmap of the device (or a dma-buf) at a fake offset:
`DRM_IOCTL_MODE_MAP_DUMB`, xe `mmap_offset`, virtio-gpu `MAP` and dma-buf
`mmap`. Pages are supplied when touched and taken back when a buffer moves
(TTM eviction), in every process that maps it. `OK_MODULE_FILE_MAPPINGS` in
`ok/core/module_files.hpp` says the interface is there.

### The module's side

| Operation | Called | Default |
| --- | --- | --- |
| `mmap(file, call, request, mapping)` | `mmap` of the file: `request` is the offset, the length (whole pages), `OK_PROT_*` and `OK_MAP_*`; the module names the object and the object page the first page shows | `-ENODEV` |
| `fault(file, object, page, fault)` | a process (or a kernel copy) touched object page `page`; the module answers a module page frame and its caching | `-EFAULT` |
| `map_open(file, object)` | a mapping was duplicated (fork, a split by `munmap`) | nothing |
| `map_close(file, object)` | once per removed mapping or copy, after its translations were cleared on every CPU and its outstanding faults finished | nothing |

`native_module_unmap_mapping_range(context, object, first_page, pages)`
(`pages` 0: to the end) is Linux's `unmap_mapping_range`: the translations of
those object pages go from every process, and it returns once no CPU can
reach the old frames through them, so the module may then move or free the
pages. The kernel takes no reference per translation (Linux's PFN maps):
the module keeps a frame it answered until it zapped it or the object's last
`map_close` ran.

### The kernel's side

- **mmap.** Only `MAP_SHARED` (with or without `MAP_FIXED`): a private
  mapping of a module object is `EINVAL` before the module is asked. The
  description must be readable, and writable for `PROT_WRITE`; the Linux
  personality may ask `PROT_EXEC` (not with `PROT_WRITE`). The module's
  `mmap` runs with no table lock held; then the kernel places an area
  (`native_mmap_module`, `src/user/runtime/vm.cpp`): the first fit that no
  record and no other area occupies (`past` sorts the 32 nearest areas in each
  pass, since slots have no order), or the `MAP_FIXED` range after an
  unmap of what was there, under one hold of `mm`. The new area's slot is
  taken before the unmap (`reserve`, `fill`): a few spare slots serve a
  replacement in a full table while a fault keeps the old area's slot.
  The area takes a metadata slot. It stages no native page records and
  installs no translation until a fault. A success of
  the module's `mmap` is always balanced by one `map_close`, even when the
  area cannot be placed. `mmap` of a file runs under the kernel lock, like
  every file-backed mapping (it is rare); faults and zaps do not.
- **The table** (`ok::user::ModuleMappingTable`, `ok/user/module_mappings.hpp`,
  header-inline so the hosted model runs the same code; the kernel's instance
  is the runtime's `module_mappings`). The system admits 4,096 ordinary
  areas, at most 2,048 per non-root effective UID. Each address space
  can hold 1,024 areas across all UIDs and roles. An mmap charges the
  caller, even on an inherited file. A split tail keeps the area's UID.
  Fork copies charge the child's effective UID. Each reservation counts
  immediately and each removed area stays charged through its last pin.
  Two pools remain available when ordinary slots fill. The kernel window
  node's permanently read-only grants have 256 slots for compositor views,
  enough for one full scene. The node marks the first direct mapping of a
  protected service picture with `ModuleMapping::service_picture`. These
  have 34 slots regardless of UID, two per shell and engine. Both reserves apply to mmap and MAP_FIXED.
  Further grants, split tails and fork copies use ordinary slots. Retained
  mappings still occupy their slots across restarts. All three pools
  share eight temporary slots for replacing whole areas in the same account.
  A directory of 69 entries points to pages of 64 records. Any owner
  can use a free record on any page. Each page comes from the native
  kernel object reserve on demand and returns when its last slot loses
  its last pin. A 64-bit mask per page lets owner lookups skip pages
  without that owner's bit. A hash collision or a bit left until the page
  empties only adds a scan. Each candidate still needs an exact owner match.
  A page charged to one UID contributes its count directly. Mixed pages use
  a UID mask to skip unrelated pages and count exact matches on candidates.
  Fork computes the child's allowance once per batch under `module_maps`
  and checks it again after dropping the lock for callbacks.
  A limit or failed growth returns `ENOMEM`. A split gets
  its tail and file reference before clearing any translation. Fork
  failure tears down any copies already made with the unpublished child.
  The slot number addresses the directory and page directly, so growth
  never moves an outstanding fault ticket's record.
  Each record holds the process (its resources never move), the range, the
  file (a reference), the object, the first object page, the access, a
  generation, a pin count and a zap count. The records are also the reverse
  map a zap walks. One lock, `module_maps` (rank 44, class A).
- **Fault.** A user page fault first asks the table (`resolve_module_fault`):
  under the process's `mm` gate and `module_maps` it finds the area and
  takes a ticket (slot, generation, zap count) that pins the area, drops
  both and calls the module's `fault` with no lock held. It checks the frame
  is a module page (`native_module_page_of`; device memory is not accepted
  yet), takes `mm` and `module_maps` again and commits: if the area is the
  one it saw and no zap ran since, the backend installs the translation
  (`hw::insert_device_page`) with the area's access and the attribute the
  profile grants (`hw::device_page_attribute`: PAT on x86_64, MAIR on
  aarch64, WIMGE on ppc, MAT on loongarch64, cached or uncached on MIPS,
  cached elsewhere); otherwise it asks the module again (eight times, then
  the access repeats). For executable pages on rv64 the runtime quiesces
  active harts before taking `module_maps` for commit. Commit still checks
  the ticket for a concurrent zap. A refusal by the module raises `SIGBUS`.
  An access the mapping does not permit raises `SIGSEGV`. A thread resumes
  if another thread installed the page meanwhile. Every attempt releases its
  pin outside `mm`, including on refusal, retry or an already present page.
- **Lifetime.** The area keeps its object and file reference until both
  translation quiescence and the last fault ticket have finished. Removal
  immediately hides the area from lookup and frees its address range.
  `munmap` does not wait for a slow fault. The slot stays reserved until
  the last pin drops, even across a change of generation. Whoever drops
  that pin calls `map_close` once and then puts the file. A split tail or
  fork copy starts with its own mapping pin and inherits no fault tickets.
- **Kernel copies.** A copy that fails on a page of an area (a `read` into a
  mapped buffer) asks the module for the untouched pages of its range
  (`populate_module_pages`, from uaccess's recovery) and retries. A copy that
  races a zap of the same page may still fail with `EFAULT`.
- **Zap.** `native_module_unmap_mapping_range` walks the table under
  `module_maps` alone, never a process's `mm`: for each area showing the
  object pages it moves the zap count and clears the translations
  (`hw::clear_device_pages`, under the backend's page-table lock where
  other CPUs run). The entire scan holds the lock so a split cannot place
  a tail behind the cursor. The scan collects up to eight distinct roots.
  After dropping the lock it runs `quiesce_root` for each, or one
  `quiesce_root(0)` covering every CPU window if there were more.
  No allocation or process-sized array is needed during revocation. A fault
  callback runs without `mm` or `module_maps`. A commit after a zap sees the
  changed count and asks again. `zap_file` does the same for everything one
  file maps, in one traversal. A zap may wait, so
  no spin lock may be held across it.
- **Teardown, fork, exec, mprotect.** `munmap` (and `MAP_FIXED`) trims an
  area, splits it in two (the tail is a new area: `map_open`) or removes it
  (`map_close` after its translations were cleared and quiesced); process
  exit and exec remove every area of the process; `fork` copies every area
  for the child (`map_open`; the child's space has no translation yet).
  `mprotect` gives whole areas the new access and clears their translations.
  A range that cuts an area is `EINVAL`. For whole areas, a `read_only`
  mapping makes both `PROT_WRITE` and `PROT_READ | PROT_WRITE` fail with
  `EACCES` before the general rejection of write-only module mappings
  (`ENOSYS` on Linux). `brk` and `mremap` never grow into an area.
  A range that also holds native pages changes those first. A module
  area split can only be needed for a cut entirely inside that area.
  `MAP_FIXED` of memory over an area removes the area just before the
  page tables change. If that update runs out of memory the range is
  left unmapped.
  Changes to a live space hold the process's `mm`. A fixed module mapping
  that replaces shared file pages drains their deferred releases after
  dropping `mm`. Exit marks the space dead, drops `mm`, drains mapped files
  and then detaches the module areas. Callbacks run in batches of up to
  sixteen (`ModulePendingCalls`). A close deferred to a fault runs outside `mm`.
- **Other mappings.** `mmap`, `munmap`, `mprotect` and `brk` elsewhere in the
  process update its space in place (`update_space`) and leave driver-backed
  translations alone. A space built from records (`create_space`: exec and
  `fork`) holds none, so the first touch of an area faults.
- **Profiles.** Every one of the ten maps a module page frame into user
  space: x86_64, aarch64, rv64 and i386 write their leaf tables; arm32 and
  rv32 write their leaves and keep the page in a cache their user copies
  read; loongarch64, mips, mips64 and ppc refill from the records and then
  the cache. These four refill profiles key cached pages by slot index plus
  one, which survives table growth. They clear the key before slot reuse.
  Generations still validate handles and may coincide across live slots.
  The cache (`DevicePageCache`, `ok/arch/execution_spaces.hpp`,
  8,192 pages or 32 MiB per backend, shared by all spaces, found through hash
  chains) evicts its oldest page when full; the page faults again when touched. No profile refuses `mmap` of a
  module file, so `ENODEV` from `mmap` only means the module has no `mmap`.
  The hosted stub backend (`execution_stub.cpp`) installs nothing.

## Evidence

Hosted models (scope=model):

- `scripts/test_module_files.py --sanitize`: the table alone — region
  ranges, majors, nodes and paths, file references, stale and forged handles,
  unload holds, the sysfs text, and a race build (`OK_HOSTED_LOCK_MODEL`,
  `OK_LOCK_DEBUG`) with four host threads opening, getting, putting and
  closing files of one region while the release count stays exact.
- `tests/host/module_files_runtime_tests.cpp` (same runner): the real
  Linux bootstrap and native runtime with a hosted copy backend, as
  `linux_desktop_tests.cpp` does: a test module object registers 226:0 and
  226:128 nodes; both personalities open them, ioctl with a user pointer (the
  module copies in and out, a bad pointer is `EFAULT`), read (blocking read
  parks and the module's wake completes it), blocking and nonblocking
  `readv` with a leading empty vector, poll and epoll readiness, an
  anonymous file installed by an ioctl, `fget` back through a second ioctl,
  `dup`, `SCM_RIGHTS` to a socket pair, close and process exit releasing
  every file exactly once. It replaces a routed descriptor before dispatch
  and checks that module and display calls keep their original files.
  A successful fork publishes one child with its mappings. Refusal at the
  UID or global limit leaves no child or exit wake. The model also checks
  admission to both window reserves.
- `tests/host/module_mappings_tests.cpp` (same runner, plus a race build):
  row 15's table with a recording page-table backend -- faults in two
  processes, a zap that clears both and quiesces both spaces, a fault racing
  a zap (the commit is stale and the fault asks again), `munmap` trimming
  and splitting an area (`map_open` for the tail), `fork`, `mprotect`, exit
  and exec closing every mapping once, sparse pages shared across owners,
  owner, UID and system exhaustion, compositor and service picture capacity, failed
  growth at a page boundary and balanced file references. Guarded pages
  detect scans of unrelated owners and recounts within a fork batch.
  A split during the first quiescence puts the ninth root's tail into
  an earlier slot and checks that its old translation is gone.
  It also checks the uniprocessor backends' page cache (keys, replacement,
  eviction, clears). The race build has host
  threads faulting in two processes, zapping, and unmapping and remapping.
  It also holds a callback open while a sibling unmaps the last area and
  checks that the close runs once and the stale fault installs nothing.
- `tests/host/native_vm_tests.cpp` (`scripts/test_native_vm.py`): runtime
  protection admission for read-only and ordinary module mappings, and pin
  release after a refused callback or a touch with no access.
- `tests/host/module_file_signal_tests.cpp` (same runner, the runtime built
  with the signal runtime and syscall origins, "Signals"): a Linux process's
  parked `read` and `readv` interrupted by a caught signal (EINTR or
  SA_RESTART through `step()`, then the restarted read gets the data), the
  module's wake racing the signal (EINTR, the bytes stay queued and the next
  read returns them); ioctls waiting in place on a completion (-ERESTARTSYS:
  restart or EINTR, the restarted ioctl takes the completion), an
  interruptible mutex (EINTR either way, the holder keeps it) and a wait
  queue whose signal arrives during the wait; a blocked signal and an
  uninterruptible wait that hold until their condition; a native process's
  pending exit ending its wait (EINTR); the `module_call` restart family on
  all ten profiles. `scripts/test_kernel_tasks.py` models the template side
  (`module-services.md`).

In-guest (scope=hardware), the debug kernel's `module-files` test point loads
`ok-fixture-files` (`tests/kernel/modules/files.cpp`, `files_fixture.hpp`):
the module registers 226 with `dri/card0` and `dri/renderD128`, a dynamic
major it gives back, and a platform sysfs description, and checks 14
refusals. The kernel finds the nodes in a device filesystem (226:0 and
226:128), opens files through the table into a test process's open
descriptions, calls `ioctl` (a scalar request; a copy without an address
space faults), `read` (`-EAGAIN`) and `poll` before and after the module
fills and wakes the file, finds an unload held while the file lives, closes
it through the scheduler (the module's `release` runs once), installs an
anonymous file into the POSIX descriptor table from the module, gets it back
with `fget`, duplicates and closes it (one release, at the last close),
checks that a kernel reference outlives the module's own, follows
`/sys/dev/char/226:128` in a sysfs instance, tears the region down (the nodes
go) and checks that every file, description and frame returned after the
unload. It prints `OK_MODULE_FILES scope=hardware ...`, which
`scripts/qemu_test.py` requires on all ten profiles.

Row 15 on the translation hardware of each profile (scope=hardware): the
native execution probes (`tests/native/<arch>_execution_test.cpp`, `xmake
native-probe`; mips64 through `scripts/test_native_mips.py --arch mips64`)
insert a driver-backed page into a live space, run user code that loads
through it (`device_pages_probe.hpp`), clear it (the same load faults),
insert another frame and see its contents (no stale TLB entry or cache
record), and print `OK_NATIVE_DEVICE_PAGES scope=hardware ...` on all ten
profiles.

The whole path runs in a debug kernel at native runtime start
(`check_module_user_mappings`, `src/user/runtime/module_files.cpp`), wherever
a distribution's boot archive starts the runtime: the files fixture module
maps a two-page buffer; two test processes with real address spaces mmap it,
fault a page in, read it and write the other page through kernel user copies
(the copy asks the module), get a fork copy (`map_open`), lose every
translation when the module moves the buffer (`unmap_mapping_range` from
module code), fault the new contents back, take `mprotect` (a write fault on
the read-only page is `SIGSEGV`), `munmap` and exit (`map_close` once per
mapping), and every frame returns. It prints `OK_MODULE_USER_MAPPINGS
scope=hardware ...`. User code touching a module mapping, from several
threads on several CPUs, is the ObfuscationOS userland gate's
(`scripts/test_module_files.py` there).

Debug SMP boots (`--qemu_smp`, x86_64, aarch64, rv64) race the table across
CPUs after bring-up (`module_files_smp_check`, `src/core/module_files.cpp`):
every online CPU, the secondaries woken by an IPI and running their share from
their kernel loop, opens and puts files of one node, references and puts one
shared anonymous file and creates and puts its own, 400 rounds each. Every
file must be released exactly once, the table must end empty and no CPU may
record a lock order violation; it prints `OK_SMP_MODULE_FILES scope=hardware
cpus=N ... race=pass`, which `scripts/qemu_test.py` requires with more than
one CPU. Both markers report `lock_violations`, the violations recorded during
their own run, which must be 0 (the `smp-locks` test point provokes
violations on purpose earlier in the boot, so the totals are not). Concurrent free system calls on module files from user threads run
only in the hosted race build and in a distribution's userland, not here.

Signals on each profile's task platform (scope=hardware): wherever a debug
kernel starts the native runtime, `check_module_call_signals`
(`src/user/runtime/module_files.cpp`) runs the files fixture's
interruptible completion wait inside a module call record for a test
process: a completion the module's task gives after 20 ms ends it (the wait
drives the task CPU), a pending exit ends it at once with `-ERESTARTSYS` and
consumes nothing, an uninterruptible wait ignores the exit and times out, and
outside a call the platform reports nothing. It prints
`OK_MODULE_CALL_SIGNALS scope=hardware ...`. User processes taking signals
in blocking reads and in-place waits, with and without `SA_RESTART`, in both
personalities, are the ObfuscationOS module files gate's.

## Not yet

- Row 15: device memory (a BAR aperture) as a fault answer; more than 4,096
  ordinary areas, or 8,192 cached driver-backed pages on the record-refill profiles;
  `mremap` of an area; a kernel copy racing a zap of its page may fail with
  `EFAULT`; `mmap` of a module file runs under the kernel lock; the
  write-combining and uncached encodings are not yet checked on hardware
  (the probes map cached pages).
- `fasync`/`SIGIO` on module files.
- Signals: waits inside `open`, `release`, `mmap` and `fault` stay
  uninterruptible (Linux lets a fatal signal end a fault's wait); a module
  read parked by a native process ends only by its wake or its exit;
  `-ERESTARTNOINTR`, `-ERESTARTNOHAND` and `-ERESTART_RESTARTBLOCK` are not
  interpreted; a call on an origin without restart authority (a MIPS branch
  delay slot, a frame the origin table could not capture) gets `EINTR` even
  with `SA_RESTART`.
- More than 128 files, 16 nodes or 8 regions; `video`/`render` groups.
