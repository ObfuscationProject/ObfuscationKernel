# Copy-on-write native fork

Slice of `feat/mm-general` (WT1.1). Native `fork` shares private pages
copy-on-write. The xmake option `native_cow_fork` (default on, defines
`OK_NATIVE_COW_FORK`) selects this; `--native_cow_fork=n` keeps the eager
fallback, where fork copies resident private pages. Both builds inherit
private reservations without copying bytes.

## Contract

- Records: `PageMapping::copy_on_write` keeps write access a record is entitled
  to while its `flags` withhold `page_write` from the translation. Backends
  ignore the bit. `intended_access()` is the access reported to `MemoryMap`
  (and so to quota and access checks); `settle_access()` withholds write only
  while a private frame has more than one reference or belongs to the
  immutable file cache.
- Frames: fork gives the child one more reference on each private frame
  (`NativePagePool::fork_private` batches up to 64 tokens). Such a frame is never classified shared, so
  `retain_shared` refuses it and shared anonymous or shared-file frames keep
  their existing alias path. After the child's address space exists, the parent
  withholds write from every private writable record whose frame is now shared
  and issues one `execution::protect`. Fork remembers up to 32 changed
  indices while copying the child records and sends only these translations.
  Larger sets use the span from the first to the last changed record.
  Fork skips protection when all parent translations stay unchanged.
  Eager fork copies each
  private page directly into an unpublished frame, overwriting every byte.
- Resolution: a write to a withheld page either regains write access in place,
  when the faulting space holds the last reference, or moves the record to a
  private copy of the frame (`MappingPages::replace`) and drops one reference
  on the original. Single-page faults use `remap`. Kernel writes resolve
  adjacent private COW pages in groups of up to 16 within the checked
  range. Each group inspects exact frame tokens together, performs one
  table update and drops the old references after the drain. A user
  fault resolves just its page because neighbouring copies have no
  physical reservation. Resolution runs
  for
  - user write faults: the native loop resolves a `page_fault` trap at the
    fault address and re-enters the thread at the faulting instruction;
  - kernel writes: the checked user-copy wrapper consults the write
    resolver after a failed backend access, so
    `copy_to_user`, signal frames, robust lists, futex keys and entry stack
    checks see a writable page after resolution.
- `mprotect` settles each changed record against its frame's reference count,
  so adding write to a shared private frame withholds it, and removing write
  clears the withheld state.
- The process limit counts every mapped page. Untouched private reservations
  consume pool quota in each process. A COW copy needs an additional frame
  at write time. Exhaustion during a user fault leads to `SIGSEGV` and a
  checked kernel write fails with `EFAULT`. A deferred cache reclaim can
  trigger a bounded retry after mm is dropped. There is no OOM killer.
- A refused COW `remap` restores the old record and token and drops the
  unpublished copy. A backend error other than memory exhaustion still
  stops native execution. A failed parent protect during fork is fatal.

On x86_64, AArch64 and RV64 the old translation must drain before a
different frame becomes visible. AArch64 uses break-before-make.
[Tag selection](../modules/smp.md#user-tlb-tags) controls local invalidation.
i386 reloads CR3. ARM32 and RV32 rewrite the leaf and invalidate before
reusing the changed context. LoongArch, MIPS and PPC refill from records.
PPC also publishes new executable frames to the instruction cache.

`OK_NATIVE_COW version=1 shared=<n> copied=<n> reused=<n>` follows the
`OK_NATIVE_FRAMES`/`OK_NATIVE_SHARED_FILES_LEDGER` pair in copy-on-write builds
only: records shared at fork, writes resolved by copying, and writes resolved
in place by the last owner. The ObfuscationOS consumers of SDK 75 serial output
(`qemu_distro.py`, `test_musl_userland.py`, `test_shared_files.py`,
`observe_shared_write_seal_qemu.py`, `object_pressure_evidence.py`) select
their records by prefix or exact adjacency and admit the line. The validators
that admit only an exact set of kernel lines inside a command span belong to
SDK 31 receipts: they require an ABI 31 SDK and already reject the
`OK_NATIVE_SHARED_FILES_LEDGER` line that every current build emits.

## Verification

- Hosted model: `scripts/test_native_vm.py [--sanitize]` builds the actual VM
  code twice, with `OK_NATIVE_COW_FORK` and eager; the COW build runs fork
  sharing, parent withholding, copy and in-place resolution, shared and
  read-only pages that do not resolve, `mprotect` settling, a failed `remap`
  and teardown reference counts against a record-reading mock backend.
  `test_native_page_pool.py` covers `retain_copy`; `test_native_mapping_pages.py`
  covers `replace`.
- `scripts/test_native_exec_eviction.py --arch x86_64 --output=DIR` runs
  the hosted lifecycle in COW mode. Use `--eager` and a fresh output
  directory for the fallback. The parent has three inline descriptors,
  two private segment pages and sixteen stack pages. Its child executes
  either a static native image or a Linux PIE with an interpreter, then
  exits. Each file has 528 loadable bytes and a non-loadable tail up to
  128 KiB. The x86_64 model uses the real dispatcher and loader with mock
  translations. Each pair shows the previous count and the count checked
  today. Timing and hardware shootdowns require a guest.

  | Operation | Individual owner lookups | Retirement byte accesses | Image bytes read |
  | --- | ---: | ---: | ---: |
  | COW fork | 0 → 0 | 0 → 0 | 0 → 0 |
  | Eager fork | 4 → 3 | 0 → 0 | 0 → 0 |
  | Exec static | 8 → 0 | 18 → 0 | 528 → 528 |
  | Exec dynamic | 10 → 0 | 18 → 0 | 1,056 → 1,056 |
  | Exit static | 4 → 0 | 18 → 0 | 0 → 0 |
  | Exit dynamic | 6 → 0 | 20 → 0 | 0 → 0 |

  These small images now back one stack page and reserve fifteen. COW fork
  retains three resident frames in two batches and protects two records in
  one call, previously 17 records. Fork probes six descriptor slots and no
  leaves. Static and dynamic exec validate six and eight exact frame tokens
  respectively in four batches across the two spaces. Exit validates three
  and five tokens in two batches. Successful retirement needs no retry log.
  The model also checks repeated forks with 16 and 40 dirty pages.

  A separate fixture shares immutable archive text between two processes and
  through a private file mapping. A cold fault commits four pages. A warm
  fault reuses 16 pages in one translation update and copies no image bytes.
  The fixture checks mixed hit and miss rollback, protection boundaries,
  partial-page padding and a private write with one or two references.
  The model also compares
  intended access against the resulting records, injects a mapping change
  between the scheduler snapshot and fork copy, and exercises group exit
  and exec with a sibling on a second model CPU.
- Native QEMU guests through the paired ObfuscationOS worktree
  (`chore/sdk75-consumer`) with kernel SDKs exported from the default and the
  `--native_cow_fork=n` configurations: `posix-check` runs its existing fork tests and
  a bidirectional copy probe, where parent and child each write a still-shared
  private page by CPU store and by a kernel copy (`read` from a pipe) and
  observe only their own values; it prints
  `OK_VM_FORK_COPY scope=hardware parent_store=pass parent_kernel_copy=pass child_kernel_copy=pass child_store=pass`.
  `qemu_distro.py --require-native` requires that marker in both builds.
- Kernel CI builds the eager fallback image on every profile after exporting
  the default SDK.

This is QEMU execution on the boot CPU with one executing thread at a time. It
does not cover TLB shootdown, concurrent faults, page reclaim or swap.
