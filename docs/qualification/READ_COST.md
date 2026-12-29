# Cached scalar I/O on astra/4-readcost

## Scope and estimation

These are source estimates for a warm 4 KiB file page, one runnable
Linux thread on one x86_64 CPU, a release build, a writable ext4
write-back mount, no live file overlay and no pending return work.
The input and output pages are resident. Assume a short extent tree,
a warm inode, no new allocation on overwrite, no watch listeners and
no batch boundary during each scalar call. A barrier can end a batch.
The namespace case uses a short name, room in a linear directory and
an empty ordinary file. The caller supplied the baseline counts.

The trace apportions the old 11k total across the operations below.
The columns are rounded instruction budgets, with substantial uncertainty
per row. They count calls, hot branches, gate and reference operations,
bounded loops and repeated work. A 4 KiB transfer has 512 eight-byte
iterations. The table budgets about 540 instructions per transfer
including setup when repetitions are counted. An event that counts one
REP instruction instead will assign much less to those rows. The bulk
helper already uses `rep movsq` with a byte tail on x86_64. No instruction
counter or guest ran for this estimate.

## One pread64 from trap to return

| Step in execution order | Before | After |
| --- | ---: | ---: |
| x86_64 execution backend enters the kernel stack, saves the syscall frame and crosses the user and RCU boundary | 410 | 410 |
| `RepeatContext` classifies the Linux number, checks sole ownership, pending work, stack lease, clock and return budget | 520 | 520 |
| Decode register arguments, take the files lock and borrow the live descriptor. Previously the RAM-only attempt rejected ext4 here | 220 | 240 |
| Spill resident FP state. Previously leave the backend, capture the canonical frame, validate stack and owner again, prepare restart and continuation state | 1,160 | 95 |
| Previously route the captured Linux file call through the scheduler and descriptor dispatcher, test the provider and bind the operation | 780 | 80 |
| Previously repeat the descriptor lookup, decode the call again and prepare the POSIX binding. Shared callers can also need a counted pin | 500 | 0 |
| Previously build a scalar call inside the vector-capable request, retain its description and initialize slice and clock state. Now use the thread's idle slot and budget sample | 710 | 100 |
| Publish to stop and exec, take the request list lock, admit the owner and bind the sync ticket. A positioned read has no position or writer claim | 470 | 380 |
| Decode the signed offset, check the profile limit, seekability, read mode, special descriptor kinds and address bounds | 320 | 230 |
| Previously query full metadata for the directory check, entering and leaving ext4, looking up the inode and building attributes. Keep the type and allocation checks in the read | 1,420 | 125 |
| Enter mapped-file and provider gates, exclude reclaim, take the identity lock, verify liveness and begin operation undo | 680 | 690 |
| Resolve inode table group and record, check the transaction or metadata tag and verified mask, copy the record, check size and EOF | 520 | 520 |
| Binary search the node's sorted page index once, use the frame and within-page offset. A hit needs no data extent descent | 210 | 210 |
| Previously copy the cached data to a 4 KiB stack buffer | 540 | 0 |
| Check access-time policy and mapped view, notify for a successful nonempty transfer. The new path checks for a live overlay before admission | 240 | 235 |
| User access checks wait class, opens the translation window, samples space and leaf permissions, obtains the physical address and closes the window after the copy | 320 | 315 |
| Move bytes to user memory, now directly from the frame | 540 | 540 |
| Finish operation, check detached work and batch policy, publish report, allow reclaim and release gates. Previously this preceded the user copy | 475 | 475 |
| Drop request claims, release any references and reset state. Account the file call, encode the result and check return work, stack and user return state | 965 | 345 |
| **Approximate total** | **11,000** | **5,510** |

The largest estimated saving is avoiding the failed immediate call's
second dispatch, canonical capture and generic continuation lifecycle.
The second provider admission and redundant copy account for much of
the rest. The old staging array was uninitialized. Its cost was the
payload move, not a mandatory 4 KiB clear. The x86_64 copy already did
one translation per touched user page for this size. It did no per-word
permission checks. A split range samples both leaves before the first
store. The storage page stays stable under the provider gate, so the
copy needs no extra per-page reference pair.

The relevant sources are `src/arch/x86_64/execution.cpp`,
`src/user/native_shared_capture.hpp`, `src/user/runtime/{smp,entry}.cpp`,
`src/user/runtime/file_io.hpp`, `include/ok/user/{linux_file_io,uaccess}.hpp`,
`src/posix/fd.cpp`, `src/fs/{ext4_fs,ext4_page_cache,page_cache}.cpp`
and `src/user/runtime/mapped_pages.inc`.

## Estimates for the other operations

| Operation | Caller baseline | Estimated after | Caller Linux |
| --- | ---: | ---: | ---: |
| Cached 4 KiB pread | 11,007 | 5,000–6,500 | 5,379 |
| Cached 4 KiB pwrite | 11,736 | 6,000–8,000 | 5,743 |
| Incremental fsync after that write, by subtraction | 6,155 | 2,500–4,500 | 372 |
| 4 KiB pwrite and fsync | 17,891 | 8,500–12,500 | 6,115 |
| Create and unlink | 90,429 | 35,000–60,000 | 27,233 |

* **Write.** The common entry and return savings also apply here.
  Retain the counted pin, claim the writer key, sample append under
  the position lock and hold the file writer gate. Reserve credits once
  for the page, check its block mappings, copy from user memory and use
  the same frame descriptor to set dirty and clear submitted. This
  avoids a search for the next dirty page through the clean suffix and
  another index search for marking. Patch a staged inode record directly.
  Accepting a page immediately checkpoints undo, so there is no useful
  preimage to copy for that final patch. Timestamp work still applies.
* **Barrier.** A pure overwrite cannot need the fresh-block pass.
  The old two walks could each visit all 160 initial node slots and
  classify the same page. Stop the remaining walk at the last dirty
  page. Single submissions borrow the frozen dirty frame or transaction
  image. Magic escaping and tagged queue coalescing require separate
  copies. Delayed allocation also requires the fresh-block pass. Preserve
  ordered data, log, commit, home and empty-log ordering. A true
  device flush, checksum work or an asynchronous wait can dominate.
  The difference of two benchmark totals is only a proxy for fsync.
* **Namespace.** The old create did a duplicate walk, a legacy
  placement scan and a durable insertion scan. The old unlink searched
  again, reloaded the block and walked to the predecessor. Keep the
  verified image and offsets under the provider gate. Reuse the victim
  inode for orphan removal. Repeated metadata edits also copied whole
  table blocks, scanned 63 clean tags per invalidation and saved undo
  images byte by byte. A single scalar 4 KiB loop at four instructions
  per byte costs about 16k instructions. The compiler's actual lowering,
  number of pre-existing batch images and commit cadence make this the
  least certain estimate. Bitmap, group, link, orphan, checksum and
  publication work remains.

## Boundaries and checks

The direct attempt cannot call the fault resolver while holding the
provider gates. A refusal releases them before ordinary user access
tries a staged copy. A failed multi-page copy retries one user page at
a time. A short staged write that owns a pending
checkpoint completes at its accepted prefix. Only an admission refusal
can restart from scratch. The mapped overlay, append and non-cache
fallbacks are described in [filesystem](../modules/filesystem.md).
Shared callers still use captured dispatch. Cold fills, split file pages,
maintained timestamps, checksum-heavy transactions, contention, signals
and device waits can exceed the budgets above.

Hosted checks use pointer identity and copy counts in
`split_file_io_tests.cpp`, prefix equivalence in
`linux_file_io_equivalence_tests.cpp` and directory and write-back
counters in `ext4_path_walks.hpp`. In the guest, measure a warmed
single-CPU release run with the same PMU event, image, mount options,
batch size and barrier policy as the baseline. Separate aligned and
split user buffers, test COW and inaccessible second pages, race against
descriptor writes and shared mappings, and check crash replay at the
existing flush boundaries. Hosted execution cannot establish those
hardware or durability results.
