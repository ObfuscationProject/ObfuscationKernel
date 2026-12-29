# Playback

Distribution boot glue may call `ok::audio::attach_module_playback("virtio-snd0")`
under the kernel lock before userland. A driver publishes a `PlaybackDevice*`
as `ModuleDeviceClass::audio`, interface `ok.audio.playback.v1`. Attachment
checks the exact v1 format and keeps one counted reference until power down,
including on device loss. Attachment installs the lifecycle hooks before
returning, so later boot failures still leave shutdown responsible for
the device. Rejected attachments give their references back.
There is no hot detach, recording, kernel mixer or built-in hardware driver.

## Driver contract

Progress and exhaustion refer to device-published completions. No speaker
position, continuity or physical underrun can be inferred from an unpublished
period. A refill can succeed while the last old completion is delayed. DRAIN
can start in that interval and finish when that completion arrives within
its deadline. Bound control and reset waits even with a stopped clock.
Keep the driver watchdog for running TX. The kernel supplies an independent
deadline for DRAIN. It does not schedule periodic checks for other silent
IRQ-driven streams when the platform timer fails.

See `include/ok/audio/device.hpp` for `Position::flags` and
`Outcome::missed_refill`. The latter reports a publication race
inferred by the driver.
Keep `stop(bool discard)` returning Status. On success read the final
position, stable until configure. Configure clears the flags.

- `ok::audio::position_uncertain` (1) on a discarding stop means
  `completed` is a lower bound. Credit only published consumption. Leave
  every unresolved period out of both completed and discarded. For a
  running Virtio stream take the TX snapshot at STOP. If heads remain,
  set this flag. Returns during RELEASE alone prove neither outcome.
  Unstarted prefill can be discarded exactly.
- `ok::audio::position_underrun` (2) and `Outcome::underrun` are reserved
  and ignored. Do not negotiate device XRUN notifications. Recycle event
  buffers without attributing underrun events to a stream. They lack an
  epoch and can arrive after RELEASE. Only published TX exhaustion can
  trigger recovery. A late event cannot fail a drain or its successor.

Use the SMP desktop module interfaces for integration. Register
`native_module_register_shutdown` during initialization, including before
probe can leave live DMA. Keep capability and preflight read-only. Stop
must be idempotent after service reset and cover unattached devices.
Use `interrupt::DeviceIrq<interrupt::DeviceWait::audio>` with
`bind_device_irq(binding, line, trigger)` and `unbind_device_irq(binding)`.
Audio serializes control with its own gate. No block request gate is
needed. Mask the function's interrupt source and verify before removal.
Keep an acknowledgement path pinned if masking and reset both fail.
Return `Status::busy()` from reset for deferred IRQ synchronization.
After loss the service retries only this result, once at committed
shutdown after CPU parking and IRQ retirement. A second failure prevents
a clean shutdown claim, not the storage seal. Even successful retirement leaves the output lost and pinned.
Use `ok/arch/pci_config.hpp` for serialized configuration access.

The single output accepts 48,000 frames/s, stereo interleaved left then right,
signed 16-bit little-endian PCM on every profile. Each period holds 960 frames
(3,840 bytes, 20 ms). The six slots hold 120 ms. Start with five periods
(100 ms), refill from three to five. No user address or physical address
crosses the device interface. The driver copies each accepted period into
its own storage and retains it until completion or confirmed quiescence.

The service serializes calls. Submit, position and reap are nonblocking.
Reap polls for progress even without an IRQ and returns at most six records.
A consumed record names the exact token and one full period. Tag terminal
events with the current epoch and zero frames. Check all queues before
returning. Include pending loss and missed refill in this batch even
when full, giving loss priority. Current-epoch loss retires even an idle
output. Fail reap directly for transport failure if the current epoch is
unknown.
The service accounts unique consumption across the entire batch before
resolving loss or malformed records, then published exhaustion.
IRQ handlers synchronize with the driver independently, harvest bounded
work, recheck after enabling notifications and return without waiting on
control commands or waking files under a driver lock. Control waits must
be bounded and independent of user dispatch and worker tasks.

Running writes and DRAIN reap before committing, under the same gate.
Return all current consumption as of that poll unless reporting a terminal
event. Six unique tokens fit. Stale or duplicate records must never crowd
out current progress. The poll is the drain cutoff. Prior exhaustion
returns EPIPE and requires recovery.

A refill must preserve exhaustion racing the poll and publication. Check
through publication. Return
`Status::broken_pipe()` without accepting data on a missed refill, or
latch a current-epoch `Outcome::missed_refill` for the next reap and repost
if driven. Never clear that indication on submit. Base the decision on
published progress. A pending terminal error takes precedence.

After configure the service samples `position().completed` as a baseline.
Count frames in whole consumed periods modulo 2^64 from that point.
On successful stop leave the final value stable until the next configure.
Include unreaped published consumption through the stop fence. The service
credits only the unreported difference. It discards the remainder only
when the position is exact. An impossible delta retires the device.

For a Virtio driver, negotiate a matching output and use charged
coherent DMA with the device mask. Convert wire fields explicitly, order DMA
reads after observing progress, validate descriptor identity, lengths and
status, and recycle event buffers. Synchronize interrupts before reset and
keep DMA charged and listed for shutdown until acknowledged reset. Never
free or reuse that allocation while reset is uncertain. A failed
control call retires the output even if reset succeeds. Downstream latency
and an audible tail may remain.

## Stream model

A session starts closed. Each session change closes admission,
drops the outgoing lease and opens admission only if requested and safe.
Acquisition binds one open file, PID and nonzero lease generation. Repeating
the same acquisition preserves the lease. Until its first successful
PREPARE a fresh lease reports timestamp zero and latency UINT32_MAX.
The outgoing lease retains its final timing through DROP until release.
Configuration admits only the fixed tuple before doing arithmetic. Prepare commits it to hardware. Submit
accepts a full period or nothing. Start requires at least five. Drain closes
submission and finishes asynchronously at zero with a non-discarding stop.
The drain budget is the queued frame count at the cutoff divided by
48,000 frames/s plus 250 ms for scheduling and completion publication.
It ranges from 270 to 370 ms and never restarts on partial progress.
At expiry a final reap can still complete the drain. Otherwise the service
marks the position uncertain, retires the device and attempts reset.
Affected opens get POLLERR and POLLHUP and GET_STATUS returns ENXIO.

Drop stops synchronously. Both normally return to configured. Release
gives up the lease, and shutdown resets the device.

Stream epochs fence late completions and stale writes. A unique serial names
each submission. A duplicate cannot return a second credit. Frame counters
wrap modulo 2^64 under serialization and never determine occupancy. An
exhausted running queue increments missed refills, stops the stream
in XRUN and requires prepare and fresh PCM. No finite prefill guarantees
continuity during a synchronous storage stall.

`scripts/test_audio.py` runs the hosted fake, accounting and random model.
The debug `audio/playback-model` point uses a private fake. Neither exercises
DMA, interrupt delivery or userland.

## Character device

`start_service()` publishes `/dev/audio0` only for an attached output, as
root:root 0600, misc 10:244. The distribution grants the dedicated system
mixer access using checked chown. Applications talk to that mixer. Mixing,
gain, mute, client grants, session authentication and restart policy belong
in ObfuscationOS. An application UID, POSIX session ID or environment value
does not identify an active desktop.

The C header is `ok/uapi/audio.h`, version 1. Pass a pointer to the indicated
record, setting size and version and zeroing reserved fields. The records
have identical offsets on 32- and 64-bit profiles. All requests return zero
or a negative errno. Disregard output on failure.

| OK_AUDIO_IOC_ request | Record | Effect |
| --- | --- | --- |
| GET_INFO | ok_audio_info | Name, current session, admission and fixed limits |
| SESSION | ok_audio_session | Root on an O_RDONLY control open sends GET_INFO.session + 1. Set active to 0 for lock or logout, 1 for a new unlocked session. |
| ACQUIRE | ok_audio_lease | Writable mixer open for the current active session. Returns the lease generation. Same owner can retry. |
| CONFIGURE | ok_audio_config | Validate the tuple from GET_INFO and the lease |
| PREPARE | ok_audio_lease | Configure the driver for empty prefill or XRUN recovery |
| START | ok_audio_lease | Start the prepared stream |
| GET_STATUS | ok_audio_status | Snapshot counters, occupancy, device timestamp, latency and error. Acknowledge only that snapshot after successful copy. |
| DRAIN | ok_audio_lease | Begin asynchronous drain. Watch for configured or error. |
| DROP | ok_audio_lease | Stop and report any uncertain position |
| RELEASE | ok_audio_lease | Drop and relinquish ownership |

The last word of `ok_audio_status` is `flags`. The layout remains 104
bytes. `OK_AUDIO_POSITION_UNCERTAIN` (1) marks the completed lower bound
after a discarding stop. With zero queued periods the difference between
submitted and the sum of completed and discarded is unresolved. The flag
persists through repeated DROP and configuration. The next successful
PREPARE after uncertainty starts exact with fresh frame totals. Otherwise
frame totals accumulate over the lease. Missed refills span the lease. The
`underruns` field stays zero.

Each session change hangs up all older writable opens. Open afresh after
admission. Automatic revocation advances the generation even when inactive.
Stale and skipped generations fail with EINVAL. Read GET_INFO again and
revalidate the decision before retrying. The last generation is reserved
for closing admission. Exhaustion returns EOVERFLOW and never wraps.
Set inactive **at the beginning of locking**, before waiting
for the compositor or mixer. Unlock alone cannot resume a stream.
Process exit and committed exec retire all opens of the old image,
including control opens and files held by another process. A descriptor
retained across exec reports hangup. Failure before commit preserves the lease.
The node checks the opener's address space, PID and effective UID on calls.
Descriptors duplicated within the process share the lease. Removing the
opener's last descriptor drops the lease and publishes hangup even while a
poll, passed descriptor or in-flight call pins the file. A foreign close
cannot retire the opener's lease. A changed session, lease or stream
during a PCM copy prevents submission to a successor.

Use nonblocking writes of one complete period. The module file dispatcher
also applies this rule to each nonempty writev vector. A full queue or
driver backpressure returns EAGAIN. XRUN returns EPIPE until recovery,
including when detected during the user copy. A period copied across
recovery has a stale epoch and fails with EINVAL.
No capture or mapped buffers are provided.

Poll and epoll inspect the open description. POLLOUT indicates room during
prefill or the refill threshold while running. Once ready, write up to the
target even though readiness clears above three. POLLIN reports pending
state changes, POLLERR signals recovery and POLLHUP signals revoked opens
or device loss. Loss also sets POLLERR. Read status with GET_STATUS.
The runtime registers channels before rechecking. The node publishes a
32-bit mask, pins each file gaining readiness and wakes it outside the gate.
Each new pending status generation requests a wake even while POLLIN stays
set. Changes coalesce until the node takes the wake off the list.
Edge-triggered clients can observe the end of a drain racing a status
copy. Polling the same generation causes no further status wakes.
No user copy, driver lock or 64-bit atomic is needed in poll.
The node charges the kernel heap for one record (at most 64 bytes) per
live open and one temporary period per in-flight write (one 4 KiB page).
Open or write can fail with ENOMEM before publication. Last put frees the
record. Each write frees its scratch space even after a failed copy.
The pinned records link pending wakes, so neither the file capacity nor
the period size determines the kernel stack frame. Without an open there
is no node heap charge. The hosted node test includes lock diagnostics,
copy faults, completion racing registration, last close during a wake and
random file lifetimes.

## Runtime

The window service starts first. Native startup mounts the archive and runs
the distribution filesystem and entropy hooks. The filesystem hook can
preload and attach the driver. Character-node publication follows these hooks,
before init installation and secondary dispatch. An absent device costs no
file-table slot. Registration failure leaves the desktop bootable and the
device pinned with its shutdown callback installed. CPU 0 attempts one
completion batch per outer pass after draining interrupts and before network
and storage work when polled or posted. A busy gate retains a retry and
keeps CPU 0 from entering idle. File wakes use normal scheduler channels.

A drain posts return work and cancels CPU 0's idle window. Until the drain
ends CPU 0 keeps admitting local interrupts and checking the deadline on
each outer pass. Without a post a driven device is reaped only at expiry.
An unavailable, regressing or stuck monotonic counter starts a check of
the board RTC after 32 stalled passes. CPU 0 reads the hardware source
every 32 passes, independent of software wall-clock settings. Its deadline
allows the remaining budget plus up to one RTC tick for coarse samples.
A limit of 1,048,576 passes bounds failure of both clocks. These checks
require continuing CPU 0 execution and access to the playback gate.

The rising running-stream POLLOUT edge gives the last successful writer a
one-turn preference on its own CPU within the scheduler's fair granule.
Each write still submits only one period. There is no worker task or
real-time guarantee.

The window service also closes admission on a change of visible desktop
(including lock and logout), manager close or seat loss. Revocation runs
after the window lock is released and before the operation returns. The
session controller must still close admission at the start of locking and
discard user buffers. Activate only after the switch completes. Both sides
can read the current generation with GET_INFO. A restarted mixer can acquire
a fresh lease in the same active session after owner exit.

Native process teardown retires playback before releasing the address space.
The committed native shutdown stops playback and resets the driver in the
producer stop phase. A device that does not stop
prevents a clean shutdown claim, but the other producers stop and storage
is sealed all the same. Its buffers are never freed.
The runtime part of `scripts/test_module_files.py` drives the actual dispatch,
poll channels, window service, SCM_RIGHTS and process cleanup with a hosted
copy backend and a fake device.

## Completion notification

Use the polling default on profiles without reliable interrupt delivery.
A driver with a bound completion line can call
`interrupt::drive_events(interrupt::EventSource::audio)` at boot. Recheck
the queue after arming notifications. The serialized line bottom half posts
`interrupt::EventSource::audio` after dropping its ring lock. This wakes
CPU 0 even when a secondary CPU drains the line. Reap returns zero for an
empty batch, signals loss on transport failure and must arrange another
post if completions remain or backpressure clears without a completion.
Each actual file wake comes from normal service
context. The hosted IRQ event test checks coalescing and the model IPI.
