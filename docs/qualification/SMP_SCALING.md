# SMP throughput and lock waits

This is a hosted work-count and contention model for `astra/4-smpscale`.
The clearest reductions are in lock acquisitions per fault and per wake.
Independent RAM reads reached 32.0 million operations/s at eight workers,
up from 12.1 million at one. Most rows still fall below their single-worker
rate. Short, unpinned runs on a busy shared host cannot establish a guest
speedup or a reliable ranking by elapsed time.

## What the paths take

Numbers refer to the [lock ranks](../modules/locking.md). The table lists
locks a path can visit, including conditional ones. Separate stages release
their locks between visits. The dispatch rules are in
`src/user/runtime/dispatch_policy.hpp` and `entry.cpp`. Free means a fresh
call can run without the big kernel lock (BKL, 10). A locked retry precedes
side effects. Forced dispatch (`smp_unlocked=n`) still takes 10. A thread
that had to acquire it checks the group freeze again before proceeding.
Blocking for another CPU's progress releases the BKL and signal gate and
revalidates on return.

| Program path | Kernel path and contention | Work counted by one hosted operation |
| --- | --- | --- |
| Anonymous faults, one mm or many | Free fault handling in `vm.cpp` and `demand.inc`. Writers on one address space serialize on mm 22. Different spaces share page_pool 70 and frame 74. PTE changes can take arch_spaces 64 and quiesce translation windows. Archive hits can use RCU, publication takes page_cache 40. | Hold one common or one private address-space gate. Reserve, commit, zero and validate eight 4 KiB pages, then retire them. No trap, page table or shootdown. |
| mmap and munmap | Free single-threaded anonymous changes. Siblings or file mappings require 10. mm 22 protects records and retirement. File mappings can also require mapped_file 18, shm 21, shared_files 66, a provider and the cache. Promises use 70 then 74. | In a separate mm per worker, reserve eight pages, add and check one area, clear the map and cancel. No populated unmap or file I/O. |
| Fork and exec in different processes | Process lifetime uses 10 and signal 12. Fork visits files 30 and ofd_table 32, task_table 46, task 52 and run_queue 56. The VM and loader also use mm, mapping, frame and archive paths. Exec freezes siblings before replacing state. | One active parent per worker. Under the BKL and a rank-12 serving gate, fork, replace the empty image, exit and reap via the scheduler. No ELF load or group stop. |
| Open and stat | Free for ordinary RAM files. Namespace 14 protects mount crossing. Name mutations also take ram_names 15. Default RAM walks take ram_topology 39 and node locks. The optional immutable directory index can bypass 39 for a retained hit. Descriptor installation and final release visit 30 and 32. | Open and close an existing file through PosixService, or call VFS stat. One existing RAM file per worker or a single common file. No creation, path copying from userspace or disk. |
| Read and write | Concurrent regular scalar I/O can run free even with siblings. Other nodes, continuations and multi-threaded vector I/O can fall back to 10. Pin via 30 and, for shared references, 32. Offset access uses ofd_position 16. Writers serialize by file at 17. Mapped or persistent I/O can add 18, fs_provider 19 and block_request 20. | PosixService pread or pwrite of 64 bytes at offset zero. One stable description per worker. Same-file workers share the node. No implicit offset change. |
| Pipe and UNIX stream pairs | Free common path. Pin under 30. Shared references, rights, endpoint lifetime and capacity use 32. Each ring has pipe 34 and can allocate via 70 and 74. After ring commit, publish wakes via wait_hash 50, task 52 and possibly 56. | Per worker, pin the two descriptions, send 64 bytes through its own pipe or socketpair and read and compare the peer bytes. No rights or blocked peer. |
| UDP and TCP loopback pairs | Free socket calls still share net_service 13. Blocking paths can take 12 first, retain an OFD and arm waits. Local delivery runs inside 13. Ethernet backlog uses net_stack 38. Linux and native continuations must revalidate the endpoint and ticket. | One worker drives both ends of each established pair under one service scope per 64-byte exchange. Shared UDP table build, peek and consume, or shared TCP table write, loopback pump and read. No NIC, user copy or runtime poller. |
| Futex wait and wake | Free. For shared words, VM validation and pinning precede bucket entry. Bucket 42 protects compare and FIFO insertion, with 43 for a second bucket in index order. Task 52 claims the ticket, 54 handles a timeout and 56 places a parked waiter. | Register under a private bucket per worker, link, unlink under a second hold, complete, notify and resume. No user-word comparison, actual switch or signal. |
| Timed wait and timers | Sleep and timed futex waits can run free. Arming takes 52 then deadline 54. Expiry detaches keys before claiming tasks. Interval and POSIX timer calls still take 10 and 12, and publish the process key under 54. | Timed wait arms, completes early and resumes. Timer sets an interval timer and a scheduler process key under 10 and a rank-12 gate, expires at a synthetic time and clears the key. No IRQ or signal delivery. |

The service and table calls are in `src/sched/{scheduler,descriptions}.cpp`,
`src/posix/fd.cpp`, `src/fs/vfs.cpp`, `src/net/native_udp.cpp` and
`include/ok/net/tcp_endpoints.hpp`. Runtime wrappers can incur additional
work and locking. The paired tests measure independent pairs concurrently,
with both ends driven by the same worker. Waiter-versus-waker interleavings
are covered separately by the race models.

## Reading the measurements

Run `nice -n 10 python3 scripts/test_smp_scaling.py` with a writable
`TMPDIR`. The runner builds `tests/host/smp_scaling.cpp` with g++ C++23,
-O2, x86_64 hosted CPU identity, real spin locks, debug rank checks and
host-only timing. Workers start together after thread creation. Each row
checks the requested work, statuses and lock diagnostics. Throughput counts
all workers' completed operations up to the last worker's finish.
Setup, teardown and the archive cache race are outside the samples.

Each cell gives **operations/s** followed by **rank=wait ns per completed
operation**. Wait is the sum across threads of steady-clock time on
contended blocking acquisitions, grouped by rank, divided by the total
completed work. Ranks without measured wait are omitted. This includes
descheduling while waiting. It excludes unsuccessful tries, unranked
leaf locks, gate bookkeeping and time inside the critical section.
Zero measured wait does not prove that workers overlapped.

| Rank | 10 | 13 | 17 | 22 | 32 | 39 | 54 | 70 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Lock | big_kernel | net_service | file_write | mm | ofd_table | ram_topology | deadline | page_pool |

These are two single runs with g++ 13.3.0 on the shared build host.
The baseline used the same timing hooks and work, with scalar commits.
The changed run includes the new work-count assertions. Neither run
uses CPU affinity or a timing threshold.

### After the changes

| Operation | Per worker | 1 | 2 | 4 | 8 |
| --- | ---: | ---: | ---: | ---: | ---: |
| fork+exec | 64 | 349,671 | 29,893 | 61,488 · 10=14087.86 | 383,607 · 10=10790.05 |
| mmap+munmap | 1024 | 15,227,898 | 5,707,581 · 70=115.79 | 585,890 · 70=260.73 | 408,766 · 70=8675.67 |
| fault-many-mm | 256 | 2,516,119 | 1,421,129 · 70=191.84 | 240,120 · 70=648.31 | 506,154 · 70=5752.26 |
| fault-one-mm | 256 | 1,183,416 | 117,827 | 1,620,769 · 22=1087.98 | 478,078 · 22=3049.63 |
| open-many | 256 | 1,199,693 | 890,946 · 32=433.26 39=1.70 | 625,817 · 32=3064.82 39=8.06 | 367,736 · 32=2600.97 39=9.59 |
| stat-many | 1024 | 5,472,424 | 5,628,183 · 39=13.83 | 948,955 · 39=442.06 | 887,499 · 39=1239.48 |
| read-many | 1024 | 12,062,101 | 11,923,823 | 1,013,471 | 31,999,000 |
| write-many | 1024 | 10,148,964 | 13,018,880 | 11,557,399 | 1,990,349 |
| open-one | 256 | 1,506,636 | 553,788 · 32=148.03 39=33.87 | 654,562 · 32=3323.93 39=5.94 | 283,218 · 32=6539.18 39=5.87 |
| stat-one | 1024 | 5,490,411 | 3,427,122 · 39=37.73 | 1,705,963 · 39=1061.95 | 1,520,397 · 39=387.10 |
| read-one | 1024 | 13,234,249 | 10,004,787 | 2,839,989 | 989,652 |
| write-one | 1024 | 9,544,582 | 4,952,734 · 17=136.73 | 3,867,040 · 17=606.89 | 2,739,923 · 17=2083.69 |
| pipe | 1024 | 6,644,044 | 5,933,188 | 1,029,771 | 2,171,948 |
| unix | 1024 | 7,756,636 | 3,829,311 | 6,739,480 | 2,044,263 |
| udp | 1024 | 12,491,613 | 11,112,317 · 13=54.81 | 9,796,465 · 13=178.34 | 3,793,961 · 13=749.43 |
| tcp | 512 | 4,518,099 | 4,291,234 · 13=128.96 | 400,372 · 13=202.80 | 844,134 · 13=505.59 |
| futex | 1024 | 10,592,300 | 7,381,696 | 1,006,100 | 980,954 |
| timed-wait | 1024 | 5,273,811 | 3,021,032 · 54=168.25 | 1,081,915 · 54=219.03 | 525,271 · 54=7737.35 |
| timer | 1024 | 19,826,902 | 10,389,347 · 10=76.29 | 1,015,730 · 10=234.07 | 910,583 · 10=1063.68 |

### Before the changes

| Operation | Per worker | 1 | 2 | 4 | 8 |
| --- | ---: | ---: | ---: | ---: | ---: |
| fork+exec | 64 | 250,233 | 354,474 · 10=1773.80 | 8,420 | 31,737 · 10=4041.26 |
| mmap+munmap | 1024 | 15,188,146 | 500,877 | 1,761,636 · 70=91.80 | 6,610,850 · 70=43.37 |
| fault-many-mm | 256 | 856,961 | 236,237 | 432,119 | 718,855 |
| fault-one-mm | 256 | 1,492,468 | 1,144,175 · 22=341.41 | 416,792 · 22=5263.36 | 51,191 · 22=126.59 |
| open-many | 256 | 1,762,539 | 83,419 | 69,088 · 32=20226.93 39=61.66 | 84,834 · 32=9330.45 39=5.18 |
| stat-many | 1024 | 4,371,771 | 2,242,243 · 39=158.09 | 2,822,381 · 39=143.77 | 201,615 · 39=17878.36 |
| read-many | 1024 | 14,651,176 | 10,542,572 | 3,628,947 | 3,662,028 |
| write-many | 1024 | 11,264,755 | 1,204,478 | 9,311,228 | 308,571 |
| open-one | 256 | 1,437,976 | 133,948 | 25,575 · 32=52282.67 39=10.25 | 180,027 · 32=4468.19 39=3.80 |
| stat-one | 1024 | 2,082,270 | 2,616,664 · 39=113.14 | 1,080,329 · 39=1051.93 | 172,631 · 39=15134.35 |
| read-one | 1024 | 8,339,917 | 762,053 | 2,688,746 | 204,359 |
| write-one | 1024 | 11,255,097 | 1,201,697 | 3,675,695 · 17=697.98 | 180,194 · 17=33022.18 |
| pipe | 1024 | 6,578,398 | 101,711 | 847,463 | 354,189 |
| unix | 1024 | 6,958,318 | 5,126,447 | 4,151,611 | 233,396 |
| udp | 1024 | 8,413,027 | 9,089,618 · 13=74.29 | 8,782,971 · 13=203.11 | 6,903,299 · 13=519.94 |
| tcp | 512 | 4,904,168 | 4,270,653 · 13=144.22 | 4,126,437 · 13=385.18 | 1,042,859 · 13=990.76 |
| futex | 1024 | 10,125,080 | 2,110,013 · 54=8.51 | 500,748 | 988,226 · 54=226.06 |
| timed-wait | 1024 | 9,219,245 | 63,195 | 525,841 · 54=2486.19 | 291,129 · 54=1054.14 |
| timer | 1024 | 23,970,599 | 12,059,828 · 10=63.75 | 3,025,468 · 10=500.91 | 3,501,833 |

## Decisions and checks

- In the baseline at eight workers, sharing a file writer cost 33,022
  ns/op at rank 17. Stat spent 15,134 to 17,878 ns/op at rank 39.
  Independent opens spent 9,330 ns/op at rank 32. The common namespace
  gate now lets a reader write only its own line. Writers and readers
  behind them take turns by ticket. The file writer still protects the
  whole write slice. The gate test queues writer, reader, writer behind
  an active reader and checks admission in that order.
- Eight anonymous pages previously needed eight pool and sixteen frame
  acquisitions just to commit. A full commit now needs one of each,
  including shared-page classification. Reserve, commit and ordinary
  retirement together take three of each. Validation adds one of each.
  The page-pool test asserts the acquisition counts over 1,024 batches
  on eight threads, checks partial commit, rollback and stale release,
  and reserves every frame after the race.
- Each CPU can remember eight free frame indexes and eight immutable
  archive page handles. These are hints. They reserve **zero frames**.
  The frame test fills hints from eight CPUs, allocates all 16,384
  frames as one 64 MiB run, races allocations against occupied hints
  and reinitializes to a single page. The archive test replaces a
  published entry beside readers, checks local reuse across replacement
  and rejects stale generations after release. Pool exhaustion can
  suppress shared publication without affecting ownership.
- Untimed futex completion used to take the deadline lock to remove
  nothing. The model checks zero such holds and two for an armed wait
  completed early. Unchanged minima need no store. Wait hash buckets,
  futex buckets, sequence counters and CPU wake counts occupy separate
  cache lines. Empty-bucket wakes still publish the ordered serial and
  synchronize with first insertion. The wait-hash test checks zero
  bucket holds there and one task acquisition per completion. For both
  channel wake and expiry, five parked tasks on one remote CPU generate
  one notification. Insert, detach, expiry, group freeze and requeue
  races check the ownership rules separately.

The eight-worker run still shows 10,790 ns/op at the BKL for fork and
exec, 8,676 ns/op at the page pool for mmap and munmap, and 7,737 ns/op
at the deadline lock for timed waits. Compared with the baseline, the
eight-worker rates fell for mmap, independent faults, both loopback
protocols, interval timers and slightly for futex. The two-worker
mmap baseline recorded no contended acquisition despite a 30-fold rate
drop from one worker. This is one reason to use the work checks as
regression tests and repeat timings under controlled scheduling.

## Remaining serialization and ownership

The BKL and signal gate still protect group lifetime and interval timer
state. Moving preparation out would need an independently pinned image
and a freeze and ownership recheck before commit. One mm still has one
translation writer. The frame bitmap and promise totals remain globally
serialized. The network service still owns the shared endpoint tables,
transfer buffers, connection deadlines and poller. Splitting by flow
requires a lifetime pin and ordered handoff of both endpoints and the
poller's ready list. A separate lock on each socket alone would leave
those updates racing.

| Parallel lane | Follow-up |
| --- | --- |
| pollpath | Separate installation and retirement from OFD reference traffic. Pin a generation while holding the files lock, batch last puts outside it and retain close versus pin tests. The global wake serial still orders EPOLLET edges across changing sets of channels. Replacing it needs wrap, collision and disappearing-channel tests. |
| aliasfix | Evaluate the existing opt-in RCU RAM directory index for warm retained lookups. Keep locked revalidation for rename, mount, symlink and inotify identity changes. |
| blockio | Separate independent device queues and clean cache hits from provider mutations. Release spin locks before I/O and revalidate ext4 pages after waits. |
| kgaps3 | Classify each new Linux wrapper by its actual pin and revalidation rules. Route unsafe cases to locked retry before side effects. |

## Exported layouts and guest checks

The module ABI number is unchanged. Rebuild matching consumers at merge.
The exported `smp::SharedGate` layout changes, including `fs::name_gate`
and `fs::VirtualFileSystem`. The SDK must select the same reader stride
and ticket operations even without `OK_ARCH_SMP_START`. `smp::PerCpuSequence`
changes alignment and size, affecting `BackendCapture` and
`VfsStatContinuation`. `memory::FrameAllocator` adds local indexes, affecting
`MemoryManager`. `sched::ThreadControlBlock` adds a task-owned bit and
`WaitHash` changes its buckets. Check containing PCB and thread storage,
`SchedulerState`, `BasicScheduler` and `Kernel` for layout changes.
`NativePagePool` gains a batch overload without new fields.
The runtime image cache and futex buckets are private.

The caller should build all ten profiles and check standalone boot and
matching OS SDK consumption. On x86_64, aarch64 and rv64, compare one,
two, four and eight CPUs with the same user workloads, fixed work per
worker and a forced-BKL control. Verify online CPU and dispatch counts,
real faults and shootdowns, fork and exec with live siblings, blocking
pair traffic, timer expiry, signal races, hotplug and RCU progress.
Repeat under 64 MiB pressure, checking promised faults, contiguous
allocations, stale handles, teardown balances and all lock and wake
diagnostics. Hosted runs provide no AP, IRQ, MMU, process isolation,
ELF execution or userland integration evidence.
