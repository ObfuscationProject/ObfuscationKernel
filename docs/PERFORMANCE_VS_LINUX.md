# Performance against Linux 6.12

The rankings and code references below describe the baseline. The
[timer and clock changes](qualification/PC_DEADLINES_USER_CLOCK.md) replace
the notification of idle CPUs only, the periodic PC timers, the 200 ms
calibration and the clocks that needed a system call (sections 3 and 11).

**Baseline and follow-up.** The study below describes the original release
snapshot. The caller's one-vCPU x86_64 icount run at `968292c4` measured
30,924 virtual ns per getpid versus 342 on Linux. The
[syscall return follow-up](qualification/SYSCALL_RETURN.md) supersedes the
entry, canary, FP and translation descriptions in §1 for the current tree.
It separates hosted operation counts and projected costs from measurements.

## Common operations on 2026-12-31

The largest weighted gaps on main were a first read from a mapped archive
page and two readiness cycles. Both cycles write and drain an eventfd.
The new paths keep that counter transfer and the immutable page fault
inside a bounded return to the current caller.

### Counting instructions

These are x86_64 release builds with module ABI 110 and liblinux enabled,
paired separately with Debian Linux 6.12.117+deb13-cloud-amd64. Both use
QEMU 8.2.2, PC, max CPU, one TCG thread and vCPU, 512 MiB, no NIC and
`-icount shift=0,align=off,sleep=off`. The same musl init runs as PID 1
from OKAR or a tmpfs initramfs. The archives, static and dynamic children
and interpreter were byte-identical across revisions. Init SHA-256 was
`742710d31874edd2cab7603d55b1fddcf147b0826906b1e4609887c9c86e44e7`.

The [count plugin](../tests/linux/bench/count.c) counts guest instruction
callbacks between marker NOPs. They include user code, kernel work, loop
overhead, faulting instructions and intervening interrupts. Clock reads,
setup, cleanup and the markers are outside the count. This avoids charging
virtual-clock advances during idle periods. These are TCG execution
attempts, with no hardware retirement or latency claim. After a two-second
guest startup delay and one warm-up batch per case, take the median of
five counts divided by the batch size in [bench.c](../tests/linux/bench/bench.c).
Counts are rounded to whole instructions. Ratios and changes use the
unrounded medians. The older tables below use a different counter.

- `fork_wait` includes exit and reap. Each exec row adds exec and startup
  of the same short C program, linked statically or with PT_INTERP
  `/lib/ld-musl-x86_64.so.1`. The parent checks the child's exit status.
- Each fault gets a fresh one-page mapping outside the markers. Anonymous
  means first write. File means a private read of the ELF magic byte in
  warm `/init`. For COW, a child writes a page dirtied before fork while
  its parent retains the original and checks its byte afterward. Only the
  child's store and check are marked. No cold storage I/O is measured.
- `pread4k` reads an already populated RAM file. Open includes close.
  Stat walks `/work/src/include/project/header`. Pipe and UNIX stream
  cycles write then read 1 or 4,096 bytes in one caller. TCP uses a
  connected loopback stream, a 64-byte write, poll and receive.
- Each readiness cycle writes one, checks one ready result and drains
  the counter. Epoll keeps its registration. The native queue submits a
  fresh `EQ_WATCH` ID with `EQ_ENTER` at depth one and checks the ID and
  mask. **† Linux has no /dev/events** (unsupported, errno 95). Its full
  epoll cycle is a functional proxy in both tables. Registration work
  differs. `epoll16` just waits on an already-ready set and serves as a control.
- Futex wakes one with no waiter. Thread creation includes joining the
  empty thread. Signal delivery includes sending SIGUSR1 to self, running
  the handler and returning.

### Before on main at `94845cb9`

The score is `weight × max(OK/Linux − 1, 0)`. It ranks relative gaps.
Weights model a desktop launch and editing
session using the final family counters in the supplied one-CPU debug
desktop run (`high/out-one/serial-boot.log`, 31 load frames and 354 key
events). The counters are coarse and from an earlier kernel. The allocation
below estimates the per-operation mix.

- Split 5,296 poll opportunities equally between the two readiness APIs.
  Split 6,632 VFS calls equally between open and stat. Use the 3,726 file
  I/O, 2,164 futex and 1,365 signal calls as proxies for their respective
  cases. Exclude the two controls.
- Pair 136 pipe, 6,132 UNIX and 1,085 network transfers, splitting pipe
  and UNIX evenly by size. Divide 803 process calls equally across the
  four launch and thread cases. Round weights to the nearest integer.
- Use 446 copied plus 554 reused COW pages. Assign 10% of the remaining
  59,397 faults to warm image reads and the balance to anonymous memory.
  This allocation also approximates unrelated faults. Holding the other
  scores fixed, just 185 file reads, 126 epoll cycles or 94 native cycles
  would each beat fourth-place open. A workload with no native client
  would exclude the queue and promote open.

| Operation | OK | Linux | OK/Linux | Weight | Score |
|---|---:|---:|---:|---:|---:|
| `getpid` | 761 | 360 | 2.11 | 0 | 0 |
| `fork_wait` | 228,705 | 214,296 | 1.07 | 201 | 14 |
| `exec_static` | 334,955 | 422,503 | 0.79 | 201 | 0 |
| `exec_dynamic` | 1,148,717 | 725,470 | 1.58 | 201 | 117 |
| `fault_anon` | 3,879 | 7,756 | 0.50 | 53,457 | 0 |
| `fault_file` | 14,825 | 2,084 | 7.11 | 5,940 | 36,316 |
| `fault_cow` | 4,706 | 12,751 | 0.37 | 1,000 | 0 |
| `pread4k` | 4,032 | 5,398 | 0.75 | 3,726 | 0 |
| `open_close` | 12,487 | 9,324 | 1.34 | 3,316 | 1,125 |
| `stat_deep` | 10,592 | 8,407 | 1.26 | 3,316 | 862 |
| `pipe1` | 3,926 | 2,307 | 1.70 | 34 | 24 |
| `pipe4k` | 6,148 | 10,439 | 0.59 | 34 | 0 |
| `unix1` | 4,074 | 4,925 | 0.83 | 1,533 | 0 |
| `unix4k` | 6,296 | 18,100 | 0.35 | 1,533 | 0 |
| `epoll16` | 2,041 | 887 | 2.30 | 0 | 0 |
| `epoll_cycle` | 27,532 | 2,768 | 9.95 | 2,648 | 23,689 |
| `queue_cycle` | 36,026 | 2,768† | 13.01 | 2,648 | 31,815 |
| `futex_wake_empty` | 819 | 563 | 1.45 | 2,164 | 984 |
| `thread_join` | 155,388 | 91,191 | 1.70 | 201 | 142 |
| `signal_self` | 7,472 | 4,402 | 1.70 | 1,365 | 952 |
| `tcp64` | 11,879 | 19,204 | 0.62 | 543 | 0 |

### After on the same base

| Operation | OK | Linux | OK/Linux | Change in OK |
|---|---:|---:|---:|---:|
| `getpid` | 761 | 360 | 2.11 | +0.00% |
| `fork_wait` | 228,657 | 215,084 | 1.06 | -0.02% |
| `exec_static` | 334,919 | 424,064 | 0.79 | -0.01% |
| `exec_dynamic` | 1,146,864 | 736,802 | 1.56 | -0.16% |
| `fault_anon` | 3,888 | 7,756 | 0.50 | +0.23% |
| `fault_file` | 3,991 | 2,084 | 1.92 | -73.08% |
| `fault_cow` | 4,714 | 12,751 | 0.37 | +0.17% |
| `pread4k` | 4,039 | 5,398 | 0.75 | +0.17% |
| `open_close` | 12,502 | 9,324 | 1.34 | +0.12% |
| `stat_deep` | 10,606 | 8,407 | 1.26 | +0.13% |
| `pipe1` | 3,935 | 2,307 | 1.71 | +0.23% |
| `pipe4k` | 6,155 | 10,439 | 0.59 | +0.11% |
| `unix1` | 4,087 | 4,925 | 0.83 | +0.32% |
| `unix4k` | 6,307 | 18,100 | 0.35 | +0.17% |
| `epoll16` | 2,042 | 887 | 2.30 | +0.05% |
| `epoll_cycle` | 7,203 | 2,768 | 2.60 | -73.84% |
| `queue_cycle` | 15,905 | 2,768† | 5.75 | -55.85% |
| `futex_wake_empty` | 819 | 563 | 1.45 | +0.00% |
| `thread_join` | 155,351 | 91,186 | 1.70 | -0.02% |
| `signal_self` | 7,482 | 4,402 | 1.70 | +0.13% |
| `tcp64` | 11,898 | 19,203 | 0.62 | +0.16% |

File first touch saves 10,834 instructions. The two readiness cycles save
20,329 and 20,121 instructions respectively. The slowest patched batches
(8,449 and 17,139 per operation) still beat the fastest baseline batches
(27,532 and 36,026). All five file samples agreed in each run. Other OK
medians move by at most 0.32%, including small increases on the common
I/O path. Linux dynamic exec spans 690,610 to 755,185 in the second run,
so the small ratio shift there is inconclusive.

Subtracting the paired fork median gives an approximate incremental exec
cost. Static goes from 106,250 to 106,262 on OK and 208,207 to 208,980
on Linux. Dynamic goes from 920,012 to 918,207 on OK and 511,174 to
521,718 on Linux. These differences include startup and exit effects.

### Where the instructions went

The plugin also records counts by kernel PC in `ok.pcs`. Group by the
nearest preceding text symbol from `nm -nC kernel.elf` and divide totals
from batches 1 through 5 by the number of operations. These are approximate
exclusive means, subject to inlining and symbol boundaries.

**File fault.** A pinned attempt rejected every image, so a warm read
repeated fault handling through the outer step. Before, `run_step` alone
accounted for 1,030 instructions, deadline expiry 443 and vacating and
occupying the CPU slot 554. After, these fall out of the marked fault.
Image population itself still costs 648 instructions per operation in
both runs.
The x86_64 path accepts only an exact deferred, reserved R or RX immutable
slice and a non-present user read (error 4) or RX instruction fetch (20).
The sole caller still owns the live image and cannot be borrowing a VM.
The mm gate covers lookup, generation validation, reference and quota
accounting, page-table publication and rollback in the original population
code. Shared, attributed, sampled, aged and provider pages, incompatible
access and failed admission go back through ordinary handling.

**Epoll and native queue.** The same two eventfd calls per cycle ran
through general descriptor routing and capture. Even the TCP classifier
(1,088 instructions), socket-provider lookup (812), UNIX path classifier
(670) and UNIX socket lookup (560) together cost 3,130 per cycle. The
readiness algorithms themselves are unchanged. The queue still pays for
submission, result validation and the ioctl dispatch.

A sole Linux caller without a continuation can identify an eight-byte
eventfd transfer from the pinned descriptor. The full descriptor argument,
type, access and conflicting device fields rule out other routes. Entry
ownership, CPU, stack, deadline, pending work and return budget checks still
apply. After spilling FP, the step tries the kernel lock and checks for a
frozen group. It reacquires a counted pin for the same description in
files then open-description lock order. The wait-class check and resident
range check precede any change. The input copy checks readability again
before the write. The read uses the normal recoverable output copy.
The existing scheduler methods preserve overflow, semaphore, readiness
and wake accounting under the same locks. Trying without parking cannot
miss a wait because a failed transfer has no effect and normal dispatch
rechecks and links under the same lock. A committed operation with pending
work or an output error leaves through capture exactly once. It is charged
as a locked syscall. No entry limit or lock rank changes.

The program gate also exposed a failure on the unmodified base at
`tests/linux/programs.c:333`. Scalar shared-file writes now apply the
existing seal check before nonempty write and pwrite, including append.
This adds one locked admission check for those transfers. FUTURE_WRITE
rejects a new transfer while an existing writable mapping remains valid.
Zero-length writes leave the offset unchanged.

### Reproduction

Use a new directory below TMPDIR per run. Supply the OS checkout,
toolchain bin directory and pinned Linux image in `OK_BENCH_OS`,
`OK_BENCH_TOOLS` and `OK_BENCH_LINUX`. Use the same harness with each
exported release SDK. The two musl prefixes supply the static init
and the matching static and shared child libraries respectively.

```sh
nice -n 10 cc -O2 -Wall -Wextra -Werror -fPIC -shared \
    tests/linux/bench/count.c -o "$TMPDIR/count.so"
nice -n 10 python3 -B tests/linux/bench/run.py --case common --mode icount \
    --qemu /usr/bin/qemu-system-x86_64 --plugin "$TMPDIR/count.so" \
    --sdk "$SDK" --musl "$M" --shared-musl "$SHARED" \
    --output "$TMPDIR/$RUN" --timeout 600
```

The runner records both guest commands and all six batch counts. Each
profile row contains the one-based case index, zero-based batch, hexadecimal
PC and hit count. Only the kernel text range is profiled. Totals include
both privilege levels. The plugin needs QEMU's v1 instruction callback ABI.

## Follow-up measurements on 2026-12-29

Kernel `f977283b` (module ABI 107), x86_64 release, one CPU, QEMU icount,
rounded median virtual nanoseconds per operation, beside Linux 6.12 in the
same run. The first column is `968292c4` where it was measured. These are
instruction counts, not times on hardware. Rows whose Linux samples were
spread too far to compare are left out.

| Operation | `968292c4` | `f977283b` | Linux |
|---|---:|---:|---:|
| `getpid` | 30,924 | 1,271 | 342 |
| `poll1` | - | 2,120 | 797 |
| `epoll16` | - | 2,711 | 867 |
| `open_close` | - | 12,615 | 9,302 |
| `stat` | - | 8,648 | 7,323 |
| `stat_missing` | - | 7,135 | 8,105 |
| `create_unlink` | - | 90,429 | 27,233 |
| `pread4k` | - | 10,891 | 5,379 |
| `pwrite4k` | - | 11,736 | 5,743 |
| `pwrite_fsync` | - | 17,891 | 6,115 |
| `map_unmap1` | 96,730 | 19,570 | 9,957 |
| `map_unmap16` | - | 25,136 | 10,833 |
| `map_touch16` | - | 77,789 | 179,430 |
| `protect16` | - | 28,207 | 12,919 |
| `malloc64` | - | 2,089 | 1,924 |
| `file_map_touch` | - | 30,348 | 14,541 |
| `fork_dirty16` | - | 590,551 | 421,128 |

Creating and unlinking a file, small calls and synchronous writes are the
largest remaining gaps.

## VM and program-start update

The original ranking and source references below describe the integration
baseline. The current VM paths are described in [Native VM](qualification/NATIVE_VM.md),
[COW fork](qualification/NATIVE_COW_FORK.md) and [process resources](modules/process-resources.md).
Use the table here in place of the original VM estimates in sections 4–5.

**M before, E after.** The baseline is the supplied 2026-12-29 run of
`968292c4`, x86_64 release, one CPU, QEMU icount, rounded median virtual
nanoseconds per operation (roughly guest instructions). The projections
assume a warm process, COW fork and unchanged syscall entry. They are
historical projections. The [fault and lifetime follow-up](qualification/astra-faultcost.md)
gives the subsequent work counts and the caller's newer fork/exec comparison.
The changes in that follow-up still need a paired guest run.

| Operation | Before | Expected after |
|---|---:|---:|
| `map_unmap1` | 96,730 | 73–87k |
| `map_unmap16` | 154,511 | 77–99k |
| `map_touch16` | 154,627 | 175–225k |
| `protect16` | 154,310 | 78–102k |
| `thread_join` | 1,073,575 | 500–740k |
| `fork_wait` | 1,165,670 | 580–840k |
| `fork_dirty16` | 1,830,731 | 1.22–1.55M |
| `fork_exec_wait` | 2,114,371 | 1.30–1.95M |

**E.** Two trips at the baseline getpid cost already account for about
62k in the map/unmap and protect pairs. Untouched mappings avoid the
roughly 58k increase from one to sixteen eager pages. The remaining work
includes area edits and moving an ordered suffix when the record count
changes. The projection assumed two first-touch traps for sixteen pages. With
headroom a sequential touch can now cover all sixteen in one trap.
Compare it separately after entry changes. The wider lifecycle ranges assume a scrubbed kernel stack
is reused, a small fraction of the thread stack is touched, and ordinary
fork still builds an independent set of tables. Sixteen individual child
writes still incur COW traps. Exec depends heavily on how many code pages
are touched and whether a live immutable archive mapping can supply them.

**Hosted model counts.** `native_vm_tests` checks a 16-page cold pair
with zero pool allocations in existing capacity, one 16-page first
touch with headroom, a single page under pressure and one update per
16-page protection change. In
`native_exec_eviction_tests` the 18-record parent needs two private
retain batches and one parent protect. The old 36 individual frame
ownership checks disappear. Borrowed vfork constructs no child directory
or root. The small exec fixture zeros 4 KiB of initial stack. Two executions and a private file mapping share one cold text
fill while the next code page stays absent. On a warm kernel stack,
release still scrubs the complete run. Reserve skips the old 72 KiB clear
and rewrites both guards. Hosted tests exercise counts and failure paths.
Guest runs must check trap delivery, cache maintenance, cross-CPU invalidation
and actual costs.

## Summary and order of work

**Estimated.** Start with the cost paid even by an empty system call. On this branch, one successful trip through user mode reads **16 KiB of stack canaries under a shared lock**, even if the same thread runs again. Next investigate work that grows with the size of a process or holds up unrelated CPUs. For a large build, synchronous storage could move to first place. For a saturated server, socket serialization could do the same. These were hypotheses for the release build; the measurements below support the first.

**Estimated.** Each row ranks likely effect across the four workloads. Size means engineering scope. The plan references indicate where the work fits, including successors to completed slices in [PLAN](PLAN.md), without implying the fixes are scheduled. The numbered sections below give the code evidence.

| Rank | Where it should hurt most and why | Candidate change, size and risk | Plan fit |
|---|---|---|---|
| 1 | All four, especially short syscalls, small reads, event loops and builds. Full stack scans serialize every CPU, then the backend switches translation and FP state (§1). | **Large, high**. First measure lock wait and lanes checked. Partition ownership by lease, preserve generation checks, introduce hardware guard pages where supported and retain full corruption detection on the fallback. Then keep a validated fast return within a context. Risks include missed corruption and stale CPU state. | [Entry loop](qualification/ASTRA_LOOP_COST.md), [SMP](modules/smp.md), WT1.4 |
| 2 | Program launch, compiler subprocesses, large heaps and desktop clients. Eager ELF and mapping population, copying mapping records even on small edits, per-page fork work and expensive thread stacks (§§4–5). | **Large, high**. Range-based updates and demand-zero first, then share immutable executable pages with the file cache. Preserve fault attribution, COW, quota admission, W^X and retirement ordering. | WT1.1, shared-loader support, WT3.1 |
| 3 | Parallel builds, threaded servers and GUI services. BKL fallback for sibling I/O, global signal, network, file and allocation gates, CPU 0 services (§§2–4). | **Large, high**. Move one continuation family at a time onto pinned objects, partition gates by owner. Race close, exit, cancellation, hotplug and late completion. | [WP7](qualification/SMP_SCALING_WP7B.md), [RCU](modules/rcu.md), WT2.1 |
| 4 | Compiling and installing many small files or persisting a database. Provider serialization, repeated name and bitmap work, journal barriers and little outstanding disk I/O (§§6–7). | **Large, high**. Cache versioned lookups and allocation hints, then pipeline writeback and requests within durability boundaries. Risks include stale negative entries and reordered recovery. | WT2.4, [ext4 completion](modules/ext4-completion.md), OS storage driver |
| 5 | Web server with many idle connections or sustained large sends. Readiness scans, per-packet software work and bounded transport/driver queues (§§8–9). | **Large, high**. Maintain a ready list, then shard endpoints and negotiate batched offloads. Preserve edge events, retransmissions, checksums and fairness. | [Desktop ABI](modules/desktop-abi.md), WT2.3 and OS virtio |
| 6 | Desktop input, short sleeps, ping-pong and busy worker wakeups. Busy destinations often wait for a trap, PC idle retains a periodic tick and clocks trap (§3). | **Medium, high** for targeted preemption and one-shot PC idle. **Medium, medium** for a versioned user clock page with syscall fallback. Check lost wakes, migration and time monotonicity. | WT1.2, WP4, [interrupts](modules/interrupts.md) |
| 7 | Large or frequently updated windows. Software composition plus scanout traffic, even when little changes (§10). | **Medium, medium**. Carry measured damage through buffer age and presentation, validate alternating buffers against full redraws. Hardware planes would be a larger OS/driver project. | WT2.6, [display](modules/display-input.md) |
| 8 | Cold boot and low-memory parallel work. Firmware/loader and clock waits, per-frame metadata, per-owner backing and allocator serialization (§11). | **Small, low** to time boot stages and record high-water marks. **Large, high** to add per-CPU reserves and reclaim while keeping charges exact. | WT1.1, WT1.2, WT2.1 |

**Read convention.** **R** means read in this checkout or the specified OS checkout, including direct arithmetic on layout and loop bounds. **M** means measured, with the environment stated. **E** means estimated, inferred, proposed or unknown. **E Linux** is the documented Linux 6.12 design plus general knowledge, without a Linux source audit. Links identify the public references. Man pages describe interfaces across versions. No Linux code was imported. A label applies to the paragraph, list or table it introduces unless a cell supplies another. Source locations refer to this integration snapshot. Paths start at the repository root, `U/` expands to `src/user/runtime/`, `A/` to `src/arch/`, `I/` to `include/ok/` and `OS/` to the read-only sibling `../os-batch/`. Costs count logical bytes or visits, not cache misses or cycles. P is mapped pages, K changed pages, V areas, T threads in one process, Rq runnable threads on one CPU, C online CPUs, F open files, N registered interests or sockets as specified.

## Baseline measurements on 2026-12-29

Release x86_64 kernel of commit 968292c4 against Debian's 6.12.117, one CPU, QEMU
with `-icount`, medians in virtual nanoseconds per operation. While the CPU is busy
these are about the guest instructions, not the time a real machine needs. The Linux
`yield` median came from an unsteady run and `sleep_100us` includes the sleep itself.

| Case | ObfuscationKernel | Linux 6.12 | Ratio |
| --- | ---: | ---: | ---: |
| `getpid` | 30,924 | 342 | 90.5 |
| `getpid_pair` | 39,502 | 430 | 91.8 |
| `gettid` | 31,179 | 347 | 89.9 |
| `clock` | 33,903 | 92 | 369.8 |
| `clock_sys` | 33,907 | 466 | 72.8 |
| `yield` | 40,377 | 1,376,017 | 0.03 |
| `sleep_100us` | 9,989,581 | 173,974 | 57.4 |
| `futex_mismatch` | 35,438 | 1,065 | 33.3 |
| `futex_wake_empty` | 30,795 | 546 | 56.4 |
| `futex_roundtrip` | 82,234 | 9,450 | 8.7 |
| `thread_join` | 1,073,574 | 93,701 | 11.5 |
| `fork_wait` | 1,165,670 | 217,078 | 5.4 |
| `fork_dirty16` | 1,830,731 | 434,013 | 4.2 |
| `fork_exec_wait` | 2,114,371 | 449,743 | 4.7 |
| `signal_self` | 105,733 | 4,395 | 24.1 |
| `sigmask` | 80,202 | 832 | 96.3 |
| `map_unmap1` | 96,730 | 9,955 | 9.7 |
| `map_unmap16` | 154,511 | 11,046 | 14.0 |
| `map_touch16` | 154,627 | 183,466 | 0.8 |
| `protect16` | 154,310 | 13,446 | 11.5 |
| `malloc64` | 2,769 | 1,946 | 1.4 |
| `copy64k` | 10,308 | 8,228 | 1.2 |
| `open_close` | 78,767 | 9,302 | 8.5 |
| `stat` | 38,442 | 7,326 | 5.2 |
| `stat_missing` | 35,217 | 8,108 | 4.3 |
| `create_unlink` | 134,215 | 25,954 | 5.2 |
| `pread4k` | 102,214 | 5,379 | 19.0 |
| `pwrite4k` | 78,064 | 5,743 | 13.6 |
| `pwrite_fsync` | 113,556 | 6,116 | 18.6 |
| `file_map_touch` | 105,495 | 13,236 | 8.0 |
| `pipe1` | 75,343 | 2,283 | 33.0 |
| `pipe4k` | 239,203 | 10,423 | 22.9 |
| `unix1` | 75,380 | 4,901 | 15.4 |
| `unix4k` | 230,978 | 18,084 | 12.8 |
| `poll1` | 38,800 | 797 | 48.7 |
| `poll16` | 70,375 | 2,329 | 30.2 |
| `epoll1` | 51,855 | 865 | 60.0 |
| `epoll16` | 73,924 | 867 | 85.2 |
| `udp64` | 472,975 | 10,641 | 44.5 |
| `tcp64` | 396,728 | 19,182 | 20.7 |

A trace of two empty calls (`getpid`) gives about 31,000 instructions for each:

| Part of one call | Instructions |
| --- | ---: |
| Both full checks of the entry stack's canaries | 14,800 |
| A complete scheduler step: capture, slot, pick, service polls, dispatch | 13,000 |
| Comparing register images in `BackendCapture::claim` | 3,100 |

This confirms rank 1 below and puts the timer (rank 6) higher: a sleep of
100 microseconds waits for the 10 ms tick on the PC profiles.

## 1. Entry and exit on all ten profiles

**R.** The actual native path starts from a scheduled CPU slot. `U/entry.cpp:3910–3967,4180–4291` validates the owner, activates an entry stack, stages capture and deactivates after the trap. `U/smp.cpp:148–192` brackets the backend with accounting, a user translation window, RCU transitions and any caller BKL handoff. `U/entry.cpp:4411–4469,4510–4568,4876–4919` classifies the trap, routes, publishes a result or retained wait and decides whether to return. Linux-personality calls use a frame snapshot, operation lookup and argument decode even before ordinary dispatch (`U/entry.cpp:3090–3148,3548–3615`, `I/user/linux_bootstrap.hpp:735–806,1249–1314`). Native number routing starts at `U/entry.cpp:3242`.

**R.** The pool is a singleton (`src/user/runtime.cpp:22`). Both successful transitions take its lock and check both canaries in full (`I/memory/kernel_entry_stack_pool.hpp:93–97,253–326,492,554–587`). Each check visits 512 offsets and loads two 64-bit words per offset. That is 2,048 word loads, 1,024 expected-value calculations and two lock holds per round trip before counting FP state, handler or user bytes. No debug conditional surrounds the checks. A failed validation can return earlier. **E.** Even if every load hits L1, this consumes execution resources and limits simultaneous entry on SMP. At 100,000 such calls/s the implied logical guard reads alone would be about 1.64 GB/s. This is a rate illustration.

**R.** `U/entry.cpp:3711–3772,3816–3823,4891–4919` permits CPU 0 to keep its slot for at most 32 entries and less than the 2 ms fair granule, subject to competing work, clock, deadline, signal, network, return-work and family checks. Secondary steps still hand back the slot. Reuse skips a pick and outer-loop pass, **never** the lease transitions. The hosted control in [ASTRA_LOOP_COST](qualification/ASTRA_LOOP_COST.md) uses synthetic traps. Its operation counts cannot establish syscall latency.

**R for the middle column, E Linux for the last.** Each `.S` and `.cpp` in the table abbreviates `A/<profile>/execution.S` and `A/<profile>/execution.cpp` unless otherwise specified. Instruction names are trap conventions, with Linux argument/error adaptation separate from the native ABI ([USERLAND](USERLAND.md)). The Linux baseline follows [entry sequencing](https://docs.kernel.org/6.12/core-api/entry.html), [syscall conventions](https://man7.org/linux/man-pages/man2/syscall.2.html), [x86 PTI](https://docs.kernel.org/6.12/arch/x86/pti.html) and [TLB interfaces](https://docs.kernel.org/6.12/core-api/cachetlb.html). Exact assembly, optional mitigations and FP choices outside x86_64 have lower confidence. No non-x86_64 Linux guest is proposed here.

| Profile | Native trap and return work per pass | Linux 6.12 expectation and likely effect |
|---|---|---|
| i386 | `int 0x80`, gate 128, `iret`, two FXSAVE/FXRSTOR pairs and two CR3 loads (`.cpp:443,887–914,962`, `.S:10–38,104–125`). | int80 or a fast helper such as SYSENTER where available. Expect more translation churn here, subject to PTI and CPU. |
| x86_64 | SYSCALL, SWAPGS, synthetic return frame, 15 GPR pushes, IRETQ, four 512-byte FP image operations. FS read, FS and user GS setup and kernel FS restore, two CR3 writes. PCID can keep translations on a generation hit, untagged reloads flush non-global entries (`.S:19–35,56–119,217–245`, `.cpp:1145–1206,1235–1267`). | SYSCALL, commonly SYSRET for uncomplicated returns, IRET fallback. PTI can also switch roots. Usually no four-way FP exchange on a short syscall. High fixed penalty likely even with PCID. |
| aarch64 | SVC, vector 8 class 0x15, ERET, Q0–31 image transfers (512 bytes per full bank), kernel and user TTBR0 switches, barriers, ASID invalidate on selection miss, timer arm (`.S:10–46,49–105,142–194`, `.cpp:175–187,1049–1054,1141`). | SVC/ERET, normally retains address-space tags and user SIMD until needed. Isolation options matter. Extra SIMD traffic and barriers likely affect tiny calls. |
| arm32 | SVC, return via saved status and PC, save/restore translation controls, invalidate both ways, load/store D0–31 (256 bytes each way), arm/restore timer (`.S:25–37,83–129,227–228,269–289`, `.cpp:675–701`). | EABI SVC. MMU Linux usually keeps the kernel translation infrastructure active. Expect large refill and control-register cost here. |
| rv64 | ECALL to M mode, MRET, save kernel FP callee registers, transfer 32 user doubles, change satp, FENCE.I, select keep, ASID fence or full fence. Untagged return fences again (`.S:55–100,181–205,240–283,322–328`, `.cpp:779–795`). | Common MMU Linux uses S-mode entry/SRET. No general need for two root changes or instruction fence per syscall. Hardware ASID length matters. |
| rv32 | ECALL/MRET, Sv32, two unconditional full SFENCE.VMA, FP transfers similar to rv64 (`.S:55–85,183–211,240–282,322–323`, `.cpp:541–573`). | Expect S-mode on a comparable MMU system. Full flushes likely outweigh handler work for short calls. |
| loongarch64 | SYSCALL, global local-core INVTLB with barriers before entry, software refill loop, 32 double registers in the FP save macro (`.cpp:499–555,605–627`, `.S:1–39`). | SYSCALL/ERTN, generally ASID-based reuse. Expect extra refill trips on code and stack. Exact refill mechanism depends on CPU. |
| mips | o32 SYSCALL, ERET, 16 paired FP stores per save, timer compare, invalidate every indexed TLB slot twice, refill pairs on misses. `A/mips/execution.{cpp,S}:1` selects `A/mips_common/execution_impl.hpp:115–135,420,797–870` and `execution_asm.h:27–95,194–234,318`. | Linux o32 also needs stack arguments beyond four and delay-slot handling. ASID reuse normally avoids O(TLB slots) per call. |
| mips64 | n64 SYSCALL/ERET, same two indexed sweeps, 32 separate FP stores per save and wider integer slots (`A/mips64/execution.{cpp,S}:1`, same common files including `execution_asm.h:108–173`). | Linux n64 uses register arguments. Expect the sweeps and cold refills to dominate any argument savings. |
| ppc | BookE SC, RFI, preserve seven SPRGs and timer, invalidate slots 3 through 15 twice (26 TLB writes), refill code/data on vectors 14/13 (`.cpp:85–121,609–682`, `.S:87–177,305–316`). | Linux BookE uses SC and software TLB management, typically retains valid translations across a call. High sensitivity to syscall frequency and footprints over 13 pages here. |

## 2. Locks, RCU and scaling

**R.** `xmake/arch.lua:245–252` selects SMP backends where supplied (x86_64, aarch64 and rv64). `I/smp/lock.hpp:20–100,900–946,1084–1088` and `I/smp/gate.hpp:11–43,61–95,204–238` distinguish spins from serving gates whose waiters can service interrupts. Fine locks choose UP holds on the remaining seven profiles. A serving waiter still consumes a CPU. The following are contention scopes, not a trace of simultaneous holds. See the [lock order](modules/locking.md).

| R shared state | Hold duration and contenders |
|---|---|
| BKL, signal gate | `U/dispatch_policy.hpp:278–286,341–392`, `U/entry.cpp:2840–2909,2945–2952,3060–3088,3182–3236,4533–4568`. Identity, time, futex and eligible pinned scalar regular I/O can run free. File mappings, sibling mm edits, many sibling socket/path/pipe calls and masked waits fall back. Fork, exec, exit and waits can cover substantial work under BKL and signal gate. Free calls can request locked retry before effects. Group quiescence can drop and reacquire holds (`U/smp.cpp:40–58,253–289`). |
| Shared step work | `U/step_lock.hpp:19–25,109–135`, `U/entry.cpp:2474–2512,2575–2627`, `src/core/kernel_main.cpp:155–217`. Housekeeping uses a BKL plus token. CPU 0 runs network, module tasks, RCU, storage and due work between turns. A long service delays the next admission. |
| Object locks | Per-process task, files and mm, per-CPU queues, per-pipe and per-description state localize part of the load. Allocation, entry leases, OFD registry, deadlines, mapped-file state and network service still couple independent tasks. §§3–9 give the hold boundaries. |
| RCU | One production domain (`src/core/module_tasks.cpp:176–179,404–471`, `I/smp/rcu.hpp:34–64,171–203`). Readers borrow published immutable state. Callback submission and grace periods share a coordinator. Optional RAM indexes have bounded retirement storage (`src/fs/ram_directory.hpp:92–112`). |

**R.** The [RCU plan and contract](modules/rcu.md) restrict readers to short non-preemptible sections without serving waits, faulting copies or switched owners. CPU 0 runs callbacks. Optional reservations decline at 75% of usable pool capacity, with a second check under lock (`src/smp/rcu_pool.hpp:73–103`). Retained references and translation windows have separate lifetimes. The RAM directory index defaults **off** (`xmake.lua:49–52,372–374`). **E.** A stalled participant can back up retirement. RCU is useful for immutable lookup snapshots with pins, and cannot by itself remove data-mutation locks. A threaded server should be compared with multiple single-threaded workers before attributing throughput limits to the run queue.

**E Linux.** Linux partitions most locks by task, mm, inode, socket or CPU, with [RCU](https://docs.kernel.org/6.12/RCU/whatisRCU.html), [lock types](https://docs.kernel.org/6.12/locking/locktypes.html) and [workqueues](https://docs.kernel.org/6.12/core-api/workqueue.html). Shared file offsets, a hot inode, a shared mm, wake queues and global resources can still serialize. Expect the largest scaling difference for unrelated simultaneous calls that converge here. No claim of linear Linux scaling.

## 3. Scheduler, wakeups, time and signals

**R.** `I/sched/scheduler.hpp:921–923` selects **ActiveRunQueue**, not the earlier fixed ring in the same header family. `I/sched/active_tree.hpp:6–20` and `I/sched/run_queue.hpp:86–144,411–474` use an insertion-order AVL with subtree minima, bounded sleep credit (5 ms), debt (250 ms), nice-scaled service, FIFO within 2 ms and an audio preference. Ordinary insert, choose and remove are O(log Rq) under the queue lock. A slot is revalidated and pinned separately. `src/sched/scheduler.cpp:823–895,1295–1430,1867–1892` prefers an allowed last CPU, otherwise searches C queue lengths. An empty local pick tries longest victims, potentially O(C²) length probes across retries. Affinity filtering can walk a victim twice under its try-lock (`I/sched/run_queue.hpp:475–510`). This is pull balancing on a miss.

**R.** Channel wake increments a shared serial on concurrent builds, hashes by reason/key and detaches at most 16 tickets at a time, then validates and completes outside the bucket (`src/sched/scheduler.cpp:4913–4948`, `I/sched/wait_hash.hpp:53–69`). A parked owner is enqueued, an armed owner can have to reach put-prev first (`src/sched/scheduler.cpp:4796–4895`). Notification posts work, fences and sends a reschedule IPI only to a remote CPU observed idle on this path (:900–927). Idle publishes and rechecks (:1629–1648). **E.** Wake to execution is bucket work plus queueing, remaining time to a scheduling boundary, competition and resume. A busy compute peer might run until its next roughly 10 ms tick on PC, a syscall-heavy peer may yield much earlier. Neither 2 ms nor 10 ms bounds latency through gates, disabled interrupts or multiple contenders.

**R.** Deadline keys live in shared active trees (`I/sched/scheduler.hpp:164–187,931–945,3037–3039`), with an earliest hint and due service at `U/entry.cpp:2474–2482,2575–2592`. Tree updates cost O(log active keys). CPU 0 takes the earliest scheduler/module/network target, checks posted work and attempts interrupt idle (`src/core/kernel_main.cpp:285–306`). PC uses STI/HLT/CLI and periodic PIT 11932/1193182 s even idle, plus periodic secondary LAPIC ticks (`src/interrupt/platform_irq.cpp:351–357,1256–1267`, `A/x86_common/pit.hpp:7–26`, `A/x86_64/lapic.hpp:54–56`). Other profiles can shorten a bounded one-shot idle interval (`src/interrupt/idle_deadline.hpp:11–56,112–132`, `src/interrupt/platform_irq.cpp:358–375,414–422,469–481,583–596`). Active user timers are separate. This is partial deadline idle. **E.** With no other interrupts, a 100 µs PC sleep could occupy most of a tick.

**R.** No vDSO address in the Linux auxv builder (`I/abi/linux_exec.hpp:249–251,292–324`). Clock calls route through `U/entry.cpp:3142–3152` and `I/user/linux_file_io.hpp:849–883`. TSC on PC, architectural counters elsewhere (`A/clock.cpp:70–84,193–365`). Three SMP targets take lock-free samples with a shared monotonic floor CAS on advance, the others take the clock lock (`A/clock.cpp:18–27,410–435`, `A/clock_counter.hpp:153–158`). **E.** Clock-heavy tracing or timeouts pay entry and a potential shared cache-line transfer even without the BKL.

**R.** Signals take the runtime-wide gate, consult per-thread and shared pending state, can interrupt a retained wait, then deliver before user return. Group sends snapshot and iterate targets (`U/signals.cpp:9–17,1361–1498,3550–3573,3946–3970,4185–4237`, `U/jobctl.cpp:1086–1107`, `U/entry.cpp:4133–4182`). The x86_64 handler image has a 440-byte prefix and 512-byte FP area with alignment, a 312-byte restore prefix and separate FP validation (`I/arch/x86_64/signal.hpp:17–24,59–65,98–111`). Delivery and sigreturn each add frame work plus trap handling. **E.** Process supervision, event interruption and profilers should care more than ordinary non-signalling loops.

**E Linux.** The normal fair class uses [EEVDF](https://docs.kernel.org/6.12/scheduler/sched-eevdf.html) eligibility and virtual deadlines on per-CPU trees. [Scheduler domains](https://docs.kernel.org/6.12/scheduler/sched-domains.html) also balance periodically and on idle. Wake preemption can request rescheduling on a busy CPU. [NO_HZ](https://docs.kernel.org/6.12/timers/no_hz.html) and [high-resolution timers](https://docs.kernel.org/6.12/timers/highres.html) can suppress idle ticks and program nearer events. [vDSO](https://man7.org/linux/man-pages/man7/vdso.7.html) time often needs just userspace clocksource loads and retry checks, with syscall fallback. [Signals](https://man7.org/linux/man-pages/man7/signal.7.html) similarly build user frames and return via trampoline, generally with per-group locking and return-work flags. Extended state can make Linux frames larger. **R config.** The approved image's adjacent config enables SMP, HIGH_RES_TIMERS, NO_HZ_FULL, PREEMPT_DYNAMIC and HZ=250. That does not establish active full dynticks, particular clocksource, preemption mode or actual timer precision.

**R.** For POSIX timers, `U/timers.cpp:25,383–451,1009–1079` reduces up to eight POSIX timers plus interval state to a process deadline and services due/review slots under the signal gate. Cost grows with those slots and their timers. **M, hosted model only.** Running `python3 -B scripts/test_loop_cost.py` here gave 702 return-window cases. Its eight synthetic clock calls went from eight passes, eight picks, 32 BKL acquisitions and 56 clock reads to one pass, one pick, four acquisitions and 36 reads. The blocking case retained one pick in each mode. This excludes real hardware transfer and the outer service loop.

## 4. Futexes, thread creation and process lifetime

**R.** The userspace uncontended lock can avoid the kernel entirely. On entry, `U/futex.cpp:1227–1256,1278–1349,1381–1442` resolves the word, uses an entry-stack indexed slot when available, pins shared backing, allocates a wait object and performs the decisive load and registration under one of 64 FIFO bucket locks (`U/futex_buckets.hpp:3–26`). A mismatch at this comparison has already paid preparation and needs rollback. WAKE resolves a key again, scans that bucket until enough live matches, completes tickets and notifies after unlocking (`U/futex.cpp:234–249,745–771,1232–1237`). Requeue can take two ordered buckets and walk candidates to secure replacement pins before moving them (:941–1094). **E.** Cost is sensitive to collisions, expired tickets and the wake-to-run interval in §3. The round-trip test also includes scheduling and timed waits.

**R.** Thread clone checks shared-group flags, sets stack/TLS, TID stores and inherited mask, prepares the child before publishing it (`I/user/linux_bootstrap.hpp:3058–3129`, `I/user/linux_clone.hpp:49–142`, `src/sched/scheduler.cpp:2017–2057`). `src/user/runtime.cpp:124–146` binds stack, origin and VFS continuation. Freestanding stack leases use frame runs and per-owner fields (`U/entry.cpp:119–134`). Reservation zeros 72 KiB and writes 8 KiB of canaries, plus row preparation. Release scrubs the run (`I/memory/kernel_entry_stack_pool.hpp:143–177,230–248,329–364,651–654`). There are additional lifetime checks, robust-list processing and clear-child-TID wakes (`U/futex.cpp:550–620`). **E.** A short-lived worker can pay much more in setup and join than useful work. A warm pool amortizes those costs.

**R.** Fork stages an unpublished PCB, clones area metadata and inherits descriptors via next-open iteration and references (`src/sched/scheduler.cpp:3022–3068,3074–3198`). Under shared-memory and parent mm holds it visits every native record, retains frame authority, builds child translations, then batches write withholding for the parent. Publication follows module mappings and signal inheritance (`U/vm.cpp:3407–3446,3484–3604,3618–3671`). O(P + V + F) visits plus descriptor bitmap words, thread records, table allocation and any provider work. The default COW build (`xmake.lua:31–34,133–135`) avoids P data copies. The eager alternative copies a page per private record. Linux-personality vfork also gets a separate COW child, without suspending its parent (`I/user/linux_bootstrap.hpp:517–545`).

**R.** Exec resolves scripts, inspects ELF and any interpreter and builds an unpublished image (`U/loader.cpp:873–906,1015–1036,1129–1199,1815–1827,2085–2100`). Each segment gets real frames. The loader fills directly and groups image reads into batches of up to 16 pages (:18,793–862). It allocates a 16-page initial stack even for tiny argv, more above the argument threshold, writes strings, pointer vectors and auxv including 16 random bytes and sets the frame (:1015–1022,1188–1339,1368). It preflights sibling leases and installs the replacement (:2119–2199,2248–2327). Peak occupancy includes old **and** new image. O(loadable memory bytes + arguments + sibling and fd work), even for cold functions. A provider can still read per buffer inside the batch (`src/fs/ext4_fs.cpp:3778–3820`).

**R.** Exit freezes or waits for other owners, retires waits, stacks, signal state and process memory, and reports termination (`src/user/runtime.cpp:194–218,268–376`, `U/smp.cpp:253–289`, `U/vm.cpp:1051–1153`). Scheduler exit handles thread and deadline cleanup, resource drain and child relationship changes (`src/sched/scheduler.cpp:3682–3778,3826–3871`). Wait probes the parent's children (see `U/wait.cpp:1517–1571,1653–1667`). Reap checks quiescence and stack retirement, removes the child, reparents, releases resources and drops queued state (`src/sched/scheduler.cpp:3957–4015`). Outstanding slot pins can defer reclamation (:1887). Orphan processing can traverse processes (:4113–4159). **E.** Total work includes O(T + P + F) plus children, possible retries, last-close device work and cross-CPU drains. Wait-any and bursts of short jobs amplify the child-list work.

**E Linux.** [Futex](https://man7.org/linux/man-pages/man2/futex.2.html) waits also compare and queue atomically. Linux uses hashed waiters and can skip empty-bucket work. [Clone](https://man7.org/linux/man-pages/man2/clone.2.html) can share mm, files and signal state. [Fork](https://man7.org/linux/man-pages/man2/fork.2.html) normally copies page-table state and COW-shares private pages. Some mappings can refault. vfork can avoid duplication and block the parent until exec/exit. [Exec](https://man7.org/linux/man-pages/man2/execve.2.html) normally sets up file-backed VMAs and faults in what runs. [Wait](https://man7.org/linux/man-pages/man2/wait.2.html) can also search children and keep zombies. Exit still has to drop references, unmap and notify. Expect the largest difference on many compiler invocations, large sparse parents and repeated dynamic loading. A fully touched small static program gains less from demand paging.

## 5. Address spaces, faults and translation retirement

**R.** Anonymous mmap performs a placement and quota check, stages frames, then rechecks under the process mm gate. First fit walks sorted areas and checks module conflicts. Binary search locates records. Inserting or removing a small range still constructs a candidate with the untouched prefix and suffix (`U/vm.cpp:692–707,1342–1379,1809–1844,2530–2667,2867–2959`, `I/user/native_mapping_pages.hpp:252–288`). Replacement updates area summaries, calls the backend diff, swaps records and advances the sequence (:1760–1802 in `U/vm.cpp`). The x86_64 backend stages missing tables and changes leaves rather than rebuilding every table (`A/x86_64/execution.cpp:805–873`). O(V + P + K) typical metadata work, O(K × 4096) for new anonymous zeroing (`U/vm.cpp:1154–1184,1529–1584`). Even PROT_NONE can own backing. Protect similarly prepares changed records (:2675–2710,2764–2865). brk uses the range machinery (:3322–3379).

**R.** Ordinary private file snapshots read and store bytes during staging. Shared cached files attach aliases page by page. Module-backed mappings have a separate fault path (`U/vm.cpp:1590–1697,2963–3007`, `U/entry.cpp:4380–4469`). The mapped-file overlay searches a file list then sorted linked pages, which can revisit a long prefix for successive offsets. It tracks dirty aliases and uses an eight-page gather buffer and a 32-page background budget (`U/mapped_pages.inc:58–95,180–193,491`). `src/fs/mapped_file.hpp:9–10` provides one serialization gate across providers. **E.** Repeated uncached linked searches can be quadratic across a growing mapping. Profile the actual locality before replacing the index.

**R.** Ordinary anonymous first touch normally finds an installed page. Stack growth can batch 16 pages. Withheld writes take mm, locate the record, reuse an exclusive frame or allocate and copy 4096 bytes (512 machine words on x86_64), then remap and release the old reference. Kernel writes can also resolve COW (`U/vm.cpp:457–563,1868–1927,3758–3780`, `I/user/native_copy_on_write.hpp:126–185`). x86_64 user copies take a kernel window and walk translations per page, then copy spans (`A/x86_64/execution.cpp:1019–1111`). The device, stale-translation, COW, stack and invalid fault cases have different outcomes.

**R.** On SMP, `I/smp/bringup.hpp:354–433` fences, returns early for one online CPU, otherwise scans up to 16 records, kicks matching active user roots, observes matching kernel windows and waits for their generations to change or CPUs to leave. Thus one costly round can involve C−1 other CPUs and repeated scans, even though no IPI is sent to an inactive holder. Translation generations control later tagged entry. x86_64 can clear before quiescing and then install. A run can share a quiescence (`A/x86_64/execution.cpp:693–754,778–784,861–866`). AArch64 also uses broadcast VA invalidation on break-before-make (`A/aarch64/execution.cpp:587–605,728–736`). RV64 defers the local fence to next entry (`A/rv64/execution.cpp:634–642,783–790`). The seven UP profiles have no remote shootdown. **E.** Many individual COW faults while another CPU uses the mm are more concerning than a single bulk protection change.

**E Linux.** [VMAs and their locks](https://docs.kernel.org/6.12/mm/process_addrs.html) use a Maple Tree. [Page tables](https://docs.kernel.org/6.12/mm/page_tables.html) and [memory concepts](https://docs.kernel.org/6.12/admin-guide/mm/concepts.html) describe demand faults, shared zero pages and huge pages. An ordinary anonymous reservation can be mostly tree work. Populated munmap still walks affected entries and retires memory, with architecture-specific range batching and CPU targeting ([TLB interfaces](https://docs.kernel.org/6.12/core-api/cachetlb.html)). Compare both untouched and touched ranges. Measuring just the first store would credit this kernel for work paid in mmap.

## 6. Names, RAM files, page cache and readahead

**R.** `src/fs/vfs.cpp:3036,4085–4110,4174–4310,4328–4440` walks components from retained handles under namespace protection, checks search permission, resolves dot/parent, calls retained child lookup, expands up to 40 symlinks and checks attached mount bits. With D components and M mounts allow O(D × M) mount checks plus child searches, path bytes and expanded suffix copies. Mutation can retry before an exclusive attempt (:267–283). RAM lookup scans sibling names under topology and node holds and can retry the second node lock (:318–329,1298–1336,1359–1422). Negative lookups still hit this path. Optional immutable positive indexing uses open addressing, validation and try-locks, bounded by 64 indexed children and a 32-slot/128 KiB pool (`I/fs/vfs.hpp:60`, `src/fs/ram_directory.hpp:27–53,92–128,156–201`). **E.** Many probes for missing headers and long include paths are a better stress test than a single warm stat.

**R.** The boot archive borrows read-only bytes after two parse passes (`src/fs/archive.cpp:44–113`). Runtime attaches shared storage even where a separate shm mount is skipped (`U/entry.cpp:1988–2016`, `src/fs/vfs.cpp:2184–2199,3170–3176,4655`). New writable RAM files therefore differ from the unbound one-buffer fallback. Shared files validate pages, copy bytes and allocate and zero growing extents including gaps (`I/user/native_shared_files.hpp:607–654,775–798,896–954,1040–1070`). The table lock covers metadata sections, with growth allocation outside the final publication hold. Sparse extension can pay for all intervening pages.

**R.** Linux-personality regular I/O stages up to 4096 bytes per chunk (`I/user/linux_file_io.hpp:94–189,378–420`, `I/sched/resources.hpp:867`). Ordinary node reads can copy backing → FileBuffer → syscall buffer → user, and writes user → staging → backing. Direct shared-file descriptions can skip the FileBuffer. See `src/posix/fd.cpp:1245–1330,1414,1602–1651,1754–1765` and `src/fs/vfs.cpp:1001–1089`. Position and writer ownership span chunks. Requests check competing owners, can retain a sleeping claim and test for yielding at 2 ms with work due (`U/file_io.hpp:169–198,400–418,496–516,735–818,962`). This threshold is no limit on a single slow chunk.

**R.** Per-node FilePageCache binary-searches a sorted index. Growth, insertion and removal can move O(cached pages) entries. Misses zero a frame. Dirty iteration can inspect clean entries too (`src/fs/page_cache.cpp:163–203,207–275,289–347,379–414`). The durable ext4 fill path obtains the requested 4 KiB page, reads its blocks or supplies zeros and then serves requested spans (`src/fs/ext4_page_cache.cpp:83–188`). I found no adaptive sequential prefetch window there. Loader batching and block caching are distinct. **E Linux.** [VFS](https://docs.kernel.org/6.12/filesystems/vfs.html) and [path lookup](https://docs.kernel.org/6.12/filesystems/path-lookup.html) share positive and negative dentries with RCU-walk and locked fallback. [Tmpfs](https://docs.kernel.org/6.12/filesystems/tmpfs.html) can leave holes and swap data. [Page cache](https://docs.kernel.org/6.12/mm/page_cache.html) and [MM APIs](https://docs.kernel.org/6.12/core-api/mm-api.html) cover folios, indexed lookup, readahead and writeback. A warm buffered read usually needs one payload copy to userspace. Expect gaps on repeated misses, large sequential input, sparse temporaries and many independent writers. RAM tests cannot quantify disk prefetch.

## 7. Ext4 and block I/O

**R.** These paths concern the OS durable root, outside the RAM-only benchmark. `OS/modules/boot/storage.cpp:655–681,715–739` supplies page memory and registers age checks. Journalled volumes select the durable writer on this route. The legacy unjournalled writer and separate mounted-metadata policy have different costs. Defaults are 1,024 pages (4 MiB), 32 operations and 5 s. Cache binding depends on memory and journal credit (`I/fs/ext4/layout.hpp:218–230`, `src/fs/ext4_fs.cpp:1212–1216`). `I/fs/ext4/layout.hpp:509–543,998` wraps node operations in a per-filesystem serving gate. Cached I/O can additionally hold the shared mapped-file gate. Competing CPUs can wait across provider I/O, though split checkpoints can release gates.

**R.** Directory lookup reads the directory inode, locates a child, then obtains the inode-keyed node (`src/fs/ext4_fs.cpp:4356–4388,3486–3504`). Plain directories scan blocks and dirents. Indexed durable directories use htree descent and collision continuation (:2882–2958,3035–3039 and `src/fs/ext4_htree.cpp:183–248`). A bounded verified metadata cache linearly probes up to 63 tags, with bypass for staged or unsafe state (`src/fs/ext4/metadata_cache.hpp:45–52,113–139,164`). I found no general parent/name dentry hit or cached ENOENT that skips child lookup here. **E.** Typical indexed work is tree levels plus matching leaf entries, worst-case collisions or plain directories approach a complete scan. Warm inode identity alone does not eliminate repeated pathname work.

**R.** Allocation uses next-block or group hints, free counts, bitmap checksums and a wrapping group/bit scan, skipping full bytes. It may initialize a group and updates counters (`src/fs/ext4_fs.cpp:2468–2499,2517–2645`). Near-full or fragmented volumes can visit many groups and bitmap bytes per allocation. Blocks are assigned during cached writes (`src/fs/ext4_page_cache.cpp:189–283`). Age, batch count, pressure and explicit synchronization can end a batch (`src/fs/ext4_journal.cpp:927–977,999–1037`). Writeback walks nodes and dirty pages, stages a block, orders newly allocated data ahead of commit, then handles overwrites (`src/fs/ext4_page_cache.cpp:330–449`).

**R.** For a nonempty metadata transaction the journal writes log images and descriptor, flushes before the commit block, flushes that commit, writes home metadata and overwrites, then flushes home. Quiescing can additionally empty the log, clear recovery and flush. The actual count depends on state (`src/fs/ext4_journal.cpp:1052–1087,1136–1246,1397–1558`). A changed metadata block can be written twice plus descriptor, commit and checksum work. Node sync first transfers mapped changes and then reaches filesystem sync and durable journal quiescence (`src/fs/ext4_fs.cpp:4160–4184,1771–1790`). One small fsync can pay for other dirty files. A parked ticket can let another thread run. It does not erase the barriers.

**R.** The submission interface allows eight writes per batch. The checkpoint uses one home block without an async implementation (`I/block/submission.hpp:18–31`, `src/fs/ext4_journal.cpp:1459–1481`). The OS virtio-blk path inspected has one eight-descriptor queue, a single request/status and 4 KiB bounce area, 512-byte sectors, one request gate across chunk loops, a notify for each chain, IRQ completion or bounded polling, and a separate flush request (`OS/drivers/virtio/block.cpp:18–24,69–76,147–233,346–427`). Effective outstanding depth here is **one**. A 64 KiB sequential transfer through that loop needs at least 16 submissions and one additional payload copy each way of travel. No per-CPU queues on this path.

**E Linux.** [Ext4 design](https://docs.kernel.org/6.12/filesystems/ext4/overview.html), [directory structures](https://docs.kernel.org/6.12/filesystems/ext4/directory.html), [journal structures](https://docs.kernel.org/6.12/filesystems/ext4/globals.html) and [mount policy](https://docs.kernel.org/6.12/admin-guide/ext4.html) describe locality-aware multiblock allocation, delayed allocation, htrees and JBD2. Buffered writes can combine extents before submission. In ordered mode data dependencies precede commit, and [fsync](https://man7.org/linux/man-pages/man2/fsync.2.html) can wait for data and a relevant transaction without always checkpointing the whole journal home immediately. Flushes depend on device and mount. [blk-mq](https://docs.kernel.org/6.12/block/blk-mq.html) can merge and dispatch through per-CPU software queues and multiple hardware contexts where supported. Expect the strongest gap for parallel object writes, package installs and frequent durable sync. A single virtual backend may itself serialize.

## 8. Pipes, Unix sockets, poll and epoll

**R.** The pipe has 4 KiB inline and up to 16 pages subject to budget, with extra pages allocated on demand (`I/sched/resources.hpp:867–868`, `src/sched/descriptions.cpp:1519–1539,1623–1660`). In `U/pipe.cpp:73–133,415–444,486–532,1009–1029` the normal stream route uses zero-initialized 4 KiB staging arrays. One write and read move the payload user → staging → ring → staging → user. Each ring leg touches bytes in a loop under the pipe lock. Write checks space for atomic requests up to a page, prepares backing and marks the sender inside that hold. The opposite wait channel is woken after unlocking (`src/sched/descriptions.cpp:1852–1986`). A full or empty pipe adds arming, suspension and a retry. **E.** Four logical copies for one 4 KiB transfer imply 16 KiB read and 16 KiB written before metadata, any actual array clearing and entry costs. Small messages pay mostly fixed costs. Arrays in the source do not prove the compiler emitted every zero store.

**R.** A stream socketpair uses two pipes, one per direction (`src/sched/descriptions.cpp:1719–1801`). Pathname sockets add VFS identity, abstract names search a bounded binding table (`src/sched/unix_path.inc:223–266,309–334`). Passing rights adds description references, record bookkeeping and OFD and pipe synchronization (`src/sched/unix_rights.inc:238–319,390–421`). Plain byte traffic misses that extra work. **E.** This matters for shells, local RPC and display clients passing shared buffers.

**R.** Poll imports descriptors, checks per-object readiness, collects channels for a blocking wait and writes revents back. Allow O(N) even when none are ready, plus retries, nested objects and user copies (`U/wait.cpp:603–620,1001–1077,1475,2087–2102`, `src/posix/fd.cpp:958–1094`). Epoll maintains keyed registrations, reverse links, ordering and revision under the OFD table lock. The limit is 1,024 entries per instance, four nesting links (`I/sched/desktop_objects.hpp:43–81`, `I/sched/file_limits.hpp:10`, `U/desktop.cpp:408–452,472–512`, `src/sched/desktop.inc:45–116,174–231,251–285`). Waiting snapshots and pins the top list, samples readiness, validates changes and reports up to the output limit. Nested probes can work eight at a time. Edge stamps and one-shot state require further checks. EPOLLEXCLUSIVE is stripped after validation so multiple waiters can re-evaluate the same readiness (`U/wait.cpp:526–532,621–656,861–884,941,1320–1329,1372–1424,2194–2203`). A single returned event can still cost O(N) inspection and storage plus work on registrations reached through nesting.

**E Linux.** A [pipe](https://man7.org/linux/man-pages/man7/pipe.7.html) normally buffers pages, with an ordinary copy at each user boundary and opportunities to transfer page references with [splice](https://man7.org/linux/man-pages/man2/splice.2.html). [Unix sockets](https://man7.org/linux/man-pages/man7/unix.7.html) use queued socket buffers, with extra synchronization for ancillary data. [Poll](https://man7.org/linux/man-pages/man2/poll.2.html) is linear too. [Epoll](https://man7.org/linux/man-pages/man7/epoll.7.html) separates an interest set from a ready list fed by callbacks. Typically tree work on control, wake fanout on change and work closer to ready candidates on wait, including stale entries and rechecks. The expected advantage grows with idle connections per active one. A small always-ready set may gain little.

## 9. TCP, UDP and network devices

**R.** CPU 0 link service and socket operations across CPUs share a serving gate, including user-copy work. A bounded attempt can spin 4,096 times. A spin lock inside protects transmit backlog (`I/net/service_gate.hpp:3–84`, `src/core/kernel.cpp:845–933,977–1037`). Posted device events drive the attached path. Receive backlog or sendable queued work can request immediate service. An undriven link or pending transmit without credit has a 10 ms retry path. The Ethernet executor budgets eight completion reaps, eight receives and bounded transmit work per turn with credit and control handling (`I/net/native_tcp_ethernet.hpp:36,135–157,217–219,325–350,400`). **E.** This reduces needless polling but short passes can require many turns during bursts. One slow copy or device wait can stall unrelated flows.

**R.** UDP has 16 sockets, 1,472-byte payload storage, two guaranteed packets each and normally up to eight using a shared pool of 32 extra slots with a 16-slot per-user budget. The small pool option removes the extras (`I/net/native_udp.hpp:107–118`, `xmake.lua:55–58,408–410`). Receive wake work also has bounded slots (`U/net.cpp:15–89`). The Linux ABI stages the send. Local delivery skips the wire, checks socket slots and copies into the queue. Receive snapshots payload before consumption then copies to user, four logical moves for full datagrams (`src/user/linux_udp_operation_body.hpp:942–974`, `src/net/native_udp.cpp:646–654,824–880`, `src/user/linux_udp_receive_order.hpp:97–136`). External traffic adds packet and driver work including software checksum processing (`I/net/ip.hpp:430–464,574–613`).

**R.** The deployed stream table has 160 connections, 32 listeners, backlog limit 64, user ceilings of 128 connections and 16 listeners, 16 KiB each of send and receive capacity and at most 1,460 bytes per TCP segment (`I/net/native_tcp_stream.hpp:70–71`, `I/net/tcp_endpoints.hpp:126–150`). NewReno permits several segments outstanding with retransmission tracking, peer and congestion bounds and four out-of-order ranges. The advertised window derives from the fixed ring. Loopback also uses MTU 1500 (`I/net/tcp_transport.hpp:104–128,791–838,1306–1324,1949–1967`). **E.** At 10 ms round trip, 16,384 bytes of useful flight would allow about 1.64 MB/s per flow before congestion, loss, headers and CPU cost. This is a window illustration, not measured throughput.

**R.** User access works on wrapped ring spans. A local pump can batch notices into one wake per slot (`U/private.hpp:4164–4251`). The IPv4 loop builds a real packet, commits, reparses and ingests it, including replies, for up to 32 iterations per pass. Some selection and timer paths walk connection slots (`I/net/tcp_endpoints.hpp:1172–1189,1200–1247,1330–1353`). Count at least user → TX ring → packet → RX ring → user plus checksum passes and ACK work (`I/net/tcp_transport.hpp:1030–1062,1885`, `I/net/tcp_wire.hpp:219–254`). No NIC on this route.

**R.** The OS virtio-net device has one RX and one TX queue of eight, 1,514-byte frame space and a 12-byte header. TX copies to a DMA slot and notifies per frame. RX drains into a copied queue and then into caller storage. The device spin lock covers ledger, copy and register work, outside completion waits. IRQ bottom halves signal events. I found MAC negotiation and no checksum or segmentation offload or receive aggregation on this path (`OS/drivers/virtio/net_queue.hpp:12`, `OS/drivers/virtio/net.cpp:21–23,43–58,179–208,286–318,337–369,472–533,572–603`).

**E Linux.** [NAPI](https://docs.kernel.org/6.12/networking/napi.html) shifts from interrupts to budgeted polling under load. [Queue steering](https://docs.kernel.org/6.12/networking/scaling.html) can spread work over CPUs. [Checksum](https://docs.kernel.org/6.12/networking/checksum-offloads.html) and [segmentation offloads](https://docs.kernel.org/6.12/networking/segmentation-offloads.html) can move checksumming and segmentation to hardware or amortize stack work with GSO/GRO. Normal sends and receives still usually copy at user boundaries. Local delivery can hand off socket buffers without physical transmission and can benefit from large software packets. [TCP](https://man7.org/linux/man-pages/man7/tcp.7.html) window scaling, [buffer tuning](https://docs.kernel.org/6.12/networking/ip-sysctl.html) and [UDP](https://man7.org/linux/man-pages/man7/udp.7.html) queue sizing and batching can accommodate larger bursts. These depend on features, peers and settings. Expect losses here on connection capacity, high-delay bulk transfers, packet rate and SMP web serving. The fixture tests only small loopback messages.

## 10. Windows, damage and presentation

**R.** The kernel window service records window state and damage and exports scene information (`src/window/service.cpp:1737–1775,2001–2066,2289,2350`). The native OS compositor processes a window list, accumulates differences including damage from rejected presents and paints intersecting content and cursor into a canvas. It can request present even without changes and tracks completion by sequence (`OS/apps/window-compositor/main.cpp:756–832,890–894`, `OS/apps/window-compositor/scene.cpp:238–324`). Work depends on windows, damage rectangles, overlap and pixels covered.

**R.** On the separate Wayland software path, damaged shared-memory client pixels can first be copied to compositor storage. A clipped scene repaint accounts for visibility. Then damaged and cursor regions copy from scene to scanout with cursor blending. The seat backend submits an ioctl and handles events (`OS/apps/compositor/surface.c:468–490`, `OS/apps/compositor/render.c:340–378,426–492,602`, `OS/apps/compositor/backend_seat0.c:217–220,430–455`). For a changed unoccluded opaque surface this can mean a client copy, a scene paint and a scanout copy before kernel presentation. Translucent overlap adds destination reads and blends.

**R.** Display buffers have shared backing (`U/display.cpp:27–46,223–251,273–294`). For an accepted current scene, `I/display/seat.hpp:805–879` walks pages within rows and copies **4 × min(widths) × min(heights)** bytes to the device framebuffer, then flushes that entire intersection. There is no dirty rectangle argument to this copy. First activation also blanks, obsolete content can blank instead and event capacity can block submission. RAMFB and virtio GPU have different backend costs. The latter adds transfer to host and resource flush (`OS/drivers/display/ramfb.cpp:248,314–316,342`, `OS/drivers/display/virtio_gpu.cpp:452–554,678`). The rescue GUI has its own raster traversal and display model (`src/gui/gui.cpp:1319–1446`, `src/driver/display.cpp:87–110,270–282`, `xmake.lua:43–48`). It is off by default.

**E.** A 1920×1080 full present copies 8,294,400 bytes. At 60 presents/s the kernel leg alone reads and writes a combined 995,328,000 bytes/s, even for small cursor updates that reach this path. This is logical traffic, independent of write combining or actual DRAM bandwidth. **E Linux.** [DRM/KMS](https://docs.kernel.org/6.12/gpu/drm-kms.html) can flip to an existing scanout buffer, use overlay and cursor planes or pass damage clips when supported. Zero extra CPU copies at a flip are possible. Linux compositors can also use software rendering, shared-memory copies and shadow framebuffers. Matching backend, resolution, client protocol and frame pacing is essential. No desktop runs in the comparison fixture.

## 11. Allocation, footprint and start-up

**R.** One frame allocator lock covers charge and selection. A hint starts a wrapping bitmap search, often one word, worst O(frames / 64). Contiguous requests can make two passes looking for a run (`src/memory/memory.cpp:178–212,366–403,422–484`). The slab allocator has seven classes from 16 to 1,024 bytes. One lock spans charging, partial-page selection, slot bitmap search, any new page and zeroing. Large requests use runs (`I/memory/slab.hpp:61–62`, `src/memory/slab.cpp:164–202,203–282,304–347`). The native page pool has a separate shared lock for reference, quota and pin state, nests the frame lock and zeros runs outside its hold (`I/user/native_page_pool.hpp:17–27,111–138`). **E.** Many concurrent faults, forks and short-lived objects can converge regardless of CPU-local scheduler performance. Fragmentation particularly hurts contiguous stacks.

**R.** Managed frames cost 24 descriptor bytes and one bitmap bit each, plus ranges and alignment (`I/memory/frames.hpp:47–57,99–102`). At 131,072 managed 4 KiB frames that would be 3 MiB plus 16 KiB before range overhead. Firmware holes and kernel memory change the real count. The qualified freestanding path reserves max(256, free frames / 16) at activation against user allocations. Kernel objects can borrow unused capacity (`U/vm.cpp:145–156,265–276`). A quota reserve does not imply allocated resident pages.

**R.** Capacity is 1,024 processes, 32 threads per process in banks of eight and 8,192 user stack leases, with up to 16 CPUs (`I/sched/task_table.hpp:25–35`, `I/smp/smp.hpp:13`). Some runtime columns allocate per owner with whole thread rows (`U/private.hpp:127–152`). At 100 live native threads the 72 KiB entry runs alone require about 7.03 MiB. Add user stacks, per-process rows, tables, live file pages, reserved device buffers, per-connection storage, images and temporary exec overlap. Multiplying all limits together would overstate idle residency.

**R.** The x86_64 BIOS loader always reads 1,024 chunks of 32 sectors and copies via a bounce buffer, 16 MiB even for a small payload (`A/x86_64/boot16.S:10–50,141,195`). Boot prepares memory, discovers firmware controls and RTC, starts core and secondary services, then window service and userland. Release enters its service loop with a boot extension (`src/core/kernel_main.cpp:331–378,405–434`, `src/core/entry.cpp:268–270,350–352`). Native initialization brings up the backend, archive and optional storage, clocks and initial image (`U/entry.cpp:2061–2196`). PC TSC calibration polls PIT over 238,636 ticks at 1,193,182 Hz, approximately **200 ms of reference time** per complete attempt, with up to four attempts (`A/clock.cpp:123–184`). This is a code-derived interval on the calibration path. It is neither an observed boot time nor per-exec work.

**E Linux.** [Physical memory](https://docs.kernel.org/6.12/mm/physical_memory.html) and [SLUB](https://docs.kernel.org/6.12/mm/slub.html) describe buddy zones, CPU-local page caches and slab fast paths. Refill, fragmentation, accounting and reclaim can still be expensive. A typical [x86_64 kernel stack](https://docs.kernel.org/6.12/arch/x86/kernel-stacks.html) is smaller than the 72 KiB lease. Exact size and page metadata vary with configuration. A broader kernel and services can raise the base footprint while demand paging and shared executable pages reduce incremental cost. Linux direct boot decompresses the kernel, initializes built-ins and unpacks [initramfs](https://docs.kernel.org/6.12/filesystems/ramfs-rootfs-initramfs.html) before starting init. BIOS disk versus direct kernel loading and a minimal PID 1 versus a full OS session preclude an overall boot ranking.

**R.** Other boot clocks differ materially. Both Malta profiles poll RTC update boundaries to verify Count across at least one seconds interval and can test up to 16 intervals (`A/clock.cpp:324–339`, `A/second_reference.hpp:22–75,87–102`). The RISC-V and PPC paths use board rates and retry split reads for consistency (`A/clock.cpp:228–251,341–365`). Do not project PC calibration time across profiles.

## 12. Running and interpreting the paired benchmark

**R.** [bench.c](../tests/linux/bench/bench.c) is a single C program. [run.py](../tests/linux/bench/run.py) builds static musl 1.2.5 from the pinned local archive with at most two build jobs, or reuses an installed prefix. It links at 0x40000000 with `OS/tests/musl/bootstrap.ld` and sets ELFOSABI_LINUX once. The same resulting bytes go into both archives. The kernel consumes an OKAR via `OS/modules/boot/archive.{cpp,S}` and the exported SDK. [fixture.cpp](../tests/linux/bench/fixture.cpp) supplies the extension required by the release loop and a finite 4 KiB pool of fresh host random bytes for boot and exec. Use the image only for these short tests. No distribution session, disk root, external NIC or GUI is needed. Linux receives a newc initramfs with console, selection, work directory and `/init`. PID 1 reads `/selection`, uses `/work/file`, attempts to bring up loopback if its flags are readable and down, and stays alive after `OKBENCH_DONE`. The runner stops each emulator after that marker.

**R.** The only Linux image is `vmlinuz-6.12.117+deb13-cloud-amd64`, named by `OK_BENCH_LINUX`, SHA-256 `ed8f0dbdbefe3994093937f5ee934818ae902b88cb0b6bc423811c10d55b87b0`. The adjacent Debian config has TMPFS and EXT4_FS built in but VIRTIO_BLK and VIRTIO_NET modular. The archive includes no modules. All file operations compare native RAM files with Linux tmpfs rootfs. In particular `pwrite_fsync` measures a RAM synchronization path. There is no ext4, disk durability or hardware NIC result.

**R.** Example commands from the kernel root with an absolute writable `TMPDIR` and a matching release SDK from the caller's `kernel-sdk` build. `OK_BENCH_OS`, `OK_BENCH_TOOLS` and `OK_BENCH_MUSL` name an ObfuscationOS checkout, the `bin` directory of the x86_64-elf toolchain and the musl archive. Each output directory must be fresh. The first command only builds userspace and archives, the second also links the SDK without launching a guest. The last two commands are for the caller to run.

```sh
runner=tests/linux/bench/run.py
sdk=build/sdk/x86_64/release
python3 -B "$runner" --build-only --output "$TMPDIR/bench-build"
musl="$TMPDIR/bench-build/musl/usr"
python3 -B "$runner" --musl "$musl" --sdk "$sdk" --prepare-only --output "$TMPDIR/bench-link"
python3 -B "$runner" --musl "$musl" --sdk "$sdk" --mode time --output "$TMPDIR/bench-time"
python3 -B "$runner" --musl "$musl" --sdk "$sdk" --mode icount --output "$TMPDIR/bench-count"
```

**R.** Defaults are all cases, the toolchain's x86_64 QEMU, TCG `pc`, `--cpu max --memory 512 --cpus 1` and 180 host seconds per guest. Use `--case futex_roundtrip` or any table name for a single case. `--help` enumerates choices. Use `--timeout` for slow hosts. Each pair shares the executable, virtual machine type, CPU model, count, memory and acceleration policy. Only the boot inputs differ. The runner records `commands.json`, `ok.log`, `linux.log` and `comparison.md`. Preserve any qualification evidence separately in ObfuscationEvidence. A failed boot, timeout, truncated set, duplicate, unexpected order, inconsistent count or invalid timing prevents a complete table.

**R.** Each case performs setup, one full warm-up batch, five timed batches and cleanup. Each interval uses CLOCK_MONOTONIC around the complete loop with no printing inside. Success requires all batches. `ops` is operations **per batch**, `runs` the configured timed count. The three nanosecond values are batch totals, with the third sorted sample as median and extremes as spread. Divide by ops once. The table does this and reports the ratio of medians OK/Linux, above one meaning more elapsed time here. **M, hosted musl.** One emitted line follows.

```text
OKBENCH name=getpid status=ok ops=128 runs=5 median_ns=11771 min_ns=11770 max_ns=11790 errno=0
```

**R.** Missing calls and explicit unsupported operations (ENOSYS, EOPNOTSUPP, EAFNOSUPPORT, EPROTONOSUPPORT, ENOTTY) report `unsupported`. Other failures including unexpected short I/O, bad readiness, EPERM, EINVAL or non-advancing clocks report `error`. Both carry errno, zero timings and no ratio. A setup or helper failure can invalidate the case, so errno alone does not identify a syscall. Libc may translate errors or select fallbacks. A machine failing before PID 1 can write cannot report per-case unsupported results.

**R.** What counts as one operation is defined below. Each group uses the case names accepted by the ELF and runner.

| Cases | Timed work |
|---|---|
| `getpid`, `getpid_pair`, `gettid`, `clock`, `clock_sys` | Raw identity calls, libc monotonic read or forced clock syscall. The paired case splits 128 calls between two threads and times one shared interval including futex coordination. Its ns/op measures aggregate elapsed time per call. |
| `yield`, `sleep_100us` | Yield with no deliberate competitor or request a 100 µs relative sleep, including resumption. |
| `futex_mismatch`, `futex_wake_empty`, `futex_roundtrip`, `thread_join` | Private compare expecting EAGAIN, wake expecting zero, two-thread turn exchange using timed waits and wakes, or create and join an empty pthread. The peer persists across batches. |
| `fork_wait`, `fork_dirty16`, `fork_exec_wait` | Fork, child exit and reap, optionally with writes to 16 pre-touched pages or self-exec to a short child path. Includes libc and parent work. |
| `signal_self`, `sigmask` | Signal with handler and return, or block and restore the mask. |
| `map_unmap1`, `map_unmap16`, `map_touch16`, `protect16` | Map and unmap 1 or 16 pages untouched, modify one byte per page in a 16-page mapping before unmap, or change 16 populated pages read-only and back. |
| `malloc64`, `copy64k` | Libc allocate, touch and free 64 bytes, or copy a warm 64 KiB region. These are userspace controls, not direct kernel slab or display timings. |
| `open_close`, `stat`, `stat_missing`, `create_unlink` | Open then close, positive or expected negative metadata lookup, or create, close and unlink. |
| `pread4k`, `pwrite4k`, `pwrite_fsync`, `file_map_touch` | Reuse one warm page at offset zero, optionally sync after each overwrite, or shared map, change and unmap. |
| `pipe1`, `pipe4k`, `unix1`, `unix4k` | Write then read one byte or one page in the same thread, descriptors already open. No intentional context switch. |
| `poll1`, `poll16`, `epoll1`, `epoll16` | Nonblocking readiness with only the last eventfd readable and level-triggered. Epoll registration is outside timing. |
| `udp64`, `tcp64` | One IPv4 loopback send, poll and receive of 64 bytes. Bind and TCP connection establishment are outside timing. |

**E, guest time.** With multithreaded TCG there is normally one host execution thread per guest CPU, plus emulator service threads. Guest monotonic intervals include preemption, timer accuracy, translation overhead, host contention and scheduling noise. The 100 µs test measures elapsed sleep, not pure timer insertion cost. Compare repeated fresh pairs, reverse load conditions where possible and examine spread. No host wall time from process launch enters a result.

**E, instruction counting.** [QEMU icount](https://www.qemu.org/docs/master/devel/tcg-icount.html) and [invocation options](https://www.qemu.org/docs/master/system/invocation.html) describe the virtual clock. `-accel tcg,thread=single -icount shift=0,align=off,sleep=off` runs all vCPUs on one host execution thread. Each counted guest instruction advances virtual time by one ns while executing. For a busy single-vCPU loop with a matching calibrated clock, virtual ns/op approximate **guest instructions/op**, including userspace, the harness, clock reads, kernel service and interrupts. No timing overhead is subtracted. Expect better repeatability here. This is not a per-process retirement counter. All-idle time can jump to a deadline, multiple CPUs contribute in aggregate, and timer calibration, emulated I/O, interrupts and different boot entropy can change results. Never interpret sleeps or blocked waits as pure instruction totals or this mode as parallel speedup.

**E.** Neither mode models real hardware cache hierarchies, coherence, TLB miss and shootdown costs, pipeline stalls or device bandwidth accurately. TCG has its own translation caches and software MMU. Instruction counts can underweight long string instructions and expensive control-register operations. Use one CPU first, then compare `--cpus 2` and `--cpus 4` in time mode with the same parameters in each pair. Verify the actual CPUs online separately. Compare `getpid_pair` at different CPU counts with `getpid` and `futex_roundtrip` as controls. Scheduling may serialize the bursts even on two CPUs. This mostly single-threaded suite does not saturate the system. Batch minima and maxima from five samples cannot establish tail latency.

**M, hosted checks only.** A static host-cc build and the 49,664-byte x86_64 musl ELF from the local archive each emitted 40 parsed rows. Each had 38 successes and two EPERM failures on the sandboxed IPv4 cases. A linked syscall stub returning ENOSYS for the selected gettid run produced one unsupported row with errno 38. The example getpid row above comes from the musl host run. The host used TMPDIR for files, with real host filesystem costs. None of these timings are guest results. The archive and runner tests run with `python3 -B tests/linux/bench/test_run.py`.

## What is comparable or potentially better

**R / E Linux.** Ordinary fair picks are logarithmic here too. Keyed wait buckets, per-CPU queues, COW private data, tags on supported CPUs, direct ELF fills, indexed ext4 directories and event-driven network completion already address common sources of repeated work. The algorithms and avoided copies are comparable in those specific respects. They establish no latency tie.

**E.** Very small, predictable deployments can benefit from borrowed boot files, fixed work budgets, bounded pools and local UDP delivery without packet construction. Threads that actually use every prepopulated page may see fewer first-touch stalls. A preloaded RAM-only installation may fit well without a large general-purpose driver and service set. The price can appear in admission limits, initialization, idle reservations or worse bursts. No overall speed or memory win is demonstrated.

## What remains unknown until measured

**E.** Check the causes independently before optimizing. The following are proposed discriminating tests for the ranked changes. A hosted operation-count regression should fail on the old behavior wherever possible. Functional invariants must continue to pass. No kernel change is made by this study.

| Rank | Hosted check for a future change | What still requires guests, a full OS or hardware |
|---|---|---|
| 1 | Count validated lanes and shared lock acquisitions for repeated unchanged owners. Inject corruption in both guards and stale leases. | Trap-to-return instructions, FP and root-switch cost, actual translation refill and guard faults on each ISA. |
| 2 | Reserve 1 versus 1,024 untouched pages and count committed frames. Change one page in a large map and count unrelated records copied. Check COW rollback. | Cold and warm exec to main, concurrent fork and fault latency, resident high-water marks and actual shootdown waits. |
| 3 | Block one owner in I/O and require an independent owner to complete. Race cancellation, fd reuse and deferred retirement. | BKL and gate wait versus hold time, service CPU utilization and throughput at 1, 2 and 4 CPUs under a parallel build. |
| 4 | Count repeated negative provider lookups, invalidate on rename, check multiple outstanding independent writes and replay every injected barrier failure. | On matched persistent storage measure cold misses, read-ahead, flush tail and crash recovery separately from the approved RAM comparison. |
| 5 | Keep one of N interests ready and count visited registrations. Check edge, close, reuse and bounded queue bursts with and without offload negotiation. | Web requests/s, connection rejection, retransmits, queue occupancy, interrupt rate and latency versus offered load and RTT. |
| 6 | Drive a fake clock and a busy remote queue. Assert earlier reschedule, no missed deadline and monotonic migration. | Time wake-to-first-user-instruction, tick rate in idle and libc clock path selection. |
| 7 | Move a cursor over alternating buffers. Compare every pixel with a complete redraw and count bytes submitted. | Frame pacing, input-to-visible latency and bandwidth for each OS compositor and display backend. |
| 8 | Count central allocator entries for repeated local allocation, balance quota on failure and expose boot stages individually. | Measure boot to PID 1 and interactive session separately, firmware waits, idle RSS, committed frames and peak usage under pressure. |

**E.** Revisit the ordering with whole-program data. Startup needs the actual dynamic loader and dependencies, compilation needs a real source tree, a server needs both idle and busy connections, and desktop work needs a real scene. No QEMU execution, ten-profile boot, AP startup, IRQ delivery, guest ELF execution, process isolation or distribution qualification follows from these host checks.
