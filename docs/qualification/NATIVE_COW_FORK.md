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
  and issues one `execution::protect` over the affected span. Fork skips
  protection if no parent translation changes. Eager fork copies each
  private page directly into an unpublished frame, overwriting every byte.
- Resolution: a write to a withheld page either regains write access in place,
  when the faulting space holds the last reference, or moves the record to a
  private copy of the frame (`MappingPages::replace`) and drops one reference
  on the original. Single-page faults use `remap`. Kernel writes resolve
  adjacent private COW pages in groups of up to eight with one table
  update and drain per group. Resolution runs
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
  checked kernel write fails with `EFAULT`. There is no reclaim or OOM policy.
- A refused COW `remap` restores the old record and token and drops the
  unpublished copy. A backend error other than memory exhaustion still
  stops native execution. A failed parent protect during fork is fatal.

`remap` per backend: x86_64/i386 rewrite the PTE (native entry reloads CR3);
AArch64 performs break-before-make (entry invalidates the TLB); ARM32 and
RISC-V rewrite the leaf entry (entry runs `TLBIALL`/`sfence.vma`); LoongArch,
MIPS and PPC refill from the records, which native entry invalidates, and PPC
publishes a new executable frame to the instruction cache.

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

  | Operation | Exact owner checks | Retirement byte accesses | Image bytes read |
  | --- | ---: | ---: | ---: |
  | COW fork | 36 → 0 | 0 → 0 | 0 → 0 |
  | Eager fork | 36 → 4 | 0 → 0 | 0 → 0 |
  | Exec static | 36 → 8 | 18 → 18 | 528 → 528 |
  | Exec dynamic | 38 → 10 | 18 → 18 | 1,056 → 1,056 |
  | Exit static | 18 → 4 | 18 → 18 | 0 → 0 |
  | Exit dynamic | 20 → 6 | 20 → 20 | 0 → 0 |

  The owner column counts individual lookups. COW fork validates the four
  resident frames in two batches and uses one protect spanning 17 records.
  Fork still probes six descriptor slots and no leaves. Exec clears two
  stack pages and reserves fourteen. Both paths keep the area directory.
  A separate fixture faults immutable archive text in two processes and
  through a private file mapping. It checks shared backing, partial-page
  padding and a private write with one or two references. The model also compares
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
