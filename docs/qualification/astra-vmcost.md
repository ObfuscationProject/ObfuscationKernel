# Astra 5 memory mapping and bulk I/O

## Guest measurements and next estimates

Instructions per complete operation, one CPU, x86_64 release, RAM files.
The first two columns compare the joined batch 5 base in
`bench-batch5.md` with the measured memory lane in
`icount-1-224707/comparison.md`. Neither includes the concurrent scheduler
lane. Linux is the 6.12 comparison from the latter run. The programs are
in `tests/linux/bench/bench.c`. Numbers are rounded. The last column is
a forecast for the next guest run, based on the path counts below.

| Operation | Joined base | f5ac9a07 | Linux 6.12 | Expected warm |
| --- | ---: | ---: | ---: | ---: |
| thread_join | 245,068 | 237,822 | 94,725 | 200,000–222,000 |
| fork_wait | 332,073 | 322,796 | 209,735 | 290,000–315,000 |
| fork_dirty16 | 571,357 | 563,105 | 420,346 | 380,000–455,000 |
| map_unmap16 | 22,186 | 20,433 | 10,829 | 10,000–14,000 |
| map_unmap1 | 17,402 | 15,609 | 9,954 | 6,000–10,000 |
| protect16 | 24,635 | 17,525 | 12,919 | 8,000–12,000 |
| file_map_touch | 28,229 | 26,495 | 13,237 | 19,000–23,000 |
| signal_self | 8,411 | 8,428 | 4,395 | 7,900–8,400 |
| pread4k | 8,800 | 3,806 | 5,379 | 3,700–4,000 |
| pwrite4k | 9,642 | 4,688 | 5,743 | 4,500–4,900 |
| pipe4k | 19,753 | 6,081 | 10,423 | 5,900–6,400 |
| pwrite_fsync | 15,240 | 10,406 | 6,116 | 10,000–11,000 |

The guest gives whole operations. Attribution below uses the musl 1.2.5
sources, the measured kernel's disassembly, adjacent benchmark differences
and hosted event counts. Repeated x86 string operations are budgeted per
word, consistent with the roughly 8,200 instructions for a 64 KiB copy.
A pinned syscall saves an estimated 3,000–5,000 instructions, calibrated
against the positioned I/O changes. A fault that can skip a full scheduler
pass can save more. These estimates depend on peers, deadlines, the
return budget, actual mapping layout and available memory.

## Thread creation, exit and join

One warm musl create of an empty thread and a join includes the following.

* **User stack.** The default 128 KiB stack, TLS and TSD round to 33
  writable pages assuming TLS and TSD fit one page. Two guard pages give
  a 35-page PROT_NONE mmap, a 33-page mprotect, a top-page first write
  and a 35-page munmap. Forward population at the top has one page to
  fill. That leaves 34 promises to cancel, one frame to release and a
  resident translation to invalidate. Larger TLS or deeper user stacks
  change this count. The untouched pair costs about 26,500 by extrapolating
  15,609 + 34 × (20,433 − 15,609) / 15. Allow about 40,000–55,000 for
  the three calls together including the protection edit and mixed
  teardown, plus 10,000–16,000 for a fault and dispatch.
* **Kernel stack and thread storage.** A warm one-CPU pair already reuses
  one scrubbed run and one exited record in the process's first eight
  slots. Neither needs another frame allocation. Cold backing includes
  16 usable pages, two guard pages and the per-lease rows, plus registry
  growth at chunk boundaries. Retirement scrubs the entire run including
  the rows. With two row pages this is 10,240 word stores. The next lease
  writes 1,024 guard words. The row constructors in the measured
  kernel clear 426 origin, 140 VFS, 15 poll, 29 signal-wait and 385
  queue words before further per-owner resets. Previously origin
  preparation, signal-owner validation and stack release each compared
  1,024 words. Activation and deactivation also check both edges. Allow
  about 16,000–21,000 for these operations, row initialization and resets.
* **Context.** Clone stages and copies an 816-byte frame, including
  256 bytes of register slots and a 512-byte FP bank. It installs TLS,
  the inherited mask, a zero child return and a checked four-byte parent
  TID store. The measured build zeros and installs a 1,824-byte thread
  record and stages a 296-byte CPU context. These copies account for
  roughly 800 word iterations plus scalar setup. Allow 1,000–3,000
  before dispatch. Backend FP saves and restores also depend on the
  number of entries.
* **Handoff.** Four steady-state mask calls span parent and child.
  Join can wait on detach state and the thread-list lock. Exit wakes
  detach state, clears the TID word and wakes its futex. Scheduling
  decides which waits block. The TID store takes mm. Its wake resolves
  the shared-operation key under mm, walking records to the matching
  page even when the backing turns out to be private. Exit separately
  reviews futex, poll, pipe, file-lock, System V, message queue, PTY and
  child wait owners. Two measured mask pairs and one futex
  round trip give a proxy of about 34,000. That leaves roughly
  109,000–137,000 unattributed across musl, clone and exit dispatch,
  run-queue handoff, signal and wait-owner checks, TID publication,
  wait-link cancellation, deadline removal, queue updates and accounting.
  These proxies overlap. Separating those costs needs guest tracing.

Retirement now checks owner, inactive lease, generation, guards and top
once under the pool lock, detaches the lease, retires its signal queue
while its row is still present and then scrubs it. The hosted model
counts one full retirement check instead of two. The existing charged
spare drains on the last release. Per-CPU spares would retain up to
another run per CPU without a pressure drain or a one-CPU allocation
saving. Exited records remain process-owned until wait links, accounting
and directory identity are settled. They cannot migrate as clean CPU
cache entries. No additional cache was introduced.

The main projected saving comes from mapping and fault returns. Two
synthetic create-stack sequences of four entries use one capture in
the bounded model. A real clone, a runnable sibling and a blocking
join break that sequence. Verify actual stack lengths, fault count,
handoff and retirement in the guest.

## Fork and wait

* Parent and child retain separate directories. For each resident
  private page the fork path checks a frame token, adds a reference
  and copies a record and token. Private runs batch up to 64 references
  per pool and frame lock pair. Promises are charged separately. No
  private payload is copied merely to fork in COW mode. Writable parent
  leaves are withheld in one protection transaction with a generation
  change and root drain when needed. Existing withheld pages stay so.
* A child needs a process run, a stack lease, mapping metadata, three
  fixed x86_64 translation tables and one leaf table per occupied
  2 MiB region. The measured process block starts its fields at 27,584
  bytes. Just the request, lock-wait and signal-action rows add 36,352,
  3,072 and 8,568 bytes respectively. A run formerly repeated the
  address search and usage update per frame on allocation and searched
  again on release. The allocator now charges usage once per run,
  checks each live bit and physical range boundary on release and
  retains distinct generation tokens. The hosted 20-page example
  counts one usage update and one range lookup on return.
* The three fixed tables now use one zeroed allocation and one release
  when contiguous backing fits the identity window. Their 1,536 zero
  word stores remain. Fragmentation falls back to separate pages.
  Exit still retires the space and quiesces the root before freeing
  leaves, roots and page owners. Exact tokens, alias counts, pins,
  promises and failed-retirement quarantine retain their normal paths.
* The extra 16 byte stores cost 240,309 instructions above fork_wait,
  about 15,019 per page including fork and exit work. Payload alone
  is 16 × 512 word copies. Each child write still takes a real fault,
  one mm hold and lookup, a private ownership check, an allocation
  when shared, a remap and a reference drop after publication. An
  exclusive parent regains write access in place. Eligible x86_64
  faults now resume within the same bounded entry. With a simulated
  blocked parent and 16 traps the hosted loop takes one capture and
  one scheduler pick, retaining all 16 copies and generation advances.
  The estimate allows
  6,000–10,000 saved per avoided fault dispatch. Check actual parent
  and child faults, TLB generations, tagged and untagged execution,
  remote invalidation, memory pressure and exit accounting in guest.

## Mapping, files and signals

* **Anonymous mapping and protection.** A warm untouched pair still
  initializes and removes 16 records, charges and refunds 16 promises,
  populates zero frames and invalidates zero present leaves. The
  protection benchmark has 32 resident leaf edits across two changes
  and two generation changes with drains. Small plain mappings,
  readable or read/write protection and unmap can use the bounded
  x86_64 return with the original VM transactions. Four hosted map
  pairs use one capture instead of eight. A refused edit returns ENOMEM,
  refunds the promises and leaves the generation unchanged. Check first
  access, downgrade, withheld writes, placement and failed edits in guest.
* **Shared RAM file.** The benchmark maps one existing page, increments
  one byte and unmaps it. File admission stays under the kernel lock.
  An ordinary sole caller classifies and maps one pinned description
  instead of probing module, display and file with three pins. The
  unmap can finish on the pinned return. Four hosted pairs use five
  captures and four descriptor pins. A subsequent pread sees the
  four byte increments. Shared-file size, seals,
  mapping and alias references, visibility, teardown and the table
  drain stay in the original paths. Check concurrent truncate, dirty
  alias visibility and provider fallback in guest.
* **Self-signal.** The measured first change was within noise. Each
  operation still has kill and rt_sigreturn, 440 and 512 bytes out,
  312 and 512 bytes in, mask and alternate-stack handling and two
  PC and stack admissions. A pinned sole caller with empty queues and
  an unblocked ordinary handler can pass SI_USER directly under the
  signal gate, saving one shared enqueue, peek and consume. Realtime,
  alarm, competing work and waits retain queue handling. Four hosted
  pairs skip four queue round trips with all eight frame writes. The model
  checks sender identity, a user edit, FP and mask restore and refusal
  of a bad CS. Check actual delivery, nested signals and FP/TLS in guest.

Only the x86_64 Linux return path admits the additional operations.
It checks the active lease and stack, running owner, single caller,
live image, return work and budget. FP is spilled before VM work.
A completed operation is never redispatched when a post wins. File
faults, callback paths and noneligible traps retain normal dispatch.

## Transfer results and scope

The measured transfer improvements use bounded pipe scratch leases
and pinned positioned RAM I/O. The model gets one capture per eight
ready calls and eight with all pipe buffers busy. Four payload copies
remain per pipe round trip and two per positioned call. No new changes
to the transfer loops, fsync barrier, scheduler, futex or poll paths
are assumed. The shared edits in `src/user/runtime/entry.cpp` concern
mapping dispatch and fault return bookkeeping. Module ABI stays 108.

Hosted checks model state and count work. Hardware invalidation, actual
interrupt and user transitions and instruction totals need the user's
guest run.
