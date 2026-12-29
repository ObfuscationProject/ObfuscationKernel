# SMP throughput and lock waits

This is a hosted work-count and contention model for `astra/4-smpscale`.
The follow-up measures the committed first step and the changes below
with pinned workers. Look at the count columns first. Scheduling delays
on this shared host remain visible even in the medians. These are models
of the work done inside the kernel, without guest execution.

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
| mmap and munmap | Free single-threaded anonymous changes. Siblings or file mappings require 10. mm 22 protects records and retirement. File mappings can also require mapped_file 18, shm 21, shared_files 66, a provider and the cache. Local promise exchanges take 75. Refills and pressure visits take 70 then 74 and, as needed, 75. | In a separate mm per worker, reserve eight pages, add and check one area, clear the map and cancel. No populated unmap or file I/O. |
| Fork and exec in different processes | Process publication and group transitions use 10 and signal 12. The [transaction boundaries](../modules/locking.md#process-transactions) allow selected owners to drop both for private copies, image construction and retirement. Fork visits files 30 and ofd_table 32, task_table 46, task 52 and run_queue 56. The VM and loader also use mm, mapping, frame and archive paths. Exec freezes siblings before replacing state. | One active parent per worker. Under the BKL and a rank-12 serving gate, fork, replace the empty image, exit and reap via the scheduler. The empty snapshot stays locked. A step pin defers PCB destruction. No ELF load, VM copy or group stop. |
| Open and stat | Free for ordinary RAM files. Namespace 14 protects mount crossing. Name mutations also take ram_names 15. Default RAM walks take ram_topology 39 and node locks. The optional immutable directory index can bypass 39 for a retained hit. Descriptor installation and final release visit 30 and 32. | Open and close an existing file through PosixService, or call VFS stat. One existing RAM file per worker or a single common file. No creation, path copying from userspace or disk. |
| Read and write | Concurrent regular scalar I/O can run free even with siblings. Other nodes, continuations and multi-threaded vector I/O can fall back to 10. Pin via 30 and, for shared references, 32. Offset access uses ofd_position 16. Writers serialize by file at 17. Mapped or persistent I/O can add 18, fs_provider 19 and block_request 20. | PosixService pread or pwrite of 64 bytes at offset zero. One stable description per worker. Same-file workers share the node. No implicit offset change. |
| Pipe and UNIX stream pairs | Free common path. Pin under 30. Shared references, rights, endpoint lifetime and capacity use 32. Each ring has pipe 34 and can allocate via 70 and 74. After ring commit, publish wakes via wait_hash 50, task 52 and possibly 56. | Per worker, pin the two descriptions, send 64 bytes through its own pipe or socketpair and read and compare the peer bytes. No rights or blocked peer. |
| UDP and TCP loopback pairs | Eligible Linux transfers take shared admission at 13, one receiver or TCP pair at 14 and, on allocation or a changed TCP work projection, 15. Exclusive admission covers lifetime, wait records and device service. Ethernet backlog uses net_stack 38. Blocking TCP takes signal 12 first. | Each worker sends and checks 64 bytes between its own endpoints in one shared admission. The control held exclusive service. No NIC, user copy, channel wake or runtime poller. |
| Futex wait and wake | Free. For shared words, VM validation and pinning precede bucket entry. Bucket 42 protects compare and FIFO insertion, with 43 for a second bucket in index order. Task 52 claims the ticket, 54 handles a timeout and 56 places a parked waiter. | Register under a private bucket per worker, link, unlink under a second hold, complete, notify and resume. No user-word comparison, actual switch or signal. |
| Timed wait and timers | Sleep and timed futex waits can run free. Arming takes 52 then deadline 54. Expiry detaches keys before claiming tasks. Local interval and POSIX calls take shared signal admission at 12, timer_owner 13, optional index 53 and timer_queue 55. Signal delivery takes exclusive 12. | Timed wait arms, completes early and resumes. Timer holds an owner row, sets an interval timer and process key, expires at a synthetic time and clears the key. The control held 10 and a serving gate at 12. No IRQ or signal delivery. |

The service and table calls are in `src/sched/{scheduler,descriptions}.cpp`,
`src/posix/fd.cpp`, `src/fs/vfs.cpp`, `src/net/native_udp.cpp` and
`include/ok/net/tcp_endpoints.hpp`. Runtime wrappers can incur additional
work and locking. The paired tests measure independent pairs concurrently,
with both ends driven by the same worker. Waiter-versus-waker interleavings
are covered separately by the race models.

## Reading the measurements

Run `nice -n 10 python3 scripts/test_smp_scaling.py` with a writable
`TMPDIR`. The runner builds the C++23 model at -O2 with x86_64 hosted
CPU identity, real kernel locks and rank checks. It runs five processes.
Each thread pins itself to a distinct logical CPU in the allowed set and
checks its placement before the start barrier. This requires at least eight
allowed CPUs. It does not reserve those CPUs. The elapsed interval ends at
the last completion and excludes setup and teardown.

Each numeric column is a worker count. Cells give **operations/s ·
acquisitions/waits/shared writes per operation**. Each additional
`rank=ns` is aggregate wait time at that rank divided by completed
operations. Values are independent medians over the five runs. A missing
rank has zero median wait. Rounding can show 0.000 for rare waits.
The model counts blocking wait episodes including time descheduled,
excludes failed tries and unranked locks, checks all work and rejects
rank violations. The [rank table](../modules/locking.md) distinguishes
aliases by path. For example 13 is network admission or a timer row,
14 is a socket owner or namespace, and 15 is network publication or names.

Writes are instrumented stores and read-modify-writes to selected shared
synchronization words, not hardware coherence events. Count the flag and
owner on lock and unlock for ranks 10, 15, 32, 39, 46, 53, 54, 70 and 74,
ticket and owner changes for exclusive service, channel serial and bucket
publication, changed global deadline minima and TCP dirty postings. The
new process queue also counts a post to CPU 0 for an earlier timer. The
control predates that additional counter. Excluded are per-owner and
per-CPU words, data copies, other atomics, IPIs and device work. In
particular, the socket rows stop before the runtime scheduler wake. A
zero in this column only describes the instrumented sites.

### Pinned control before this follow-up

| Operation | Per worker | 1 | 2 | 4 | 8 |
| --- | ---: | ---: | ---: | ---: | ---: |
| fork+exec | 64 | 562,796 · 39.00/0.000/70.00 | 416,117 · 39.00/0.016/70.00 10=1623.9 | 497,328 · 39.00/0.020/70.00 10=3198.2 | 417,807 · 39.00/0.068/70.00 10=9788.2 |
| mmap+munmap | 1024 | 12,085,305 · 5.00/0.000/16.00 | 4,969,800 · 5.00/0.335/16.00 70=163.9 | 2,220,667 · 5.00/1.397/16.00 70=1126.0 | 1,633,577 · 5.00/1.453/16.00 70=3522.0 |
| fault-many-mm | 256 | 2,067,584 · 9.00/0.000/32.00 | 1,703,073 · 9.00/0.625/32.00 70=248.6 | 1,183,023 · 9.00/1.254/32.00 70=1977.0 | 770,452 · 9.00/1.729/32.00 70=7399.1 |
| fault-one-mm | 256 | 2,605,784 · 9.00/0.000/32.00 | 2,823,348 · 9.00/0.002/32.00 22=191.5 | 1,508,042 · 9.00/0.006/32.00 22=866.9 | 1,410,014 · 9.00/0.199/32.00 22=2664.6 |
| open-many | 256 | 1,680,672 · 14.00/0.000/40.00 | 1,148,775 · 14.00/2.035/40.00 32=384.8 39=0.5 | 754,850 · 14.00/3.731/40.00 32=2856.4 39=5.8 | 492,529 · 14.00/4.411/40.00 32=11613.1 39=23.4 |
| stat-many | 1024 | 5,601,352 · 3.00/0.000/8.00 | 2,710,684 · 3.00/0.491/8.00 39=70.8 | 1,998,703 · 3.00/1.490/8.00 39=917.0 | 1,412,451 · 3.00/1.676/8.00 39=3911.7 |
| read-many | 1024 | 13,869,325 · 2.00/0.000/0.00 | 13,236,216 · 2.00/0.000/0.00 | 20,516,930 · 2.00/0.000/0.00 | 33,324,926 · 2.00/0.000/0.00 |
| write-many | 1024 | 11,030,441 · 3.00/0.000/0.00 | 11,143,698 · 3.00/0.000/0.00 | 13,847,428 · 3.00/0.000/0.00 | 21,052,794 · 3.00/0.000/0.00 |
| open-one | 256 | 2,240,955 · 14.00/0.000/40.00 | 1,173,467 · 14.00/1.703/40.00 32=357.0 39=0.2 | 748,703 · 14.00/3.522/40.00 32=2842.1 39=8.9 | 496,789 · 14.00/4.264/40.00 32=11618.8 39=4.5 |
| stat-one | 1024 | 5,570,606 · 3.00/0.000/8.00 | 2,525,464 · 3.00/0.535/8.00 39=71.7 | 1,758,832 · 3.00/1.576/8.00 39=1045.4 | 1,480,248 · 3.00/1.619/8.00 39=3729.5 |
| read-one | 1024 | 12,985,860 · 2.00/0.000/0.00 | 10,519,557 · 2.00/0.000/0.00 | 3,992,755 · 2.00/0.000/0.00 | 3,188,925 · 2.00/0.000/0.00 |
| write-one | 1024 | 10,978,761 · 3.00/0.000/0.00 | 5,098,434 · 3.00/0.856/0.00 17=167.0 | 4,009,762 · 3.00/0.804/0.00 17=594.6 | 2,840,934 · 3.00/0.935/0.00 17=1981.1 |
| pipe | 1024 | 9,088,247 · 4.00/0.000/4.00 | 5,371,212 · 4.00/0.000/4.00 | 5,343,143 · 4.00/0.000/4.00 | 8,320,240 · 4.00/0.000/4.00 |
| unix | 1024 | 9,319,088 · 4.00/0.000/4.00 | 5,285,570 · 4.00/0.000/4.00 | 6,466,228 · 4.00/0.000/4.00 | 9,726,929 · 4.00/0.000/4.00 |
| udp | 1024 | 16,978,942 · 1.00/0.000/4.00 | 11,553,259 · 1.00/0.001/4.00 13=53.4 | 9,589,003 · 1.00/0.003/4.00 13=178.4 | 7,635,559 · 1.00/0.002/4.00 13=574.2 |
| tcp | 512 | 5,526,949 · 1.00/0.000/4.00 | 4,576,393 · 1.00/0.001/4.00 13=126.1 | 4,568,706 · 1.00/0.003/4.00 13=363.4 | 4,329,315 · 1.00/0.004/4.00 13=840.0 |
| futex | 1024 | 11,261,905 · 7.00/0.000/0.00 | 8,455,647 · 7.00/0.000/0.00 | 8,470,861 · 7.00/0.000/0.00 | 16,301,644 · 7.00/0.000/0.00 |
| timed-wait | 1024 | 9,395,616 · 8.00/0.000/10.00 | 3,340,145 · 8.00/0.899/9.61 54=124.6 | 2,070,879 · 8.00/1.303/9.05 54=1145.6 | 1,198,494 · 8.00/1.526/8.39 54=4711.9 |
| timer | 1024 | 21,930,482 · 4.00/0.000/18.00 | 8,911,516 · 4.00/0.002/18.00 10=90.7 | 6,409,965 · 4.00/0.004/18.00 10=305.7 | 4,327,516 · 4.00/0.006/18.00 10=1096.0 |

### Pinned result

| Operation | Per worker | 1 | 2 | 4 | 8 |
| --- | ---: | ---: | ---: | ---: | ---: |
| fork+exec | 64 | 509,656 · 41.00/0.000/62.00 | 400,338 · 41.00/0.992/62.00 10=2400.0 | 293,336 · 41.00/0.969/62.00 10=9721.7 | 306,211 · 41.00/0.982/62.00 10=18922.6 |
| mmap+munmap | 1024 | 15,168,797 · 3.00/0.000/0.02 | 16,843,767 · 3.00/0.000/0.01 | 22,913,532 · 3.00/0.000/0.01 70=0.1 | 41,887,601 · 3.00/0.001/0.01 70=0.6 |
| fault-many-mm | 256 | 2,579,397 · 9.06/0.000/31.98 | 1,504,100 · 9.00/0.658/32.00 70=279.3 | 949,765 · 9.00/1.633/32.00 70=2280.4 | 708,403 · 9.00/1.872/32.00 70=7933.5 |
| fault-one-mm | 256 | 1,281,236 · 9.00/0.000/32.00 | 1,716,030 · 9.00/0.002/32.00 22=207.1 | 1,669,057 · 9.00/0.016/32.00 22=971.5 | 1,385,350 · 9.00/0.127/32.00 22=2767.0 |
| open-many | 256 | 1,652,466 · 14.00/0.000/40.00 | 1,184,724 · 14.00/1.809/40.00 32=356.6 39=0.8 | 737,148 · 14.00/3.525/40.00 32=3025.5 39=8.5 | 413,250 · 14.00/4.537/40.00 32=14789.8 39=5.0 |
| stat-many | 1024 | 6,093,533 · 3.00/0.000/8.00 | 2,473,045 · 3.00/0.767/8.00 39=110.1 | 2,006,398 · 3.00/1.445/8.00 39=910.9 | 1,336,088 · 3.00/1.569/8.00 39=4359.6 |
| read-many | 1024 | 14,662,505 · 2.00/0.000/0.00 | 13,485,750 · 2.00/0.000/0.00 | 20,947,121 · 2.00/0.000/0.00 | 35,009,295 · 2.00/0.000/0.00 |
| write-many | 1024 | 10,983,942 · 3.00/0.000/0.00 | 11,414,431 · 3.00/0.000/0.00 | 12,786,774 · 3.00/0.000/0.00 | 22,867,926 · 3.00/0.000/0.00 |
| open-one | 256 | 2,150,122 · 14.00/0.000/40.00 | 1,161,332 · 14.00/1.756/40.00 32=338.9 39=0.9 | 665,240 · 14.00/3.916/40.00 32=3350.3 39=10.1 | 438,555 · 14.00/4.466/40.00 32=12506.3 39=4.7 |
| stat-one | 1024 | 5,749,321 · 3.00/0.000/8.00 | 2,474,844 · 3.00/0.539/8.00 39=67.3 | 1,865,004 · 3.00/1.514/8.00 39=932.0 | 1,377,402 · 3.00/1.639/8.00 39=4286.5 |
| read-one | 1024 | 13,910,586 · 2.00/0.000/0.00 | 10,229,975 · 2.00/0.000/0.00 | 5,390,197 · 2.00/0.000/0.00 | 2,812,211 · 2.00/0.000/0.00 |
| write-one | 1024 | 10,625,934 · 3.00/0.000/0.00 | 5,201,177 · 3.00/0.922/0.00 17=165.2 | 4,749,492 · 3.00/0.881/0.00 17=547.3 | 2,833,786 · 3.00/0.937/0.00 17=1984.6 |
| pipe | 1024 | 7,733,672 · 4.00/0.000/4.00 | 5,644,330 · 4.00/0.000/4.00 | 5,325,775 · 4.00/0.000/4.00 | 8,258,406 · 4.00/0.000/4.00 |
| unix | 1024 | 9,281,163 · 4.00/0.000/4.00 | 5,431,669 · 4.00/0.000/4.00 | 6,224,716 · 4.00/0.000/4.00 | 9,771,214 · 4.00/0.000/4.00 |
| udp | 1024 | 15,801,006 · 3.00/0.000/0.00 | 12,049,256 · 3.00/0.000/0.00 | 15,826,221 · 3.00/0.000/0.00 | 29,389,922 · 3.00/0.000/0.00 15=0.0 |
| tcp | 512 | 6,583,685 · 3.00/0.000/0.00 | 6,103,049 · 3.00/0.000/0.00 | 10,433,808 · 3.00/0.000/0.00 | 14,170,019 · 3.00/0.000/0.00 |
| futex | 1024 | 11,326,055 · 7.00/0.000/0.00 | 8,076,856 · 7.00/0.000/0.00 | 8,272,207 · 7.00/0.000/0.00 | 15,866,898 · 7.00/0.000/0.00 |
| timed-wait | 1024 | 9,553,576 · 8.00/0.000/10.00 | 3,536,003 · 8.00/0.860/9.52 54=139.0 | 1,972,868 · 8.00/1.386/9.00 54=1154.2 | 1,306,250 · 8.00/1.617/8.51 54=4220.1 |
| timer | 1024 | 22,167,861 · 4.00/0.000/1.00 | 5,817,289 · 4.00/0.000/0.72 | 7,477,632 · 4.00/0.000/0.43 | 9,274,312 · 4.00/0.000/0.23 |

## Decisions and checks

The largest eight-worker improvement was reserve/map/unmap, from
1.63 to 41.89 million operations/s. TCP went from 4.33 to 14.17 million
and UDP from 7.64 to 29.39 million. Both add two owner holds per exchange
and remove the steady-state exclusive ticket. Timer throughput went
from 4.33 to 9.27 million at eight workers but fell from 8.91 to 5.82
million at two. It remains below its single-worker rate. An earlier
deadline can still interrupt CPU 0 and reads all queue heads.

Empty fork/replace/exit/reap dropped from 418,000 to 306,000 operations/s
at eight workers. Its deferred pin costs two additional task acquisitions.
The gain is later final destruction outside the BKL when no reader remains.
That trade-off needs guest measurement with populated images. The new
code keeps empty fork snapshots in the admission section. The BKL still
accounts for 18,923 ns/op at eight workers in that row.

Both fault rows, open, stat, same-file reads and futex also ran slower
at eight workers. The independent read and write controls ran faster.
The first step's work reductions below still apply. No first-step change
was isolated that reduced throughput without saving work elsewhere, so
none was reverted. Pinning did not eliminate host scheduling effects.
For example, a preceding run of the unchanged independent read model
gave 0.23 million operations/s at eight workers with zero measured waits.
Each row reports five runs without filtering. The TCP row alone was
remeasured after the close and reset checks changed, using the same
pinned worker loop and sample counts.

- The common namespace gate lets a reader write only its own line.
  Writers and readers behind them take turns by ticket. The file writer still protects the
  whole write slice. The gate test queues writer, reader, writer behind
  an active reader and checks admission in that order.
- Eight anonymous pages previously needed eight pool and sixteen frame
  acquisitions just to commit. A full commit now needs one of each,
  including shared-page classification. With no cached credits, reserve,
  commit and ordinary retirement together take three of each. Validation
  adds one of each.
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
- A warmed eight-page reserve/cancel now uses only the credit row.
  At eight workers the control took five locks and wrote 16 shared
  words per operation. The private mm counts toward acquisitions.
  The new model checks at most two pool and frame holds per
  worker for the whole run. Pressure tests recall live credits, commit
  after migration and allocate the full 16,384-frame extent.
- The network model requires two socket holds per pair exchange and one
  admission. The old exclusive gate needed fewer acquisitions. Four
  simultaneous copy callbacks and a refused poller check actual overlap.
  The TCP runtime model also checks the copy callback under shared
  admission, a full window reopening with a parked writer, stale
  descriptors and the ordering of reset and payload.
  Timer work requires two queue holds and zero BKL or thread deadline
  holds. A separate model checks two owners across migration. The Linux
  timer model exercises expiry on a second CPU and signal accounting.
- The process model intentionally exercises the short locked path. A
  separate interleaving stops a nonempty fork after reservation while
  another CPU closes the job. Exit tests pin a reader through reap, race
  adoption and kill with descriptor retirement, and check that only the
  new parent consumes status. The exec eviction model drives the actual
  sibling freeze and mock trap paths. A second CPU reads the kernel
  /proc source during the unpublished load, requests a kill, reads
  again during file and VM retirement and checks the zombie and reap.

## Remaining serialization and ownership

See the [BKL section inventory](../modules/locking.md#process-transactions).
The table does not time loader I/O or page-table teardown. One mm still
has one translation writer. A waiter with queue records still needs
exclusive network service. Sending a timer signal still takes exclusive
signal admission, and CPU 0 serves parked owners. The global frame bitmap
and the task and OFD tables remain shared.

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
This follow-up adds credit rows to `memory::FrameAllocator`, credit
accounting to `user::native::NativePagePool`, and process deadline queues
to `sched::SchedulerState`. Recheck `MemoryManager` and `BasicScheduler`.
The UDP socket rows in `net::NativeUdpService` and the TCP table in
`net::tcp::EndpointTable` change, including `NativeTcpStreamService` and
the containing `Kernel`. The inline `net::service_gate` changes type to
`ServiceDomain`. Its signal counterpart and runtime timer rows, the
image cache and futex buckets are private. No module ABI number changed.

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
