# Astra 4 · Memory faults and process lifetime

## What to measure

The acceptance test is the caller's one-CPU x86_64 release guest. For each
operation divide the kernel guest's median instructions per operation by
the matched Linux 6.12 median. The target is at most 1.30 for each row.
Keep the programs, backing provider, input sizes, warm-up, icount settings
and timed operation counts the same.

The [old comparison](../PERFORMANCE_VS_LINUX.md) at `968292c4` ranks
untouched map pairs and protection changes among the largest gaps.
Writing all 16 pages was already cheaper there. Optimizing admission by
moving all of its cost to 16 separate faults would risk losing that result.
The caller's more recent `fork_exec_wait` pair, 520,759 / 445,942, is about
1.17. That pair predates this change. No new guest ratios are available.

## Paths and work bounds

### First touch and file pages

After the backend closes the user window, the trap handler takes the
owner's mm gate and searches the ordered records once. A normal demand
fault or withheld write uses that index through publication. A missing
record may refer to a module or stack growth. A revoked page may need
the file provider. Those paths leave mm, observe the existing lock order
and recheck the mapping. A denied access still faults. A sibling that
met a temporary hole may retry after a translation sequence change.
A rejected saved PC still requires the executable-address check.

* **Anonymous first touch** uses up to 16 consecutive, already charged
  reservations with identical mode. This covers the forward
  `map_touch16` loop in one update instead of two groups of eight.
  A hole, resident page or different protection ends the group.
  If unused user quota or unpromised physical pages fall below the
  candidate count, the pool converts just one promise. The bound is
  a workload choice. A random touch can do up to 15 extra page clears.
  A kernel copy stays within its checked transfer.
* **Accounting** converts one physical promise and one user reservation
  per frame. The allocator creates the fresh descriptor and generation
  under the same frame lock that installs the native kind and first
  reference. Contiguous physical runs are zeroed outside both allocator
  locks. A failed table edit restores the old slice and the promises.
  No extra virtual allowance or physical promises are issued for lookahead.
* **Archive text** uses the existing 16-page window within one area and
  contiguous file bytes. Up to eight earlier pages may be hits. On a
  miss at most four pages need copying. A warm hit retains an exact
  generation-checked prefix in one visit. If a stale entry interrupts it
  before the fault, the temporary references are dropped and the required
  page is handled independently. The cache owns no frame. Hits refund
  promises only after publication.
* **Mutable private snapshots** fill unpublished pages without a preliminary
  clear of file bytes. Short reads must complete, EOF padding is zero and
  pages beyond EOF retain their previous access rules. Private shared-file
  snapshots read directly into their destinations.
* **Shared file stores** mark the attached page dirty before granting
  write access. Owner lookup uses a bucket and exact process identity.
  Free slots are recycled and a back link avoids walking all aliases on
  detach. The successor survives detach for an in-flight walk. The existing
  1,024 per-process and 4,096 global alias bounds remain. Restore of an
  existing disk token or retained private snapshot changes one record.
  A named alias already discharged during truncate must be acquired again.
  Provider reads, write-back, ext4 and page-cache policy are unchanged.

### Mapping and translation changes

`map_unmap1` and `map_unmap16` can edit reservations without temporary
pool pages in existing capacity. First fit starts at the first area that
can intersect the search. A bounded anonymous edit, private `protect16`,
native unmap or single-page replacement computes only the middle and
two boundary fragments. It reserves any extra area storage before the
backend operation. A refusal leaves the old areas intact. Equal-size
changes leave the suffix alone. Ordered suffix movement on insertion and
deletion, capacity growth, mixed module edits and larger replacements
remain. Populated unmap still reserves recovery storage for exact owners.
`malloc64` also includes the caller's libc allocator.

All ten profiles combine order and architecture admission checks in one
pass over a new space. i386, x86_64, AArch64 and RV64 open each 512-entry
leaf once during construction. The six hardware table backends cache the
last leaf for live edits. Deferred records still obtain missing levels at
admission. An empty leaf survives unmap until space retirement.

The hosted 16-record edit within 2,048 records counts 16 visits to admit
cold reservations, 32 to populate them, 32 for a present permission change
and 16 to remove present leaves. These counts cover the change iterator,
excluding boundary validation. A pure removal needs no allocation pass.
Frame changes and W^X switches clear and drain before installation. A
same-frame write-to-execute switch on RV64 retains its extra writer drain.

On x86_64, an empty entry supplies no cached translation. The generation
change and root drain on revocation cover the old mapping. Making a
previously absent leaf present needs no second generation change. AArch64
retains break-before-make and executable synchronization. RV64 retains
installation fences and generation changes. On all three SMP profiles,
retiring the slot excludes new entrants before draining old windows.
A retired ID cannot be selected again and reassignment still invalidates
the hardware tag. i386 keeps its CR3 reload. The single-context backends
avoid discarding an unrelated cached handle on update or teardown.
Device eviction can affect a different handle and remains conservative.

### Fork, exit, thread join and exec

* **Fork and `fork_dirty16`** retain exact private tokens in runs and
  withhold parent writes before publication. A single write checks the
  token and private classification together. An exclusive anonymous
  frame is reused. A shared private frame or immutable image needs a copy.
  Fork has promised no extra frames for neighbouring dirty pages, so user
  writes can still cause 16 separate COW faults. A checked kernel write
  can resolve up to 16 adjacent withheld pages together, stopping at a hole.
* **Unmap and exit** check the exact tokens before the table can go away.
  Runs of up to 64 ordinary references retire after the drain. Pins,
  pending releases, file aliases and a refused release retain their
  existing ownership rules. A failed batch records its consumed prefix.
  Successful teardown skips writing a per-page retry log. Exit still
  pays for descriptor close, robust lists, signal state, waits and reaping.
* **Thread creation and exit** derive 32 guard words and expand their
  256-byte period across both guards. The same checked inactive lease
  prepares origin and VFS records with no intervening handoff. Both
  tables keep their independent refusal checks. The model counts one
  full validation at preparation and one at retirement. The complete
  backing is scrubbed on retirement, including on the warm reuse path.
  Scheduler work, TLS, TID stores and futex wakeups remain in `thread_join`.
* **Exec** retains ELF, interpreter, TLS, limit and sibling preflights.
  Argument, environment and auxiliary-vector writes index the resident
  stack suffix directly, checking bounds, address, frame and write access.
  The old and new images coexist through commit. The small static and
  dynamic fixtures clear 4,096 stack bytes and read 528 and 1,056 image
  bytes respectively. Their fork uses two private retain batches and one
  parent protect. Exit validates three or five tokens in two batches.

## Locks and exported interfaces

No lock was added, split or reordered. The changes to hold counts are
limited to the following paths.

* Ordinary faults share one mm hold across classification and resolution.
  Provider work still follows the provider-before-mm order.
* A warm text window takes the image lock once, then the page-pool and
  frame locks. Private frame inspection, promised commit and ordinary
  retirement use one pool hold and one nested frame hold per group.
  Object-run registration and release also reuse frame holds. Reclaim
  runs outside the frame lock. Memory clears and copies run outside both.
* The existing mapped-file alias lock protects the bucket chains, free
  lists and links. Fewer tag changes avoid the corresponding space lock
  acquisitions. Combined image preparation removes one stack-pool
  validation under the existing kernel lock.

No existing exported object, descriptor, mapping, lease, handle or vtable
changes layout. Exported headers gain inline helpers, a leaf cursor,
a commit limit and private locked helpers. Hosted counters are static
or test-only. The extra owner and alias links are private runtime storage.
The module ABI number is unchanged.

## Coverage and remaining checks

The x86_64 hosted checks use the native VM in both fork modes, a real
loader with mock translations, stack and page-pool lock models, the
table update model and simulated tags. They exercise low memory, stale
tokens, rollback, alias limits, dirtying, release refusal, canary damage,
sibling retirement and tag reuse. They cannot establish trap delivery,
isolation, executable cache coherence, shootdowns, hardware SMP or timing.

Build all ten profiles, boot standalone kernels and consume the matching
release SDKs from ObfuscationOS. In guests exercise cold and warm faults,
leaf boundaries, tagged and untagged switches, repeated slot reuse,
truncate/regrowth, pinned teardown and W^X transitions. Race a sibling's
access against replacement and exit on SMP. Verify no stale access or
execution and balanced frame and alias ledgers. Run the ten benchmark
rows individually, with the one-CPU comparison separate from SMP checks.
Keep measurements and receipts in ObfuscationEvidence.
