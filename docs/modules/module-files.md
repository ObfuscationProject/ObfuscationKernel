# Module files: character devices, user copies, anonymous files, sysfs

Stage K2 of the GPU plan (`docs/plans/GPU.md`, branch `docs/graphics-plan`)
gives native modules what the Linux DRM drivers of ObfuscationOS need to
serve user processes: character devices with per-open state (row 12), copies
from and to the calling process (row 13), anonymous file descriptors (row
14), sysfs nodes for libdrm's device discovery (row 16) and, designed here
and built later, driver-backed user mappings (row 15). The kernel interprets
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
| 15 Driver-backed user mappings | designed (below), not built: `mmap` of a module file is `ENODEV` | — |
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
| File (`ModuleFile`) | 128 | One open of a character device, or one anonymous file: the module's operations and private data, the kernel's reference count |

Records are named by slot and generation. A module holds pointers to its
regions and files; the kernel takes the pointer back to its slot and checks
the generation (a stale or forged pointer is refused). The table, regions,
nodes and files are kernel memory, not charged to a module: their number is
bounded by the capacities above.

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
After the ordinary permission check:

1. the table allocates a file for the region and minor and takes a reference
   on the region (`ENXIO` if the region is gone or the node withdrawn,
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
| `mmap` | `ENODEV` until row 15 | through the shared native `mmap`: `ENODEV` |
| `readv`, `writev`, `lseek`, `pread64`, `pwrite64` | not routed to the module (not yet): the device node's provider refuses the I/O | same |
| `dup`, `dup2`, `dup3`, `fcntl(F_DUPFD)`, `SCM_RIGHTS`, `fork`, `close`, `close_range`, exec with `O_CLOEXEC`, exit | the open description's references: the file is released once, when its description's last reference goes | same |

A module file is never a console, terminal, pipe or socket, so no other path
sees it.

### Locking: off the big kernel lock

GPU ioctls sleep for milliseconds, so module files never run under the big
kernel lock on the paths a process uses (`locking.md`):

- **The route.** `ioctl`, `read` and `write` on a module file are free calls
  even when the caller has sibling threads. The route pins the description
  (`pin_descriptor` with a reference when a sibling could close the slot),
  marks the route `module_file` and runs `free_module_call`, which hands the
  pinned description to the handler; no other lookup of the descriptor
  happens. `poll` and `epoll_wait` keep their family's rule (free for a
  caller without siblings).
- **The handlers** take a reference on the file (under `module_files`), drop
  the lock and call the module with no kernel lock held: no BKL, no class A
  lock, no class B gate. The module serializes itself with its own mutexes
  and spin locks (rows 10 and 11). A handler that is reached under the BKL
  anyway (a continuation, the `smp_unlocked=n` arm) works the same way; the
  module must not assume either.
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
  teardown under the BKL. `release` may wait (a DRM release takes mutexes).
- **Waits.** A read asks the module first. When a blocking read gets
  `-EAGAIN`, it links the caller's wait on the file's channel
  (`ThreadWaitReason::device_read`, key `0x4d46 << 48 | generation << 16 |
  slot`) and asks again: a wake between the first `-EAGAIN` and the link is
  seen by the second read (spec 4.3 A3), which either parks the caller or
  cancels the wait and returns. A read that finds data costs no wait.
  `native_module_file_wake(file)` wakes the channel; it takes the wait hash
  buckets (`wait_hash`, 50) and task locks, so it may be called from any
  context except an interrupt top half, holding no lock ranked at or above
  `wait_hash` (the row-10 word locks, `module_wait` 53, included).
- **The poll audit** (spec 4.10) cannot see a module's commit, so a wait that
  watches a module file is exempt from the exact audit (its channel still
  wakes it; its readiness is re-read on every wake). EPOLLET uses the
  channel's wake stamp like every watched source.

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
address, size, write)` is Linux's `access_ok`.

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
file's reference. The description has no node, so `fstat` answers it as any
node-less description (an anon_inode-style `fstat` is not yet provided).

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

## Row 15: driver-backed user mappings (design; not built)

DRM maps buffers by mmap of the device (or a dma-buf) at a fake offset:
`DRM_IOCTL_MODE_MAP_DUMB`, xe `mmap_offset`, virtio-gpu `MAP` and dma-buf
`mmap`. Pages are supplied when touched and taken back when a buffer moves
(TTM eviction), in every process that maps it.

- **mmap.** `ModuleFileOperations::mmap(file, call, request)` gets the
  offset, length, protection and flags, validates them (the fake offset names
  a buffer object) and returns a mapping cookie (the object) and a page
  offset base. The kernel creates a VM area whose backing is the module
  object, not a memfd page index: it holds a file reference, the cookie, the
  base, the protection and `shared`. No page is populated.
- **Fault.** A user fault in such an area, found under the process's `mm`
  gate, takes a file reference, releases `mm` and calls
  `fault(file, cookie, page_index, result)` with no lock held (the module may
  take its reservation lock and wait for a move). The module answers with a
  page frame (module page or device memory: a BAR aperture) and a caching
  attribute (cached, write-combining, uncached). The kernel takes `mm` again,
  checks that the area and the object's zap generation are unchanged (else it
  retries the fault), and installs the translation with the attribute
  (x86_64 PAT index, aarch64 MAIR index, ppc WIMGE, the closest attribute
  elsewhere, as row 3's grant table).
- **Zap.** `native_module_unmap_mapping_range(file or object, offset,
  length)` bumps the object's zap generation under a reverse-map lock
  (records of every area that maps the object: process, area, cookie, base),
  then clears the translations of the range in every process under that
  process's page-table lock (class A, `arch_spaces`), never its `mm` gate, so
  a module holding its own locks cannot deadlock against a fault that holds
  `mm` and waits for the module. TLB shootdowns follow (IPIs after the locks
  are dropped). The next access faults again.
- **Teardown and fork.** `munmap`, exit and exec remove the area and call
  `close(file, cookie)`; fork copies a shared area and calls `open(file,
  cookie)`; private (copy-on-write) mappings of module objects are refused.
- **Accounting.** The pages are the module's (row 2) or device memory; the
  process's memory account charges nothing for them. A per-device limit is
  the module's.
- **Profiles.** The translated user spaces (x86_64, aarch64, rv64, ppc and
  the others' native backends where they translate) insert the frame. A
  profile whose user space cannot map an arbitrary frame refuses `mmap` of a
  module file (`ENODEV`), recorded per profile; nothing is silently emulated
  by copying.

The model test drives a recording page-table backend: faults in two
processes, a zap that clears both, a fault racing a zap (retry), fork, exit
and munmap calling `close` once per area. The in-guest fixture maps a module
page run into a process and checks the bytes from user code.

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
  parks and the module's wake completes it), poll and epoll readiness, an
  anonymous file installed by an ioctl, `fget` back through a second ioctl,
  `dup`, `SCM_RIGHTS` to a socket pair, close and process exit releasing
  every file exactly once.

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

## Not yet

- Row 15 (above).
- A userland gate in ObfuscationOS: a fixture module and native and musl
  probes that open, ioctl (with real user copies), read, poll, pass and close
  module files in a booted guest.
- Positioned I/O, `readv`/`writev`, `fasync`/`SIGIO`, `lseek` and an
  anon_inode `fstat` on module files.
- Signals interrupting a module's in-place wait (`-ERESTARTSYS`): an
  interruptible wait inside `ioctl` ends only on its timeout or condition.
- More than 128 files, 16 nodes or 8 regions; `video`/`render` groups.
