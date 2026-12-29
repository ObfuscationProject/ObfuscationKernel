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
| Driver interfaces (virtual: a runtime module boundary) | `include/ok/display/device.hpp`: `ScanoutDevice` (`ok.display.scanout.v1`), `InputDevice` (`ok.input.device.v2`) |
| seat0 state | `include/ok/display/seat.hpp` (`ok::display::Seat`), instance in `src/driver/display_seat.cpp` |
| Module device attachment | `src/core/display_attach.cpp` (`attach_module_scanout`, `attach_module_input`) |
| Device nodes | `include/ok/fs/display_node.hpp`, `src/fs/devfs.cpp` |
| System calls | `src/user/runtime/display.cpp` (native personality) |
| Rescue console reclaim | `ok_platform_display_reclaim` and `ok_platform_display_settle` in the fw_cfg platforms, `RamFbConsole`, `FwCfgWrite` |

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
| seat0 | `OK_SEAT_IOC_RELEASE` | Ends the lease and starts blanking and deactivating each active scanout. Reports a driver failure even though the lease has ended. A caller without the lease gets `EAGAIN` while an ended lease's last picture can still be on a display, then `EACCES`: a lock screen can ask whether the old picture is gone. |
| displayN | `GET_INFO` | The driver's modes (up to 8) and the active one, the name, buffer counts, `OK_DISPLAY_MODE_SOFTWARE_VBLANK` unless the driver has a hardware vblank. |
| displayN | `SET_MODE` | Lease holder only: switches to a listed mode (`ScanoutDevice::set_mode`), keeps buffers (present clips), queues `MODE_CHANGED` with the index. That event always arrives: it replaces the flip events before it, unread or outstanding, so their `VBLANK` does not come any more. A retiring scanout returns `EAGAIN`. |
| displayN | `CREATE_BUFFER` / `DESTROY_BUFFER` | XRGB8888 dumb buffers up to the mode size and 1920x1080; 16 in the system. Storage is a sealed shared-memory file of the native page pool (which draws from the kernel frame allocator); pitch is width * 4, length whole pages, mmap offset handle * 16 MiB. |
| displayN | `mmap(MAP_SHARED, offset)` | Only the creating process, only within the buffer; the memfd mapping path (aliases keep pages alive after destroy or exit). |
| displayN | `PRESENT` | Requires the lease. A window compositor supplies the current delivered scene serial in `scene` (formerly reserved). Other users supply zero. A stale submission gets `EAGAIN` before pixel copying, or black while covered. The first present returns `EBUSY` during firmware reclaim. Otherwise it clears and flushes the whole scanout before activation. Then the buffer is copied into the driver's framebuffer and flushed; the flip latches on the next vblank sequence, returned in `sequence`. `WAIT_VBLANK` blocks until that sequence starts (deadline sleep); `EVENT` queues a VBLANK event. If the scanout is retiring or an event is requested with all 16 slots full, `EAGAIN` precedes activation, copying and presentation accounting. |
| displayN | `WAIT_VBLANK` | Blocks until the given sequence starts (zero selects the next). Returns `EOVERFLOW` before copying out or sleeping if the timestamp exceeds 64 bits. |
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

Each input slot queues 512 records (8 KiB) and 512 bytes of origin
tags, for a total of 68 KiB across the eight slots. One service pass takes at most 16 batches of 16 records from a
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
Housekeeping runs `display_service` on every CPU 0 pass. Another CPU can
run it when a deadline is due or timer signals need review. The service
drains seat0's input devices while a lease is held, handles the rescue
chord and wakes the channel of every readable node. Device interrupts
and ticks can therefore fill the queues between reads. Lease
changes wake every attached node from the ioctl or service pass. The next
pass also detects retirement and read-side revocation by comparing the
holder and generation with the last sweep. Without a holder and with no
change, the pass updates the readiness clock and skips node wakes, even
while a revocation event remains readable. A mode change wakes from its
ioctl. A woken read re-dispatches. A new lease posts CPU 0. While the
lease is active CPU 0 runs a full pass between entries. When every thread
sleeps, a lease or pending retirement requests a service deadline within
10 ms, including for event-only presents. Clearing the last such request
removes this reason to wake.

While a lease is active the kernel publishes the attached input devices
for IRQ handlers. Construct an `interrupt::InputIrq` with the device and
callback. Bind and remove it with `bind_input_irq` and `unbind_input_irq`
under the kernel lock. Supply an InputArm with the handler's queue lock,
notification enable and harvest functions. After installation the kernel
takes that lock, enables notifications, fences and harvests once more.
Repost all consumed descriptors, including lease-start discards.
Keep it alive through removal. The callback returns
`InputCount{added}` after publishing records for `poll()`.
Only the currently executing callback on this CPU can post through its
own binding. Another handler on that line and a nested drain cannot borrow
it. The driver still answers for the count actually staged. Zero never
posts. On the PC, while the
8042 is lent, the rescue handlers skip their input post. The PS/2 driver
uses `Ps2Irqs(keyboard, mouse, handler)`. `bind_ps2_irqs` resolves ISA
1 and 12 through the rescue routing. Both installation and removal
change the two handler lists under one router lock. A local snapshot of
either line refuses the operation before mutation.
Serialize both handlers and polling at the controller. From either handler
return `InputCount{keys, pointer}` with successful insertions only.
For Virtio count staged records separately from recycled buffers, which
include drops when full. Drivers without an IRQ continue to use periodic service.

The PC loan and return run under the BKL with the module pump excluded.
`lend_rescue_input(true, framing)` writes the boot mouse packet length. The driver
must preserve the controller settings and consume that length. On return
the platform resets modifiers and posts rescue work synchronously.
Each outgoing decoder calls `framing.leave(mouse_index, extended)`.
Before decoding, consume `discard_mouse()` or `discard_key(byte)` on
the corresponding port. This discards exactly the old packet tail,
including an E0 suffix or remaining Pause sequence across short loans,
even for a quiet loan. No reinitialization reads or flushes pending bytes.

A seat post invalidates CPU 0's current turn even if the top half ran
before that turn began. The first remote post sends a device IPI.
CPU 0 checks the mask
before idling. The CPU servicing the seat takes the mask before polling,
so a handler racing the poll leaves work for another pass. Drivers return `InputSample`
records tagged at insertion under the device lock. The oldest readable
record determines interrupt or poll credit even if the mark and harvest
land in different passes. Lease changes count as thread wakes.
The rescue controller mode is independent. Housekeeping samples
the service clock after taking its turn and keeps the readiness time
monotonic. The full passes serve polled controllers and software vblank.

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
even without a holder. A busy compositor mapping revocation also keeps
service due until every affected address space has quiesced. A successor
can use other devices immediately.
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
lock state. A free poll of an epoll set (including nested readers), or a free ioctl
or poll that names a display, input or seat node
bails out to the lock (the route, and `begin_poll` before any side effect);
read and file mmap of these nodes bail out as for any provider without
concurrent I/O; the service pass runs under the lock in housekeeping, and
retirement runs from process teardown under it. Each entry point checks it
(`check_bkl("display.service" | ".ioctl" | ".read" | ".mmap" | ".poll" |
".retire")`, counted as `bkl_asserts`). Revocation by the rescue chord thus
never races a reader on another CPU: every reader of the lease and the queues
holds the same lock. Devices attach only through the module loader
(`acquire_device`, `check_bkl("module.*")`).

Revocation lookup visits only holders still owed an event. The 1,024 slots
keep the full PID and timestamp together and store the four display bits in
a separate byte per slot. A final read or process exit moves the last live
record and its mask into the freed slot under the same kernel lock.

The poll audit reads the last published readiness time (spec 4.10).
A vblank deadline alone never makes a parked poll ready without a wake.
An owed-wake mark covers each wake until `wake_waiters` returns.
When display service is due, housekeeping skips early expiry on every CPU.
Under the kernel lock it samples the clock, drains input, then publishes
vblank readiness and wakes readers at the sample used to expire waits.
This lets a key already at the device wake an overdue poll before another
CPU can resume it with a timeout.
A channel wake can remove a poll deadline before vblank. An owner resuming
at or past timeout advances vblank readiness through its clock sample
under the kernel lock and wakes newly readable displays before evaluating
the descriptors, including nested epoll sets. Polls of epoll descriptors
also enter under the kernel lock because the set can include seat nodes.
Input remains serviced by the device pass.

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
When the window service is installed, ending the seat lease also closes
playback admission and discards the outgoing queue (see [audio](audio.md)).
This includes a rescue takeover even when the mixer has stopped responding.

Software vblank uses `CLOCK_MONOTONIC`. Sequence N starts at
`ceil(N * 10^12 / refresh_mhz)` ns. Rounding each boundary keeps the
60th refresh at 60 Hz exactly one second from the clock origin.
`PRESENT` checks the next deadline before activating or copying to the
scanout and returns `EOVERFLOW` if it cannot represent it. Poll and flip
events use that same deadline. On ramfb and 2D virtio-gpu the sequence
paces presents and timestamps events without a hardware vblank signal.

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
on `activate`. Once all scanouts are idle `ok_platform_display_reclaim` points it
back. `FwCfgWrite` remembers an unfinished transfer and waits for the device
to return its descriptor before reusing it.

DMA barriers order the item and descriptor before notification, notification
before polling, and terminal completion before reuse. For MMIO, arm32 and
rv32 write only the low half of the big-endian DMA register at offset 4.
The 64-bit MMIO boards write the whole register. PC port I/O writes the high
half then the low half.

`settle_rescue_console(false)` inspects the descriptor once.
`settle_rescue_console(true)` waits for a bounded time and repeats a failed
reclaim. Either call can observe a late success. It completes only the
submitted request. A newer reclaim stays pending. A late refusal cannot
revive a forgotten request.

Any active scanout can request platform reclaim at lease end, including
a GPU scanout. A new lease may start while firmware still owns the descriptor.
Under the kernel lock, the seat calls `settle_rescue_console(false)` before
each new scanout activation. A busy descriptor returns EBUSY from present
before calling the device, copying pixels or queuing a flip. The holder
can retry with the same buffer. Already active scanouts skip this check.
A platform without a settle hook always succeeds. The driver remains
responsible for its own activation DMA.

PREPARE refuses an unfinished transfer (EBUSY) but allows a live lease.
After service groups quiesce, COMMIT and final revalidation refuse any
remaining seat lease (EBUSY), including PID 1's. Module capability and
final preflight both check the module's own DMA. Only capability must
refuse a busy platform descriptor. Final preflight must defer that wait
to module stop, where `settle_rescue_console(true)` may run without a lease.
A timeout must fail stop. The kernel also waits for the platform descriptor
after display modules stop. The kernel inspects it again after native
retirement and just before sealing storage. A device that still owns it
prevents a clean seal. A terminal refusal returns the descriptor.
Display modules import the same call. Driver modules take
only devices nobody has claimed (a Virtio device whose status is nonzero
belongs to the kernel rescue console).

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
