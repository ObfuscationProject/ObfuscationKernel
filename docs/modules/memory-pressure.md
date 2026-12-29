# Memory pressure

## Before this change

| Shortage | Existing ownership and outcome |
|---|---|
| Anonymous mmap | `reserve_pages` and `edit_reservations` buy mapping records, native user quota and a physical promise for every page. `FrameAllocator::promise` subtracts outstanding promises even for kernel allocations. First touch exchanges one promise for a zeroed frame. A rejected table change rolls back. MAP_NORESERVE does not waive this. A failed admission returns ENOMEM. |
| File data | A frame shortage drops the frame lock, asks each idle registered cache for **all** clean unpinned pages and retries once. Busy providers return eligible frames at handoff. A dirty or submitted page stays until successful checkpoint. A mapping or I/O pin excludes even a clean page. Dirty ext4 data follows sync, batch limits and periodic commit. The immutable image cache holds only weak handles. |
| RAM files | SharedMemoryFiles stages real native frames against the mount and user limits. The RAM mount limit is half managed RAM. Growth can fail or a write end short. Detach keeps charges through final unpin. There is no disk copy to evict to. |
| Kernel storage | Stack and table runs need aligned contiguous unpromised frames. Process and entry stack allocation can trim empty wait pages. Slab keeps an atomic reserve. The native pool limits user charges at activation, leaving at least 256 pages or 1/16 for the kernel. Other owners can borrow unused capacity. Allocation can still fail through fragmentation. |
| Network | TCP endpoint storage has its own bounds. Growth can accept a smaller buffer, trim idle capacity and retry (tcp_endpoints.hpp). Quota and backing failures still refuse work. Queue or datagram capacity is finite. Reclaim cannot steal queued bytes or live driver buffers. |
| Fork and fault | The embryo needs records, stack and tables. Private promises are duplicated, shared reservations materialized, resident private pages normally shared with writes withheld. Eager fork copies instead. Failure unwinds the embryo. vfork can borrow a frozen space. A later private copy needs fresh backing. mmap and user faults can wait once outside mm for a pending cache handoff. An unfunded user fault goes to SIGSEGV, a kernel copy faults or returns a prefix. No global victim is chosen. |

Sources are `src/memory/memory.cpp`, `src/fs/{page_cache,ext4_fs}.cpp`,
`src/user/runtime/{vm.cpp,demand.inc,entry.cpp,smp.cpp}` and the native pool,
shared file, entry stack and network headers in `include/ok`.

## Design and safety conditions

Use one default-off option, `memory_pressure`. Keep admission fallible.
An oversized request must never be a way to kill a bystander. Count free
frames less promises and also watch the remaining user quota. Start below
a low mark and stop at a higher mark. Keep the allocator's synchronous
part limited to clean cache eviction. Give recently touched entries a
second chance. The main loop owns pressure write-back through the existing
storage checkpoint continuation. Never poll devices, enter another mm,
or wait for backing from an allocation callback. Advance to anonymous
reclaim only at a safe user runtime boundary. Bound each pass and rotate
the scan across processes and pages.

Sample hardware reference bits where the backend supports them. Else
withdraw access and let a real fault restore it. Hold one mm across
selection, translation withdrawal, the backend's window drain and
publication. Recheck private ownership and pins and exclude queued futex
keys after withdrawal. No direct-map read of mutable user data before
the drain. Never compress aliases, files, images, devices or memory locked
by the program. Use fixed scratch and the victim frame itself to open
a packed frame. Keep exact ownership until successful publication.
Represent packed pages separately from physical promises. Faults must
validate and decode before exposure, and keep the old owner if installation
fails. Share immutable compressed records at fork. Retirement releases
one record per mapping. Zero needs no payload. Refuse expansion.

Last resort applies only to real unsatisfied demand. Prefer the largest
share of allocatable memory plus oom_score_adj, exempt -1000, exclude init
and kernel tasks and prefer ordinary processes over protected services.
Use the existing group exit mechanism. Keep a reason with the process
and log the decision. Expose actual measured counters, distinguish free
from unpromised, and avoid inventing pressure data.

Format and behaviour references are the
[LZ4 block specification](https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md),
[proc process parameters](https://docs.kernel.org/filesystems/proc.html)
and [pressure stall information](https://docs.kernel.org/accounting/psi.html).

## What runs in this slice

`xmake f --memory_pressure=y` enables the experimental path, including
the Linux private-anonymous mlock and munlock calls. It defaults to off
on every profile. The records and proc files have the same layout in
both configurations. Without the option, allocations still use the old
clean eviction policy and no scanner can take a page or choose a victim.

### From free frames to a last resort

1. Admission still buys the entire promise at mmap. A fault on a
   promise can spend it even when the unpromised count is zero. A quota,
   alignment or metadata failure can still return ENOMEM. Direct reclaim
   runs outside the frame lock. It can only reclaim clean, unpinned file
   data and retries the allocation once. An idle cache scans its sorted
   index once, clearing recent bits set by hits. If short, a second pass
   can evict those pages. Explicit cache teardown ignores age. Busy
   providers own their pointers until handoff. This remains a linear walk
   of the registered cache indexes, bounded by their resident size.
2. CPU 0 samples the smaller of unpromised frames and remaining user
   charges at runtime housekeeping. Low is one page per 128 managed
   frames, rounded down with a minimum of one. High is twice low.
   The scan starts below low, targets high and rotates by PID. After
   a clean trim it requests an early checkpoint if dirty pages exist.
   The main loop runs the storage ticket in its usual context. The
   scanner gives it up to 100 ms (128 turns if the clock stands still)
   and tries clean pages again. A slow or failed checkpoint never authorizes dirty eviction.
   Neither the allocator nor the scanner issues storage I/O.
3. Each turn tries one mm and examines at most 16 consecutive mapping
   records. A busy gate defers its owner's turn. A second observation
   precedes removal. A productive turn can stop after freeing one frame.
   The cursor wraps at the end of a directory. It does not take a
   snapshot of concurrently edited maps. Each sweep repeats the clean
   and dirty checks. A real unfunded COW or packed fault at zero headroom
   records its address, posts CPU 0 and retries the instruction. CPU 0
   takes one turn after another until the fault is funded or a victim is
   chosen. No mm is held across retries. A fallible kernel copy can still fail.
4. Only an unresolved fault with no headroom can trigger victim selection.
   Allow at least 32 urgent scan turns and finish a sweep first. Recheck
   the outstanding address and the chosen owner. If a gate is busy,
   defer selection. Let the last victim exit before choosing another.
   There is no guarantee of progress when all owners are exempt, when
   the only reclaimable memory is pinned or when a gate stays busy.

### Aging and transfer of ownership

| Profiles | Observation under the mm writer |
|---|---|
| i386, x86_64 | Clear the accessed bit in the present leaf. The 64-bit backend bumps its generation and drains old windows. The one-CPU i386 backend reloads on entry. |
| aarch64 | Clear AF, invalidate the VA across ASIDs and drain users. A software access-flag fault can reinstall the mapping. |
| rv64, rv32 | Clear A and use the backend's generation or next-entry fence. A software A-bit fault can rearm the mapping. |
| arm32, loongarch64, mips, mips64, ppc | Publish no access while keeping the token. An intervening fault restores the old rights. Only a still withdrawn page is cold. |

An unchanged mprotect can leave the sampled hardware bit clear. Its
fault marker survives until rearming or an actual change in protection.
The hosted backend uses the last row. A refaulted page skips an observation.
The scanner considers readable, non-executable private anonymous mappings.
It skips images, device attributes, file aliases, shared and COW frames,
unmaterialized reservations and locked mappings. An mm writer withdraws
the translation through the same backend update as a protection change.
After window quiescence it checks the private futex buckets. A queued
word at the same virtual page in another process can conservatively
exclude this page too. Shared waits already retain their backing.
The pool then requires exactly one live reference, no pins and no flags,
and switches the exact frame to `PageKind::compressed`. This serializes
against pins and new aliases. Failure rearms access or leaves a retryable
withdrawn record. The scanner needs no new frame, run or wait object.

The codec works on 4 KiB pages with a 1024-entry match table. It emits
literal and match lengths, little-endian offsets and a final literal run
following the published block format. A single fixed workspace and 256
bin descriptors are protected at page-cache rank. Blocks have a 16-byte
header with an ID, reference count, size and FNV-1a checksum. Validation
runs in release builds too. A block must shrink including its header.
Choose the fullest fitting bin, opening a new one in the isolated frame
only when needed. Opening a bin saves no frame until another block fits.
Removal compacts that bin without changing IDs. A serial that reaches
its 24-bit limit retires that slot from new allocation. All-zero data
uses ID zero, with no storage or promise.

A fault checks access before decoding. A normal restore fills a fresh
private frame, publishes it, then drops the compressed reference. Without
a spare frame a sole owner can expand into its own bin. Invalid data
restores the compressed bytes. A rejected installation in that case
leaves an inaccessible resident record with its original access saved.
An integrity error never exposes the decoded output.

Fork retains immutable blocks, and each child restore gets private bytes.
A vfork borrower uses the lender's mm. The existing range transactions
preserve IDs across mprotect and moving mremap. DONTNEED replaces packed
data with a new zero promise. Munmap, exec, exit and failed fork cleanup
use the same post-retirement release path. A successful mlock populates
the private range before marking it. Locked pages cannot be discarded,
a locked tail grows resident and fork clears child locks. This is a
subset without mlockall, MAP_LOCKED or a separate RLIMIT_MEMLOCK policy.

### Victim and observations

For each live user owner count its native mapping records, including
promises and packed data. This measures committed virtual pages. A
shared page counts once in each mapping process. Divide by user capacity
in thousandths, cap at 1000 and add `oom_score_adj`. The largest score
loses, with larger PID breaking ties. Exclude PID 1, kernel threads,
departing processes, vfork borrowers and -1000. First consider ordinary
owners. Background processes, system accounts (effective UID below
1000) and those with a privileged negative adjustment floor come next.
The display seat owner comes last, including in an all-system session.
These are the service indicators available here. A distribution service
running under an ordinary UID needs an explicit adjustment to be
distinguishable from applications.

The adjustment accepts -1000 through 1000. Root supplies the privileged
floor, and the same effective UID may increase the value or return to
the floor. Fork copies both and exec keeps them. There is no Linux
capability model. The group exit request uses SIGKILL. The process holds
the reason, page count and signed score through zombie state, readable in
`PID/status` until reap. The kernel emits the decision on the console
immediately. CPU 0 stages one line for the existing kernel log file.
The file mirror is best effort in the unlocked main loop with free
backing. Another kill can replace a pending line.

`MemFree` includes outstanding promises. `MemAvailable` excludes them.
`Cached` and `Dirty` describe registered file data. `Zswap` counts bin
bytes and `Zswapped` counts the original bytes of unique nonzero blocks.
There is no disk swap. In vmstat the page gauges are current. Event
counters are 32-bit boot totals and can wrap. `pgsteal` counts allocator
cache evictions, `pgscan_anon` counts anonymous candidates examined and
`zswpin` counts nonzero block restores. `zero_pages` counts zero references.

`pressure/memory` reports only `some`. It integrates the union of measured
cache handoff waits in monotonic time. Total is in microseconds. The
percentages use the current second and preceding one-second buckets in
10, 60 and 300 second windows. These are partial, bucketed measurements.
They omit instruction retries, device time and uninstrumented stalls.
There is no scheduler-wide measure for `full`, no Linux exponential
smoothing and no trigger interface.
