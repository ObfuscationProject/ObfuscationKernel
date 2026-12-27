# Playback

Distribution boot glue may call `ok::audio::attach_module_playback("virtio-snd0")`
under the kernel lock before userland. A driver publishes a `PlaybackDevice*`
as `ModuleDeviceClass::audio`, interface `ok.audio.playback.v1`. Attachment
checks the exact v1 format and keeps one counted reference until power down,
including on device loss. Rejected attachments give their references back.
There is no hot detach, recording, kernel mixer or built-in hardware driver.

## Driver contract

The single output accepts 48,000 frames/s, stereo interleaved left then right,
signed 16-bit little-endian PCM on every profile. Each period holds 960 frames
(3,840 bytes, 20 ms). The six slots hold 120 ms. Start with five periods
(100 ms), refill from three to five. No user address or physical address
crosses the device interface. The driver copies each accepted period into
its own storage and retains it until completion or confirmed quiescence.

The service serializes calls. Submit, position and reap are nonblocking.
Reap polls for progress even without an IRQ and returns at most six records.
IRQ handlers synchronize with the driver independently, harvest bounded
work, recheck after enabling notifications and return without waiting on
control commands or waking files under a driver lock. Control waits must
be bounded and independent of user dispatch and worker tasks.

For a future Virtio driver, negotiate a matching output and use charged
coherent DMA with the device mask. Convert wire fields explicitly, order DMA
reads after observing progress, validate descriptor identity, lengths and
status, and recycle event buffers. Synchronize interrupts before reset and
retain every reachable allocation on uncertain acknowledgement. A failed
control call retires the output even if reset succeeds. Completion means
device consumption. Downstream latency and an audible tail may remain.

## Stream model

A session starts closed. A strictly newer session generation closes admission,
drops the outgoing lease and opens admission only if requested and safe.
Acquisition binds one open file, PID and nonzero lease generation. Repeating
the same acquisition preserves the lease. Configuration admits only the
fixed tuple before doing arithmetic. Prepare commits it to hardware. Submit
accepts a full period or nothing. Start requires at least five. Drain closes
submission and finishes asynchronously at zero with a non-discarding stop.
Drop stops and discards. Either returns to configured. Release gives up the
lease, and shutdown resets the device.

Stream epochs fence late completions and stale writes. A unique serial names
each submission. A duplicate cannot return a second credit. Frame counters
wrap modulo 2^64 under serialization and never determine occupancy. An
exhausted running queue increments missed refills. An explicit device XRUN
increments confirmed underruns. Both discard outstanding data and require
prepare and fresh PCM. No finite prefill guarantees continuity during a
synchronous storage stall.

`scripts/test_audio.py` runs the hosted fake, accounting and random model.
The debug `audio/playback-model` point uses a private fake. Neither exercises
DMA, interrupt delivery or userland.
