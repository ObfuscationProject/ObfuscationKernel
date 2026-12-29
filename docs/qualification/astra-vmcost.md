# Astra 5 memory mapping and bulk I/O

## Guest estimates

The starting medians come from `bench-turns1.md` for the one-CPU x86_64
release guest with RAM files. The unit is approximate guest instructions
per complete operation in `tests/linux/bench/bench.c`. The last column is
a planning estimate for this lane alone. Only a matched guest run can
measure the result.

| Operation | Starting median | Linux 6.12 | Estimated warm path |
| --- | ---: | ---: | ---: |
| thread_join | 182,701 | 94,710 | 170,000–179,000 |
| protect16 | 24,635 | 12,919 | 17,000–21,000 |
| map_unmap16 | 22,186 | 10,828 | 18,000–20,000 |
| pipe4k | 19,778 | 10,423 | 6,000–10,000 |
| map_unmap1 | 17,402 | 9,954 | 13,000–15,000 |
| pwrite4k | 9,661 | 5,743 | 5,000–7,000 |
| pread4k | 8,819 | 5,379 | 4,000–6,000 |
| signal_self | 8,421 | 4,395 | 8,000–8,300 |

## Work counts and assumptions

* **Thread creation and join.** Each full entry-stack check used 512
  strided pairs of word comparisons. The checker now derives the same
  32 words into a trusted 256-byte pattern and compares 16 contiguous
  blocks per guard. x86_64 uses repeated word comparisons. The scalar
  implementation remains available. All 8,192 guard bytes are checked
  and retirement still scrubs the entire 72 KiB slot. Allow roughly
  2,000–3,000 instructions saved per full check for loop control and
  addressing, assuming two checks for preparation and retirement, with
  additional savings possible from lease checks and stack mappings.
  The scheduler, clone, TLS, TID handling and futex handoff still cost
  time. Check the actual number of full checks and stack reuse in guest.
* **Protection.** The benchmark touches 16 pages before timing two
  permission changes. Each change keeps the mm gate and, for a single
  resident private run, one pool and one nested frame lock. The allocator
  checks all 16 tokens, reusing one range search while the indices stay
  in that range. A pair saves 30 searches, 96 scratch initializations and
  two empty module scans. Both 16-record rollback images remain.
  For already admitted x86_64 data pages the first pass verifies stable
  virtual and physical addresses and present R or RW access throughout.
  The second pass writes changed leaves. Across both calls there are
  still 64 record visits, 32 stores and two generation changes with root
  drains. The 32 prepare calls disappear. These calls shared a leaf
  cursor, so the saving is smaller than 32 full table walks. Withheld
  writes stay withheld. Frame replacement, deferred access, execute
  transitions and PROT_NONE retain the staged path. Check stale writes
  after downgrade, COW isolation and dirty tracking in guest.
* **Untouched anonymous mappings.** For a warm one-page or 16-page
  map/unmap pair the old scratch arrays default-initialized 96 records.
  The new path constructs only one or 16 and saves exactly that many
  on removal. No data frames are populated. The existing promise,
  admission, rollback, table allocation and refund rules still apply.
  No present leaf needs invalidating. With empty services, each module
  owner lookup skips 69 chunks and unmap skips 128 System V attachment
  slots under the existing locks. Removed pinned areas and segments
  pending final detach still count. The estimates allow about 10–20
  instructions per skipped module chunk, a few per attachment and
  several stores per unused record. Protection also saves the range
  searches and preparation checks above. Verify placement, quota,
  first-touch cost and table reuse with the guest's real directory.
* **Pipe round trip.** The immediate path stopped at 64 bytes. A ready
  plain pipe now admits up to one pipe capacity using a bounded scratch
  lease for the larger request. The model counts one full capture in
  eight calls, or eight with every buffer busy. Four payload copies
  remain per round trip to preserve atomic input and recoverable output.
  The estimate starts with the 3,883-instruction pipe1 median and adds
  about 2,048 repeated word moves plus buffer, split-page and occasional
  capture costs. Check actual return budgets, blocking, reader wakeup,
  broken pipes and fault recovery in guest.
* **Positioned RAM file I/O.** Writes and reads of regular RAM nodes
  with shared backing previously missed the immediate path. Each
  eight-call model now takes one capture and seven pinned calls. The
  pinned descriptor, writer claim for writes, normal POSIX checks,
  accounting and both staged payload copies remain. The estimates
  assume about 3,000–5,000 instructions saved per avoided capture with
  its dispatch work, discounted for the first call. This assumption
  uses only part of the pipe gap after subtracting payload copies.
  Unbacked RAM reads were already eligible. Verify the actual file
  provider, short writes, file position, alias visibility, seals and
  dirty data in guest. The pwrite portion of pwrite_fsync shares this
  path. No barrier or mapped-file implementation changed.
* **Self-signal.** The x86_64 pinned return used a separate register
  bank copy and copied the restored frame back. It now commits directly
  after wire reads, FP validation and PC and stack admission. This
  removes a 256-byte register copy and an 816-byte frame assignment.
  Allow a few hundred instructions depending on compiler lowering.
  With FP state the 440- and 512-byte writes and 312- and 512-byte
  reads remain. Verify real handler entry, edited context, FP/TLS,
  signal mask, altstack and bad-frame delivery in guest.

## Scope

Hosted coverage uses the entry stack, bytes, frame allocator, module
mapping, System V, space table, native VM, loop cost and x86_64 signal
frame and delivery models. It includes guard corruption at every byte,
stale and foreign tokens, late table refusal, both fork modes, reservation
refunds, buffer exhaustion and a second-page write fault. Hosted counts
cannot establish hardware invalidation, CPU isolation, trap delivery
or end-to-end timing.

The changes in `src/user/runtime/entry.cpp` are confined to transfer
buffer leasing, plain pipe admission and positioned file handling.
Module ABI 108 and exported object layouts are unchanged.
