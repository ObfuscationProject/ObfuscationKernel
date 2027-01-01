# Waiting on desktop descriptors

These measurements compare `dd9d7029` with the working tree on x86_64
release, module ABI 110. Both use the same OS boot objects, product archive,
musl, okcrt and guest programs. The distribution link used each kernel's
own exported SDK and regenerated the boot archive object with the matching
SDK identity. The OS helper validated both SDKs and verified the images.

QEMU 8.2.2 ran the same virtual hardware for all the desktop and isolated
measurements. Use `-machine pc -cpu max -m 512M -smp 1 -accel tcg,thread=single`,
`-icount shift=0,align=off,sleep=off -net none`, ramfb and virtio sound.
A TCG plugin increments a counter on each executed instruction. Take its
difference at the two marked NOPs. A halted vCPU adds nothing. Other tasks
and interrupts during the wait count. Prepare deadlines and batches outside
the markers. Setup, interest reconciliation, close and application handlers
are excluded, which favors persistent subscriptions.

## Desktop

Guest instructions between the same two markers around one wait in the
instrumented application, before → after. Each complete series has 35
calls. Discard the first four and take the median of the other 31. The
queue keeps outstanding watches and replaces just the ones that answered.
A dash means no complete valid series. An error is never counted as a fast
return. The second boot of each image checks variability.

| Application and slots | Idle poll | Ready poll | Idle queue | Ready queue |
| --- | ---: | ---: | ---: | ---: |
| compositor 16 | 88,003 → 75,312 | 38,321 → 19,414 | — → 54,091 | — → 22,528 |
| sessiond 4 | 62,288 → 60,286 | 46,083 → 53,758 | — → 35,415 | — → 13,483 |
| sessiond 5 | 68,736 → 66,495 | 28,928 → 19,580 | — | — → 13,865 |
| wlgreeter 3 | 63,706 → 61,427 | 21,433 → 12,588 | — → 52,644 | — → 23,263 |
| netd 4 | 59,713 → 57,457 | 21,076 → 11,989 | 59,976 → 50,755 | 22,493 → 21,416 |
| netd 1 | 55,741 → 54,334 | 46,094 → 43,476 | — | 22,809 → 36,560 |
| resolved 1 | 45,214 → 44,120 | 19,060 → 10,808 | 48,863 → 32,297 | 20,609 → 12,436 |
| audiod 1 | 51,856 → 50,746 | — | — → 53,397 | — |

The two boots agree closely on idle costs. For ready poll the second
boot gave 28,935 → 44,027 for sessiond with five fds and 19,067 → 17,917
for resolved. The four-fd sessiond regression repeated at 46,082 → 53,758.
An additional boot with function counters for the same four-slot call
gave 27,162 → 18,031. In that run `run_step` averaged 1,540 → 1,230 and
`expire_batch` 484 → 62. The profiling run did not reproduce the slower
series. Slot count alone does not identify the event or intervening work.

Two idle queue samples stopped when a Unix client closed between the poll
and queue measurements. A separate run with an immediate poll of the
reported fd showed input and hangup on netd's single fd and input, hangup
and error on sessiond's fifth fd. Both matched the queue. The native error
bit matters here. The single-fd netd and five-fd sessiond idle queue
series and an interrupted four-slot greeter series are excluded.
The ready one-fd netd queue regression repeated. This is a separate
socket wait from its main four-slot loop.
The audio server had no ready sample.

The live probe forces a 2 ms quiet timeout and repeats a ready wait before
consuming the event. Other programs can run between the markers. It uses
the supplied `os-a7-evq` instrumented desktop image, `live.c` counter,
`key2` key sequence and client connections described in the OS
`docs/qualification/EVENT_QUEUE.md`. The desktop loops use poll in normal
operation. This slice changes no applications.

## Isolated waits

The native probe covers the resolver and session manager. The static musl
probe covers the other sets and adds epoll. Negative poll slots still count
towards array length. Register each nonnegative fd for level-triggered input
once outside the loop for epoll, with the slot in `data.u64`. Every measured
call checks the count, expected slot and mask. An error in the before column
means `-ENOSYS` for a window or `-EOPNOTSUPP` for a display, audio or child
descriptor. A dash means the probe has no such case.

| Set and state | poll | epoll_wait | EQ_ENTER |
| --- | ---: | ---: | ---: |
| compositor idle | 98,006 → 84,789 | 56,215 → 55,142 | error → 53,362 |
| compositor ready | 40,268 → 21,454 | 21,495 → 13,299 | error → 15,323 |
| compositor delayed | 138,395 → 124,446 | — | — |
| session idle | 71,555 → 64,099 | — | error → 33,249 |
| session ready | 20,430 → 19,118 | — | error → 10,424 |
| session delayed | 107,334 → 104,447 | — | — |
| GUI idle | 51,414 → 50,337 | 52,316 → 51,231 | error → 50,392 |
| GUI ready | 18,446 → 10,243 | 20,413 → 12,215 | error → 14,187 |
| GUI with IME idle | 57,717 → 56,056 | 52,316 → 51,231 | error → 50,392 |
| GUI with IME ready | 20,116 → 11,553 | 20,783 → 12,585 | error → 14,548 |
| GUI with IME delayed | 98,093 → 95,703 | — | — |
| scene ready | 40,260 → 21,447 | 21,112 → 12,916 | error → 15,041 |
| net static idle | 58,987 → 56,763 | 52,316 → 51,231 | 59,535 → 50,392 |
| net idle | 63,167 → 61,042 | 52,320 → 51,235 | 59,535 → 50,392 |
| net ready | 22,064 → 13,050 | 20,609 → 12,411 | 22,477 → 14,354 |
| net delayed | 106,213 → 103,353 | 98,667 → 96,840 | 144,029 → 101,597 |
| resolver listener idle | 43,779 → 37,660 | — | 43,995 → 30,473 |
| resolver listener ready | 2,250 → 2,262 | — | 9,372 → 9,269 |
| resolver idle | 45,084 → 38,965 | — | 44,017 → 30,495 |
| resolver ready | 2,512 → 2,524 | — | 9,641 → 9,538 |
| resolver delayed | 80,458 → 78,910 | — | 111,800 → 82,731 |
| audio idle | 62,393 → 60,200 | 56,634 → 55,561 | error → 53,105 |
| audio ready | 21,460 → 12,596 | 21,608 → 13,412 | error → 15,303 |
| audio delayed | 102,769 → 99,847 | — | — |

The compositor has 16 slots including the display, window and broker.
Scene uses a screen change on the same set. Session has six slots including
a native child fd. GUI waits for CONFIGURE. GUI with IME, the compositor,
session, audio and the connected resolver use a Unix stream for client
input. The audio probe reads status after configuring virtio sound. The
network set has a listener, route, inotify and a loopback UDP socket.
The static case disables the UDP slot.

Delayed rows include a helper woken by pipe before the wait. It sleeps
1 ms, marks its send and writes one byte or sends a 300-byte UDP datagram.
The reader checks the send marker fell inside the wait and drains the
expected bytes afterwards. The safety timeout is 50 ms. These rows include
the sender, scheduler and wake cost. For UDP the queue premium over poll
went from 35.6% to a 1.7% saving. Epoll still costs less. For the delayed
resolver the queue remains 4.8% above poll. The short native ready poll
calls went up by 12 instructions.

All 57 series completed after the change. Eleven queue series failed on
the baseline. On repeat boots all isolated medians moved by at most ten
instructions except ready GUI with IME on the queue, which cost 21,626
on the second boot. The tables use the first boot throughout.

## Function costs

For each instruction, attribute its PC to the preceding or equal text
symbol in the matching distribution ELF (`x86_64-elf-nm -nC`). Exclude
user addresses from kernel bins, combine compiler clones and count inlined
work in the enclosing function. Values here are exclusive means per warm
wait, rounded to whole instructions. They show selected functions and
include other kernel activity between the markers. They do not sum to the
median. Poll and epoll use the compositor set. Queue costs use the network
set so both kernels can return valid results. The `enter_scope` column
groups all service gate ranks. For every complete series the per-PC
totals including user code matched the sum of the 31 marker differences.

| Wait | `run_step` | `expire_batch` | `enter_scope` | `register_current_wait` | `copy_to_user` |
| --- | ---: | ---: | ---: | ---: | ---: |
| poll idle | 3216 → 3035 | 1034 → 816 | 3735 → 3725 | 220 → 194 | 2944 → 0 |
| poll ready | 2637 → 2320 | 443 → 62 | 1341 → 969 | 0 → 0 | 2944 → 0 |
| epoll idle | 2239 → 2106 | 1034 → 816 | 3725 → 3725 | 220 → 194 | 0 → 0 |
| epoll ready | 1660 → 1390 | 443 → 62 | 1341 → 969 | 0 → 0 | 187 → 187 |
| queue idle | 3536 → 2708 | 1474 → 813 | 4178 → 3433 | 241 → 222 | 0 → 0 |
| queue ready | 1468 → 1088 | 443 → 62 | 1192 → 820 | 0 → 0 | 183 → 183 |
| queue delayed | 7551 → 5283 | 2844 → 1091 | 8076 → 6282 | 952 → 422 | 183 → 183 |

The 16-slot poll writes resident results together. Its `write_poll_results`
cost is 171 instructions for both rows. Internally it can hold all 16
entries inline. Idle poll still spends 4,775 instructions in `poll_source`
and 4,756 in `poll_batch`. Poll must read fresh fd numbers and interests.
It does not keep pins or channels beyond the call. For idle poll
`release_wait_links` fell from 741 to 531 and `cancel_poll` from 710 to
646. For idle epoll they fell from 302 to 92 and from 713 to 649.
The idle deadline arm itself went up from 119 to 137 in both cases.

A ready wait can service the active seat before returning, avoiding an
extra scheduler turn. On a quiet park CPU 0 can proceed to idle after
checking for work. The queue processes initial announcements before
arming a wait ticket and checks the level again after linking a reader.
In the delayed UDP case `same_frame` fell from 4,755 to 2,853 instructions
and `display_service` from 2,040 to 1,360. Scheduler `pick` fell from
1,405 to 887 and `release_wait_links` from 522 to 88. `epoll_control`
stayed at 1,105. Unanswered watches stay registered. The caller submits
a new watch for each slot that answered.

## Linux comparison

`tests/linux/bench/run.py --case CASE --mode icount` reports median virtual
ns per operation, five trials on one CPU. The same static musl executable
runs on each side. Only the final eventfd is readable, timeout zero. The
one-fd cases run 32 calls per trial and the 16-fd cases run 16. This test
has no desktop, helper or idle interval.

| Case | Before | After | Linux 6.12.117 cloud amd64 |
| --- | ---: | ---: | ---: |
| poll1 | 1535.91 | 1545.91 | 814.62 |
| poll16 | 4111.81 | 4121.81 | 2347.25 |
| epoll1 | 2039.91 | 2050.91 | 884.62 |
| epoll16 | 2042.81 | 2053.81 | 887.25 |

These already-ready calls regressed by 10 to 11 virtual ns. They take the
immediate return path, which now checks whether CPU 0 owes display service.
They see none of the savings from a parked wait or an active desktop.

## Checks and scope

- The SDK manifests match on ABI 110 and all 423 exported headers.
  `xmake -P . -y -j2 -b kernel-sdk` produced the release image.
  Standalone QEMU reached `OK_KERNEL_BOOT` with `status=ready` and halted
  without an extension. The 40 s watchdog then stopped QEMU. The paired
  images booted with OS services.
- Hosted x86_64 models exercised queue layout and operation ordering,
  poll objects, child descriptors, the Linux desktop ABI, native Unix
  peer close and each new watch kind. The module file test arms a wait
  on modeled CPU 0 and runs a producer on modeled CPU 1. It checks close
  and reuse with a surviving duplicate, an event after park and the
  same level before a new watch. Input used a keyboard event, display
  used revocation and audio used consumption of a playback buffer.
  `scripts/test_wait_park_race.py --arch x86_64` passed on four modeled
  CPUs including completion before park and remote deadline changes.
- The hosted Linux poll adapter test passed for all ten ABI profiles,
  including timeout copyback and retained descriptions. The hosted signal
  test passed 1,460 checks and the temporary signal mask test passed
  785 checks. These used an x86_64 host build with the repository test
  sources and no sanitizers.
- A separate x86_64 QEMU boot used `-smp 2 -accel tcg,thread=multi`.
  In a scratch guest probe the waiter ran on CPU 0 and the producer on
  CPU 1, checked with affinity and CPU queries. A native child exited
  with code 77. A musl thread created a window, released the seat for
  the display and input checks, or revoked the audio session. All five
  matched poll, including a second watch before consuming the event.
  Closing a watched alias gave `-EBADF`. For the native child this close
  was between submission and collection. For the four devices the
  other thread closed the fd while the reader waited.
- In one two-vCPU run `tests/linux/event_queue.c` failed its 29 ms
  minimum after setting a 30 ms timerfd. Two unmodified reruns passed
  all 11 cases including signals, fork and the 24-client echo test.
  The assertion samples its start after the set call returns. A diagnostic
  measured from before and after that call for 30 arms on each kernel.
  The shortest total intervals were 31.030 ms before and 30.984 ms after.
  The set call alone sometimes exceeded 1 ms. The original failure
  remains unexplained.

The measurements cover guest instructions and modeled races. No physical
hardware, other boot profiles, continuous playback, external traffic,
Wayland, or complete session throughput was tested.
