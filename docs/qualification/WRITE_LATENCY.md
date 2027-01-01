# Writing while a window repaints

## Guest gate

Run the following from ObfuscationOS. Use an x86_64 debug distribution
kernel built against the exported Kernel SDK. Set `SCRATCH` to a fresh
directory under the worktree's `.codex-tmp`. `DESKTOP` is a built
`rootfs-desktop` directory. The gate takes its window compositor and fonts.
`MUSL` and `TC` are the x86_64 musl build and x86_64-elf toolchain directories.

```sh
nice -n 10 python3 -B tools/build_musl_probe.py --arch x86_64 \
  --musl-build "$MUSL" --toolchain "$TC" --kernel-sdk "$SDK" \
  --source tests/musl/write_latency.c --out "$SCRATCH/probe"
nice -n 10 python3 -B scripts/test_write_latency.py \
  --qemu /usr/bin/qemu-system-x86_64 --kernel "$DISTRO/kernel.bin" \
  --desktop "$DESKTOP" --probe "$SCRATCH/probe/bootstrap.elf" \
  --out "$SCRATCH/run"
```

Each guest boots a private copy of a 448 MiB journalled ext4 image. The
probe runs as init. A client repaints a 96 × 64 window through two mapped
buffers, waiting for frame events and buffer releases. An independent
process loops on a 10 ms sleep. Each records gaps on the guest monotonic
clock, including the interval crossing each phase boundary. The program
prints measurements after both monitors have observed the end of the run.
A frame event measures compositor progress. It cannot establish when a
physical monitor displayed a pixel.

After warm-up and three seconds idle the writer issues 320 one-MiB
buffered writes, calls fsync and closes the file. It then creates 256
files of 4 KiB each, syncing every sixteenth file. During a separate
one-second setup period the host uses QMP to limit writes on the root
disk to one per second and 1 MiB/s. The last 64 KiB file isolates the
explicit sync, including both ends of the journal transaction. The
four-entry virtio ring leaves a margin below the driver's five-second
timeout at that rate. The gate requires at least ten seconds of throttled
work and checks the stopped guest's image with `e2fsck -fn`.

The two consecutive superblock writes can occupy two one-second disk
slots. The limit for either monitor during the throttled sync is 1.5 s.
Other phases allow 2.5 s for host stalls during long TCG runs. Each
monitor must also average at least four observations per second per
phase, including boundary samples.

The guest reports raw gaps. With a single vCPU on Linux, the gate
also samples that thread's `schedstat` via the ID from QMP. For the
verdict it subtracts measured time runnable on the host's run queue
inside each reported maximum and each phase. It leaves a margin for
clock alignment and drops the first dispatch, which can include time
queued before the interval. Sleeping device waits still count.
The gate uses the raw limits on SMP and when timing data is missing.
The kernel could schedule a peer on a different vCPU in an SMP guest.

The deterministic check is `queued_superblocks` in
`tests/host/ext4_queued_io.hpp`. It requires an actual pending ticket
for the read and write of each superblock at both ends of the transaction.

## Focused hosted test

From the kernel worktree, use the source list of the durable ext4 test
and select its queued mode. The delayed disk also checks recovery at
every completed write and barrier and fails individual tagged operations.
Use an empty scratch directory for the images.

```sh
export TMPDIR="$SCRATCH" OK_EXT4_MODE=batched
sources=$(PYTHONPATH=scripts python3 -B -c 'import test_ext4_durable as t; print(" ".join(t.SOURCES))')
nice -n 10 g++ -std=c++23 -O2 -Wall -Wextra -Wpedantic -Werror \
  -DOK_ARCH_TARGET_X86_64 -DOK_HOSTED_LOCK_MODEL -DOK_HOST_PATH_METRICS \
  -Iinclude $sources -o "$SCRATCH/ext4-durable-test"
for size in 1024 4096
do
  image="$SCRATCH/queued-$size.img"
  mke2fs -q -t ext4 -b "$size" -I 256 \
    -O none,has_journal,extent,filetype,sparse_super,large_file,metadata_csum,dir_index \
    -E lazy_itable_init=0,lazy_journal_init=0 -m 0 "$image" 8M
  "$SCRATCH/ext4-durable-test" "$image" queued
done
```

## Observations

QEMU 8.2.2 TCG, x86_64 debug, 512 MiB RAM, virtio-gpu at 1280 × 800
and a 640 × 480 ramfb mirror. The runs used one or four online vCPUs
with host affinity 0 or 0–3 respectively. Both builds used the same
probe and compositor. The numbers are the longest frame / wake gaps
in milliseconds, rounded to the nearest millisecond, one run per pair.

| Phase | 1 CPU before | 1 CPU after | 4 CPUs before | 4 CPUs after |
| --- | ---: | ---: | ---: | ---: |
| Idle | 232 / 105 | 199 / 59 | 142 / 94 | 99 / 67 |
| 320 MiB buffered | 936 / 369 | 877 / 846 | 473 / 395 | 688 / 318 |
| Bulk fsync and close | 104 / 37 | 85 / 32 | 138 / 80 | 126 / 111 |
| 256 small files | 154 / 56 | 106 / 50 | 233 / 170 | 280 / 178 |
| Throttle setup | 76 / 71 | 51 / 37 | 122 / 84 | 101 / 78 |
| 64 KiB buffered, throttled | 21 / 11 | 30 / 14 | 124 / 93 | 69 / 33 |
| Throttled fsync and close | 2038 / 2005 | 211 / 155 | 328 / 261 | 251 / 212 |

The throttled sync took 35.69 and 34.95 seconds on one CPU, 28.92 and
28.23 seconds on four. The one-CPU client received 798 frame events
during the updated sync and the sleeper woke 1,843 times, counting
boundary intervals. The original one-CPU run fails the gate. Both
updated runs pass. The bulk wake maximum on one CPU and bulk frame
maximum on four CPUs increased. These runs do not establish a general
improvement in unthrottled latency.

## What blocked the monitors

The profiling runs used the QEMU monitor to sample the root checkpoint,
per-CPU debug lock ranks and instruction pointers resolved against the
distribution ELF. One 60-second window in the buffered phase used a
55 ms polling delay. Sampling resumed during throttle setup at about
40 ms intervals. These are separate reads, so counts describe sampled
states and give no exact lock hold times. The ordinary gate needs
neither symbols nor sampling.

* The writer advances dirty pages, then log, commit and home writes in
  order. The three corresponding flush phases accounted for 513 of 994
  samples on one CPU and 508 of 861 on four CPUs before the change.
  The provider gate was visible in just 13 and 4 of those samples.
  A slow flush delays the writer. With a submitted tag the caller can
  return a ticket, drop its locks and park until a completion or retry.
* The one-CPU throttle run had a different signature. The longest gaps
  began about 14.9 s into the sync, less than 2 ms apart. After ordered
  write-back the journal head and recovery marker writes occupied two
  consecutive disk slots. The provider (rank 19) and block request
  (rank 20) stayed visible with no submitted checkpoint request.
  Interrupt service inside the device wait did not schedule a peer.
  Emptying the log and clearing recovery repeated these waits at the end.
  On four CPUs one CPU could be stuck in that path while others ran.
* A new write can enter with the position, writer and mapped-file gates
  (16–18) outside the provider. The long waits above occurred on
  continuation with ranks 19 and 20. Each superblock transfer now
  participates in the same completion protocol as queued data. The
  mount owns the image between calls and publishes each durability
  transition only after the associated barrier.
* During the throttled sync, ranks 19 and 20 appeared together with
  an active checkpoint but no submitted request in 83 of 766 samples
  on one CPU and 51 of 584 on four CPUs, including setup. After the
  change the counts were zero of 787 and zero of 641 respectively.
  The queued log, commit and home flushes still dominated the buffered
  sample on one CPU (567 of 989 observations). They accounted for
  413 of 971 on four CPUs.

## Additional one-CPU runs

One unprofiled run of the updated kernel failed the raw time limit.
The longest gaps were 2,293 ms for frames and 1,818 ms for wakes during
the throttled sync, with only 139 frames in 35 seconds. There was no
host scheduling trace for that run, so it remains a failure of unknown
cause. The filesystem passed a separate read-only check.

A separate one-CPU run sampled throughout the workload. The host
recorded the QEMU vCPU thread's Linux `schedstat` every 15 ms. Serial
markers aligned the guest and host clocks to within about 8 ms of each
other across the run. During the longest bulk frame interval (645 ms)
the vCPU spent approximately 565 ms runnable on the host waiting for
CPU time. Checkpoint phases changed during the interval. The longest
bulk wake gap (374 ms) was different. The vCPU was mostly asleep. One
sample showed ranks 16–20 with the checkpoint idle, consistent with a
synchronous device wait inside a write. There was no further register
sample until the wait ended, so the specific request remains unknown.
These observations cannot retrospectively attribute the 846 ms wake
gap in the comparison run, which fell outside its sample window.

With host accounting and no register sampling, another run passed
with raw gaps of 281 / 133 ms during the throttled sync. The maximum
bulk gaps were 614 / 571 ms. The vCPU was asleep for most of
both gaps. Host run-queue delay alone cannot explain them.

Running the final gate directly against both distribution images gave
the following raw maxima. The original kernel failed with only 1.2 ms
of measured host run-queue delay inside its longest throttled frame
gap. The updated image passed without a timing adjustment to either
throttled maximum. The disk took 36.70 and 34.92 seconds respectively
to complete the throttled sync.

| One vCPU, milliseconds | Before, frame / wake | After, frame / wake |
| --- | ---: | ---: |
| 320 MiB buffered | 615 / 578 | 344 / 151 |
| Bulk fsync and close | 89 / 73 | 43 / 28 |
| 256 small files | 133 / 92 | 86 / 42 |
| Throttled fsync and close | 2053 / 2030 | 104 / 65 |

## Limits of the result

The compositor still performs full scanout copies under the big kernel
lock. Host scheduling, emulation, driver work and guest scheduling all
contribute to the measured gaps. Sampling did not establish a single
cause for the longest unthrottled frame gap. Some four-CPU samples
landed in fault handlers without the provider gate. They do not
identify the faulting process or show a compositor fault waiting for
storage. The workload warms the window buffers and executable first.
It runs without a session or logging daemon and reports to serial
outside the timed writes. This cannot rule out stalls with cold
file-backed mappings, logging or other applications.

Uncaptured operations can still drain an active checkpoint under
the provider gate. Examples include a path walk or a mapped-file fault
that has to reach the filesystem. Cache pressure, allocation bitmap
reads, orphan work and devices lacking a tagged queue also retain
synchronous calls. Suspending these paths needs a safe point that
preserves mutation state, page lifetimes and lock order. The test
does not cover a failing disk, real hardware or other architectures.
