# Display, input and seat (seat0)

WT2.6 (`feat/display-input-uapi`). The kernel owns the mechanism: device
interfaces, seat0 (lease, dumb buffers, present, vblank, input queues), the
device nodes and the system-call routing. Display and input *drivers* are
distribution driver modules (ObfuscationOS `drivers/display`,
`drivers/input`, paired worktree `feat/display-input-drivers`); the kernel's
own display and keyboard paths remain only as the text rescue console.

## Pieces

| Piece | Where |
| --- | --- |
| UAPI records, ioctl numbers, versions | `include/ok/uapi/display.h` (version 2), `include/ok/uapi/input.h` (version 1) |
| Driver interfaces (virtual: a runtime module boundary) | `include/ok/display/device.hpp`: `ScanoutDevice` (`ok.display.scanout.v1`), `InputDevice` (`ok.input.device.v1`) |
| seat0 state | `include/ok/display/seat.hpp` (`ok::display::Seat`), instance in `src/driver/display_seat.cpp` |
| Module device attachment | `src/core/display_attach.cpp` (`attach_module_scanout`, `attach_module_input`) |
| Device nodes | `include/ok/fs/display_node.hpp`, `src/fs/devfs.cpp` |
| System calls | `src/user/runtime/display.cpp` (native personality) |
| Rescue console reclaim | `ok_platform_display_reclaim` in the fw_cfg platforms, `RamFbConsole::reclaim` |

## Device attachment

A driver module publishes its object with `native_module_publish_device`
(`ModuleDeviceClass::display` or `::input`, the interface names above). The
distribution's boot glue decides which devices to attach and in which order
and calls `attach_module_scanout(name)` / `attach_module_input(name)`; the
kernel acquires the device (`NativeModuleLoader::acquire_device`) and keeps
the counted reference, so the loader refuses to unload the module while the
device is attached. Attach order numbers the nodes. At most four displays and
eight input devices; there is no detach yet.

## Nodes and calls

`/dev/displayN` (240:N), `/dev/input/eventN` (13:64+N) and `/dev/seat0`
(10:242) are listed and looked up only while seat0 has the device; without
display hardware the device filesystem is unchanged. Display UAPI version 2 (public UAPI 0.18.0) moved `/dev/displayN` off 226,
Linux's DRM major, to `OK_DISPLAY_NODE_MAJOR` (240, from Linux's
local/experimental range): libdrm and other Linux programs recognise DRM
nodes by major 226, which now belongs to the module character devices under
`/dev/dri` (GPU plan decision 6, `module-files.md`). The records and request
numbers did not change. Opening is the ordinary
devfs open; ioctl, read and mmap on these descriptors go to
`src/user/runtime/display.cpp` before the terminal and file paths.
The ioctl argument copies and event reads use `uaccess` so a regrown
[named mapping](memory.md#linux-file-mappings) can supply a buffer on
its first kernel access.

| Node | Call | Behavior |
| --- | --- | --- |
| seat0 | `OK_SEAT_IOC_ACQUIRE` | The lease; `EBUSY` while another live process holds it. A dead holder's lease is reclaimed. Acquiring discards input queued while nobody held it. |
| seat0 | `OK_SEAT_IOC_RELEASE` | Ends the lease and starts blanking and deactivating each active scanout. Reports a driver failure even though the lease has ended. |
| displayN | `GET_INFO` | The driver's modes (up to 8) and the active one, the name, buffer counts, `OK_DISPLAY_MODE_SOFTWARE_VBLANK` unless the driver has a hardware vblank. |
| displayN | `SET_MODE` | Lease holder only: switches to a listed mode (`ScanoutDevice::set_mode`), keeps buffers (present clips), queues `MODE_CHANGED` with the index. That event always arrives: it replaces the flip events before it, unread or outstanding, so their `VBLANK` does not come any more. A retiring scanout returns `EAGAIN`. |
| displayN | `CREATE_BUFFER` / `DESTROY_BUFFER` | XRGB8888 dumb buffers up to the mode size and 1920x1080; 16 in the system. Storage is a sealed shared-memory file of the native page pool (which draws from the kernel frame allocator); pitch is width * 4, length whole pages, mmap offset handle * 16 MiB. |
| displayN | `mmap(MAP_SHARED, offset)` | Only the creating process, only within the buffer; the memfd mapping path (aliases keep pages alive after destroy or exit). |
| displayN | `PRESENT` | Requires the lease. A window compositor supplies the current delivered scene serial in `scene` (formerly reserved). Other users supply zero. A stale submission gets `EAGAIN` before pixel copying, or black while covered. The first present clears and flushes the whole scanout before activation. Then the buffer is copied into the driver's framebuffer and flushed; the flip latches on the next vblank sequence, returned in `sequence`. `WAIT_VBLANK` blocks until that sequence starts (deadline sleep); `EVENT` queues a VBLANK event. If the scanout is retiring or an event is requested with all 16 slots full, `EAGAIN` precedes activation, copying and presentation accounting. |
| displayN | `WAIT_VBLANK` | Blocks until the given (or next) sequence starts. |
| displayN | `read` | Whole `ok_display_event` records whose vblank has started; blocks until one is due (`EAGAIN` with `O_NONBLOCK`). A former holder reads one pending `LEASE_REVOKED` per display even after another acquisition, then `EACCES` while unleased. |
| displayN, eventN | `poll`/`select` | `POLLIN` for a readable event, including an unread revocation on that display. Otherwise `POLLERR` without the lease or device. |
| eventN | `GET_INFO` | Capabilities, queue capacity (512), queued and dropped counts, name. |
| eventN | `GET_AXIS` | The range of one absolute axis (`ok_input_axis_info`: minimum, maximum, resolution), asked of the driver (`InputDevice::axis`). `ENOENT` when the device does not report the axis or answers an empty range; no lease needed. Kernels before UAPI 0.19.0 answer `ENOTTY`. |
| eventN | `read` | Requires the lease. Delivers nothing while the holder is the window service's compositor: the input goes to the windows (`window-service.md`). Returns whole `ok_input_event` records from the bounded queue (oldest dropped and counted), up to the queue's 512 per call; blocks while it is empty (`EAGAIN` with `O_NONBLOCK`). |

Absolute devices (tablets, touch pads that report positions) send
`OK_INPUT_TYPE_ABS` events in their own units. The kernel does not rescale
them: a client asks each `ABS` device for the ranges of X and Y once and scales
to its output. The record is an addition: `ok_input_device_info`, the event
layout and `OK_INPUT_UAPI_VERSION` (1) are unchanged, so programs built
against UAPI 0.18.0 behave as before.

Input queue: each input slot queues 512 records (8 KiB; 64 KiB for the
eight slots). One service pass takes at most 16 batches of 16 records from a
device, so the queue holds two full passes, and a burst of 100 key events
(200 records, each key with its SYN report) reaches a client that reads only
after the pass that took the burst. A read copies through a 64-record stack
chunk, refilling it until the request or the queue is exhausted.

Acquisition empties the seat queues and discards up to 64 polls per device.
A device stays in discard mode across bounded passes and reads until
`InputDevice::poll` returns zero. New records arriving before that empty poll
are discarded too. Discarded records cannot trigger the rescue chord.

On confirmed device loss the driver clears staged reports and its previous
key and button state, calls the protected `InputDevice::report_loss()` in
`poll` and returns zero. An empty poll alone signals no loss. The seat clears
that device's rescue modifiers and discards its unread queue immediately.
Each discarded record, including each SYN, adds one to that device's
`GET_INFO.dropped`. A raw reader that sees the counter change should clear
its held keys and buttons for that device because it may have missed a
release. Loss itself queues no raw event and does not make an empty queue
readable.

For the window service the loss enters the timestamp merge at detection.
Before any later input, the service resets the decoder, releases that
device's share of held codes and cancels the grab if no button remains
down. The device slot stays attached.

Blocking and readiness: a blocking read with nothing to return parks the
thread in `ThreadWaitReason::device_read`, linked on the channel keyed by its
node; a poll or select of a display or input node watches the same channel.
Housekeeping runs `display_service` (CPU 0 on every pass, another CPU when a
deadline is due), which drains seat0's input devices while a lease is held
(so queues fill from device interrupts and ticks, not only on read), handles
the rescue chord and wakes the channel of every readable node. Lease
changes wake every attached node from the ioctl or service pass. The next
pass also detects retirement and read-side revocation by comparing the
holder and generation with the last sweep. Without a holder and with no
change, the pass updates the readiness clock and skips node wakes, even
while a revocation event remains readable. A mode change wakes from its
ioctl. A woken read re-dispatches.

The virtio-input interrupt and the PC's PS/2 lines end the kernel's idle wait.
With an empty run queue CPU 0 still halts while a lease is held. The idle
tick (100 Hz) ends the halt, and the pass after it polls controllers without
a line (xHCI), checks vblank deadlines and retries devices that are retiring.

The window service takes input from compositor `CONNECT` until the connection
ends. Both readiness and the read path consult the current owner. A raw read
that drains records during that interval hands them to the service after
checking the rescue chord. Both paths sample the collection clock under
the kernel lock and select the oldest queue head, with the lower device
number first on ties. A span ends after 16 records, at the ring boundary or when
another device would win, whichever comes first. Each handover queries each contributing device's axes
once and collects wakes once for all accepted spans and losses. A declined
span stays queued for the raw reader. The seat takes the window lock
under the kernel lock. No path takes the kernel lock under the window lock.

Before activation the seat clears the entire framebuffer and flushes it while
the scanout is still detached. A failed flush prevents activation. This clears
ramfb's retained storage and lets virtio-gpu transfer black to the host resource
before attaching it. Drivers must support a full flush before activation.

On release, exit or revocation each active scanout must flush black before
deactivation, since it can keep scanning its memory. Housekeeping retries
the failed step until the driver confirms it. A new owner can use every other
display. On the affected display `EAGAIN` precedes activation, copies, flushes,
presentation accounting and events. The global rescue hook waits until all
scanouts are idle. A failed input deactivation is retried independently,
even without a holder. A successor can use other devices immediately.
The affected input resumes after deactivation, activation and backlog
discard. At exit the runtime logs `OK_SEAT_BLANK_RETRY` for a scanout or
`OK_SEAT_INPUT_RETRY` for an input device and continues. A buffer storage
release error still fails process cleanup.

The seat reports the start of a present and a successful full update to the
window service. The service can substitute black for an outdated picture.
On timeout or compositor disconnect the seat asks for a blanking decision,
clears the current lease's active displays outside the window lock and confirms
the decision only after all flushes succeed. Each successful watchdog
blank counts for that display and cover generation. The next pass retries
outstanding displays even when the holder has closed `/dev/windows`.

Locking (`docs/modules/locking.md`): seat0's state (the lease, dumb buffers,
present and vblank, the input queues, the revocation records) is big kernel
lock state. A free ioctl or poll that names a display, input or seat node
bails out to the lock (the route, and `begin_poll` before any side effect);
read and file mmap of these nodes bail out as for any provider without
concurrent I/O; the service pass runs under the lock in housekeeping, and
retirement runs from process teardown under it. Each entry point checks it
(`check_bkl("display.service" | ".ioctl" | ".read" | ".mmap" | ".poll" |
".retire")`, counted as `bkl_asserts`). Revocation by the rescue chord thus
never races a reader on another CPU: every reader of the lease and the queues
holds the same lock. Devices attach only through the module loader
(`acquire_device`, `check_bkl("module.*")`).

The poll audit is exact for these waits (spec 4.10). Timed readiness uses
the last service pass so a vblank deadline alone never makes a parked poll
ready without a wake. Each wake is covered by an owed-wake mark under the
kernel lock until `wake_waiters` returns.

Rescue chord: Ctrl+Alt+Backspace on any seat input device, seen by the
service pass even when the holder never reads, revokes the lease: scanouts
start retirement, input devices deactivate and the console prints
`OK_SEAT_REVOKE scope=hardware reason=rescue-chord pid=P rescue_input=returned|lent`,
and the former holder's next display read returns `LEASE_REVOKED`. Each
process has at most one pending notification per display. Repeated revocations
of that process coalesce at the latest timestamp. Reading consumes only that
display's notification and wakes its channel before copying to user memory.
An error-only poll can then see `POLLERR` even if that copy faults.
Process retirement drops any notifications that remain.

Software vblank: sequence N of a display starts at N * 10^12 / refresh_mhz ns
of `CLOCK_MONOTONIC`. Neither ramfb nor 2D virtio-gpu has a vblank; the
sequence paces presents and timestamps events, it is not a scanout signal.

A process's buffers are destroyed and its lease ends when it exits (both
teardown paths, after `release_address_space` dropped its mappings under
the mm gate). Buffers belong to a process, not to a descriptor; closing a
descriptor neither releases the lease nor destroys buffers. A forked child
inherits mappings (like any shared mapping) but is not the owner.

## Rescue console

The kernel keeps its text rescue GUI on its own scanout paths (the ramfb
console on fw_cfg boards, VGA text on the PC without ramfb) and its own
keyboard paths (PS/2 on the PC, the first Virtio keyboard and mouse of the
Arm, RISC-V and LoongArch virt boards). A display module that shares the
rescue console's device, ramfb, points the firmware at its own framebuffer
on `activate`. Once all scanouts are idle `ok_platform_display_reclaim`
points it back. Driver modules take only devices nobody has claimed (a Virtio
device whose status is nonzero belongs to the kernel rescue console).

## Evidence

- Model (scope=model): `scripts/test_display_seat.py` (fake devices and
  pages; lease, buffers, present across pages, vblank, input queues and
  drops, retirement, device nodes) and `scripts/test_display_input_uapi.py`
  (LP64/ILP32 layouts). `scripts/test_module_files.py` drives native
  process cleanup with failed flush and deactivation, checks that
  retries leave CPU 0 idle, passes a stale step time to housekeeping and
  parks an error-only poll across a faulting revocation read.
- QEMU guests (scope=hardware, emulated devices): ObfuscationOS
  `scripts/test_display_input.py` runs `seatprobe` through the OS driver
  modules and checks QMP screendumps and QMP key input; per-profile device
  coverage is in ObfuscationOS `docs/DRIVER_MODULES.md`.

## Who may open the nodes

Every seat node is root:root 0600 when it appears. The lease decides which of
the processes with an open seat0 presents and reads input; it is not an access
check, because a program that may open the nodes can take a lease that is
free. Before this rule the nodes were 0666, so any user's program could take
the screen or read the keyboard while no compositor held the lease.

`chown` and `chmod` (path and descriptor forms) set the owner, group and mode
of each node for an effective root and give EPERM to everyone else, the
node's new owner included. The mode keeps nine bits. This is the mechanism
only: the distribution's device policy gives the nodes to the user its
compositor runs as. The record belongs to seat0's node numbers, lasts until
the next boot, and does not touch descriptors that are already open: taking a
node back does not end a lease, the holder's `RELEASE`, its exit or the
rescue chord does.

## Not yet

- Hardware vblank; zero-copy scanout of a dumb buffer (present copies into
  the driver framebuffer).
- A revoke for a user-space seat broker: only the rescue chord ends another
  process's lease. It needs a seat0 request and so a new public UAPI version.
- Device detach and hot plug; more than one seat; a configurable rescue
  chord.

Linux personality access (`desktop-abi.md`): a Linux `ioctl` on a display,
input or seat node takes the native route; `read`, `mmap`/`mmap2` and `poll`
of these nodes share the native paths for both personalities, so a static
musl program (the OS compositor) holds the lease itself.
- The kernel's model drivers in `src/driver` (`VirtioGpuPciDisplayDriver`,
  the PS/2 and USB HID models) still provide the debug suite's `gpu`, `usb`
  and `input` coverage fields; they never drove hardware and are not
  product drivers. The product drivers are ObfuscationOS modules (virtio-gpu,
  ramfb, virtio-input, PS/2 keyboard and mouse, xHCI with USB HID).
