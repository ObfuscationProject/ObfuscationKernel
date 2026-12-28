# Open files and readiness

Steps 3–6 kept the kernel descriptor and epoll ceilings at 64. Module ABI 105
raises both to 1024, the default soft limit of Linux; `RLIMIT_NOFILE` can lower
the first. The hosted override `-DOK_HOSTED_MAX_PROCESS_FDS=64` builds a model
with the old one; it must apply to the test and every linked translation unit.
The 4096 open descriptions of the system are unchanged, with the slots kept for
system accounts, so no user can shut the system's services out by opening files.

## Storage at rest

These are bytes from C++23 layout probes with the target macro and the
x86-64 or i386 data model (`-m32 -march=i386` for the latter). Size a byte
array with `sizeof` for each type and read its object symbol size. The
kernel includes its scheduler, which includes process tables and desktop
objects. The rows overlap. They exclude the linker image, other static
objects, allocator reserves and live frame use.

| Profile and type | Before | After, 64 | Hosted, 1024 |
| --- | ---: | ---: | ---: |
| x86_64 Kernel | 15,327,040 | 14,992,960 | 15,027,456 |
| x86_64 SchedulerState | 2,507,840 | 2,175,488 | 2,209,472 |
| x86_64 FileDescriptorTable | 2,048 | 320 | 792 |
| x86_64 DesktopObjects | 38,280 | 14,088 | 17,928 |
| i386 Kernel | 14,762,752 | 14,509,440 | 14,538,752 |
| i386 SchedulerState | 2,040,256 | 1,788,224 | 1,817,152 |
| i386 FileDescriptorTable | 1,536 | 240 | 656 |
| i386 DesktopObjects | 33,732 | 9,348 | 11,268 |

The bootstrap storage covers eight descriptions, eight slots per process
and 128 global wait links. Additional 4 KiB object frames each hold eight
descriptions, 128 descriptor slots, 32 epoll registrations or 128 links.
(With the wake sequence of the wait table a link takes 40 bytes, so the
bootstrap storage and each further frame now hold 102 links.)
The first descriptor leaf starts at fd 8. At 1024 slots the last leaf is
partly used. Only descriptor leaves remain until process teardown after
their last entry closes. The object quota can refuse allocations before a
logical table limit. The 4096-description pressure fixture supplies enough
object frames to distinguish these cases.

## Hosted checks

The descriptor race model counts table accesses for 10,000 successful pins
of each kind, shared and unshared, excluding unpin. The original path read
10,000 slots and probed the description array 10,000 times at fd 1 and 63.
The new path reads 10,000 slots and probes no description directory. It
loads no leaf pointer at fd 1 and 10,000 at fd 63 or 1023. Lock acquisition
stays at one files lock per pin plus the description lock for shared pins.
These counts measure lookup work. They do not measure latency or contention.

Fork inherits stdio directly into the hidden child. A dense fork used 132
slot lookups and 64 description probes at 64 descriptors, 2108 and 1024 at
1024. The model checks that a leaf holding only a child event alias needs
no child frame. It injects page refusal and reference overflow and checks
that a retry can reuse the frame before any process slot is recycled.

The hosted x86_64 Linux select translation unit at 1024 descriptors with
GCC `-O1 -fstack-usage` reported these individual frames in bytes.

| Function | Bytes |
| --- | ---: |
| begin_select | 480 |
| begin_readiness_wait | 848 |
| arm_poll | 1024 |
| poll_ready | 896 |
| description_channels | 608 |
| cancel_poll by object | 208 |
| desktop_epoll_wait | 80 |

The descriptor races, wait hash, Linux select, poll, desktop, fd and pipe
models cover the high ceiling. Native poll object tests exhaust the object
budget and unwind partial payloads. UNIX rights and shutdown models check
ownership across failure, transfer and release.

## Guest follow-up

Check debug and release builds on all ten profiles, stack use including
nested epoll, i386 instruction selection and atomic helpers on 32-bit targets.
Boot standalone and exercise the early diagnostics before native page
activation. On a 64 MiB guest, check frame use at idle, refusal and recovery
under file pressure, and teardown with parked waits. Exercise concurrent
free calls and wakeups on SMP hardware or in guests supporting secondary
CPUs. Re-export each SDK and verify paired OS consumption at merge.
