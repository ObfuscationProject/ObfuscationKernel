# Graphics in a driver domain

Status: steps 1 and 2 are built. For step 3 the DRM core and the unmodified
`virtio-gpu` run in the runtime's hosted model; the kernel's side is open.
The exchange is `include/liblinux/graphics.h`, minor 5. It follows
[giving a driver domain a PCI function](LIBLINUX_PCI.md).

## Goal

Unmodified Linux graphics drivers serve this system: first `virtio-gpu`,
then `xe`. The native desktop gets its picture through them. Linux programs
find `/dev/dri/renderD128` and later `/dev/dri/card0`, so that Mesa runs
without a change.

## What is compiled

The package holds the driver, Linux's DRM core and helpers, and `dma-buf`,
all from the pinned Linux source. As with `e1000e`, no Linux file enters
one of our repositories. The runtime under them is ours and MIT. A package
is a GPL-2.0 work, distributed as a file of its own. An earlier plan was to
import only MIT files and to write `dma-fence`, `dma-buf` and `sync_file`
again. That is not needed when nothing is imported.

Counted on Linux 6.18.68 for aarch64, with the core, the helpers,
`virtio-gpu` and `dma-buf`: 81 objects use 302 functions and variables from
outside. The runtime has a name for 38 of them. Inline functions and types
in headers come on top. The larger groups that are missing:

| Group | Used for |
| --- | --- |
| Threads: `schedule`, wait queues, `ww_mutex`, workers | Requests that sleep |
| Files: `anon_inode_getfile`, `fd_install`, `fget` | Fences and buffers as descriptors |
| User memory: `copy_from_user`, `strndup_user` | ioctl arguments |
| Buffer memory: `shmem_*`, `vmap`, `sg_*` | Buffer objects |
| Containers: `idr`, `ida`, `xarray`, red-black trees | Handles and address ranges |
| Devices: class, `sysfs`, `component` | Registration, mostly without effect |

## Threads in the runtime

A network driver sleeps only while it is opened or reset. A graphics request
may sleep at any depth: for a fence, for a lock, for room in the queue.
Therefore each request, worker and work queue gets a stack of its own. They
change only at sleeping points, so the rule stays that nothing runs in
parallel. A spinlock may not be held at such a point; the runtime checks it.
The kernel still sees one worker that parks when no stack can run.

## Exchange

The profile adds these services to the PCI one.

| Direction | Message | Meaning |
| --- | --- | --- |
| Kernel to domain | `LL_REQUEST` | A request waits in the shared region. `offset` is its place and `auxiliary` its number |
| Kernel to domain | `LL_CANCEL` | The caller has a signal; `signal_pending` becomes true for it |
| Domain to kernel | `LL_REPLY` | Result of a request |

A request is a record: open, ioctl, read, poll, map, release of a file or of
a mapping, show a part of the picture. Releases have no reply. The calls of
the domain for user copies, readiness, descriptors, page sets and the
picture are listed in the header.

On the kernel's side the nodes are ordinary
[module files](../modules/module-files.md) on major 226. The calling thread
parks until the reply. The kernel holds its address space and accepts a copy
only for a request that is live, only within that process's user range.
The domain never sees a user mapping. A process that ends has its requests
cancelled, and its files are released when the domain has answered. If the
domain ends instead, each request returns `EIO` and each file answers
`ENODEV`, as after an unplugged device.

Drivers follow nested pointers, so the kernel cannot copy an argument as a
whole in advance. The outer record's size is in the ioctl number, and the
kernel sends it along when it fits into the message page. Other copies cost
a call each.

## Buffer memory

The domain's heap is for the driver's records. Buffer objects are page sets:
the kernel allocates them, charges the process whose request asked for them
and returns their bus addresses. A set is mapped into the domain only
when the driver asks (`vmap`). A program's `mmap` gets a reply that names a
set or a range of the function's memory, an offset and a memory type. The
kernel makes the mapping; faults do not enter the domain. A set stays until
the domain has freed it **and** no program maps it. When the domain ends it
stays until the function has been reset, like all of its memory.

## The native desktop

The display of the desktop stays `/dev/displayN`. The runtime contains a DRM
client. It takes the preferred mode, creates two buffers and
offers them to the kernel as a scanout device. Presenting copies as today.
Letting the compositor draw with the graphics processor is a later step. It
needs no other display interface, only a way to present a page set.

One device has one owner. When the domain takes the card, the native
`virtio-gpu` module does not get it. When the domain gives up, the native
module may attach. The rescue console needs neither.

## virtio inside the runtime

`virtio_net` uses rings in the kernel. For graphics the runtime brings its own
virtio transport over the PCI profile. The kernel then needs no code for a
new kind of device, and the same transport serves `virtio_net`. Running
both transports with one driver compares them.

## Order of work

1. Threads, containers and the virtio transport in the runtime. Check:
   `virtio_net` passes its tests over the PCI profile, in the model and in
   the kernel.
2. Two domains at once: a network and a graphics package.
3. The DRM core and `virtio-gpu` against a model; the native desktop's
   picture through the domain.
4. The render node: files, copies, page sets and `mmap`. Check: a test program,
   then Mesa from ObfuscationPorts on QEMU's virgl device.
5. Fences and buffers as descriptors, `card0` for Linux display servers.
6. `xe`. It needs firmware files, a few hundred more functions and a real
   machine: QEMU has no such card.

## Open points

- The size of page sets and the share of memory a process may take.
- Whether polls answer from a state the domain publishes, so that `poll` does
  not wait for the worker.
- The slice limit for long display calculations in `xe`.
