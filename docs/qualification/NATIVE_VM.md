# Bounded native virtual memory

The native user runtime handles `mmap`, `mprotect` and `munmap` before the trusted
POSIX syscall table. These calls modify the real execution backend's page tables
or TLB mapping descriptions. They never call the metadata-only `PosixService`
VM functions. All ten execution backends remain supported without a new runtime
virtual interface.

## Supported interface

- `mmap`: exactly one of `MAP_PRIVATE` and `MAP_SHARED`, optionally with
  `MAP_ANONYMOUS`, `MAP_POPULATE` and `MAP_FIXED`. The Linux adapter also
  admits `MAP_FIXED_NOREPLACE` and [placement hints](../modules/memory.md#linux-file-mappings).
  `MAP_SHARED | MAP_ANONYMOUS` retains the same backing
  frames across `fork`; private mappings are shared copy-on-write
  ([NATIVE_COW_FORK](NATIVE_COW_FORK.md)), or copied eagerly with
  `--native_cow_fork=n`.
  Except for immutable archive reads, `MAP_PRIVATE` of a regular file copies pages at mmap,
  including nonzero page-aligned offsets and partial-EOF zero fill. It has no
  file-cache coherence. The length is nonzero and rounded up to 4096 bytes
  with overflow checks. Shared mappings on cached durable ext4 use
  [native file frames](../modules/memory.md#ordinary-shared-files) and
  support Linux msync. The hosted runner is `scripts/test_mapped_files.py`.
  A nonzero address is an optional hint rounded down to a page boundary; an
  occupied or invalid hint falls back to first fit. Ordinary allocation starts
  16 MiB above the architecture's user window base. Every new anonymous frame is
  zeroed before publication.
  `MAP_FIXED` requires an exact page-aligned address in the user window and
  replaces native backing atomically after final page-count admission.
  An overlapping module area survives admission and staging failures.
  Its translations must be removed before the final table update, so a
  failure of that update can leave the module range unmapped.
- `brk`: the initial break is derived from admitted ELF segment ends. Growth
  reserves demand-zero read/write pages and shrink retires complete pages. Growth rejects
  collisions, including `PROT_NONE` mappings. Failed Linux raw `brk` returns
  the unchanged break; the native operation retains its explicit error.
- `mprotect` requires a page-aligned address and a completely mapped range.
  Native requests require nonzero length. Linux accepts zero length.
  Supported protections include `PROT_NONE`, `PROT_READ` and
  `PROT_READ | PROT_WRITE`. Linux also accepts `PROT_WRITE` as read/write,
  `PROT_EXEC` and `PROT_READ | PROT_EXEC` (see below). A range containing a
  hole fails with `ENOMEM` without partially changing existing pages.
- `munmap`: page-aligned address and nonzero page-rounded length in the user
  window. Partial unmap splits existing mapped ranges. Already-unmapped pages
  are harmless, including a range spanning both mapped pages and holes.

Unknown flags and ambiguous private/shared selection give `EINVAL`.
Native anonymous mappings require fd -1 and offset zero. Linux ignores
the fd and any aligned offset. A shared file mapping with write authority
accepts `PROT_WRITE` as read/write. Ordinary files require a provider
with mapped-file support. Only cached durable ext4 opts in today.

Executable protection (shared-loader-support): a Linux-personality process
may map or protect pages `PROT_EXEC` or `PROT_READ | PROT_EXEC`, which musl's
dynamic loader needs to map shared objects; they become read/execute pages.
`PROT_WRITE | PROT_EXEC` fails with `EACCES` (W^X). Native processes keep
`EINVAL`, as the native UAPI defines no executable protection.

On x86_64, aarch64 and rv64, switching between write and execute clears the
old leaf even when the frame stays. The backend waits for old user
translations and kernel copies to finish before granting the new permission.
AArch64 cleans the code and invalidates the instruction cache after the last
writer and before installing the executable leaf.

Past EOF: a private file mapping must start inside the file (`ENOTSUP`
otherwise), but its pages wholly beyond EOF are staged inaccessible instead
of refusing the call. musl reserves a library's whole span with one such
mapping and maps every segment over it with `MAP_FIXED`. A touch of such a
page faults with `SIGSEGV`, where Linux would raise `SIGBUS`; an `mprotect`
makes it an ordinary zero page. This interface does not add JIT execution or claim hardware NX on the
preserved MIPS profiles, whose CPUs lack execute-inhibit support.

## First touch and kernel access

The virtual limit counts the whole range. Cold anonymous pages, the lower
initial stack and cold archive pages also count against the pool's user
quota. A reservation has no translation and an empty frame token. Anonymous
`MAP_POPULATE` requests immediate zeroed backing. The syscall surface still
has no `mlock` implementation. A private reservation survives ordinary fork
as a new charge. Shared anonymous backing is materialized at fork.
Anonymous mremap growth reserves its tail. MADV_DONTNEED returns private
anonymous contents to demand-zero state and skips an already cold range.

A native first touch or withheld write classifies the record under one mm
hold. A missing record or a revoked page can need a module or file provider.
The runtime drops mm and revalidates under the provider's lock order.
Up to 15 following anonymous reservations of equal mode can join the
requested page. The pool uses a single page when unpromised RAM or user
quota headroom is smaller than the proposed window. Contiguous physical
runs are cleared once, before the table update. A read-only linked
archive fault maps up to 16 consecutive pages within the area, with the
same mode and contiguous file bytes. Up to eight preceding hits may join.
Only a miss permits copying up to three following pages. Mixed batches
cancel the redundant reservations for hits after publication and publish
new weak cache entries only once the table update succeeds. A warm window
retains one generation-checked prefix under the cache and pool locks.
See [fault work counts](astra-faultcost.md) for the pressure cases.

Exec prepares the program and interpreter entry pages and the initialized
bytes of their admitted TLS templates before table creation. The initial
stack covers the argument record, auxiliary data and at least 2 KiB of
working space. Other stack pages and whole BSS pages use demand zero.
File-backed bytes of writable segments and mutable files keep their
private snapshots. A staged file snapshot skips the preliminary clear for
file bytes and zeroes EOF padding. A private shared-file snapshot reads
directly into the unpublished destination. Private anonymous
protection changes of up to 48 pages can use an in-place undo log, including
a thread stack next to a guard region.

Admission failure returns `ENOMEM`. Physical exhaustion or leaf allocation
failure on first touch follows the ordinary user fault path (SIGSEGV).
A checked kernel access fails with EFAULT when recovery cannot supply
the page. The faulting VA and the existing COW, device and revoked-file
fault paths remain distinct. Kernel copies try the backend first, then
resolve missing readable or writable pages under mm and retry within the
bounded uaccess loop. A hole or denied access stops the walk.

The following paths prepare access before their non-waiting section.

- Console writes check every vector before taking the console lock.
- Socketcall origin capture releases the space hold to restore the argument
  head and rechecks it under the hold.
- Futex WAIT checks the word before taking the bucket. The atomic compare
  stays under the bucket and a changed mapping retries outside it.
  WAKE_OP and requeue resolve their words under mm before bucket locks.
  Robust-list and clear-child-TID updates check writable access before
  the atomic word operation.

## Ownership and replacement

The native pool charges backing and mapping metadata to the kernel frame
allocator. Hosted tests can use a dedicated arena. `NativePagePool` retains exact owner and
generation handles, a shared-frame classification and counted process references.
User pages cannot spend the kernel-object reserve. Retired page-table pins are
independent of process references; the last reference releases backing only
after all pins retire.
Hardware backends receive the same kernel-accessible backing addresses as the
ELF loader; the MIPS backend retains its existing alias-to-physical translation.

Large new Linux private anonymous `PROT_NONE` reservations may use only
[VM areas](../modules/memory.md#linux-file-mappings). The Linux adapter
also accepts aligned zero-length mprotect and normalizes write-only
protection to read/write. Other `PROT_NONE` pages keep their reservation
or existing backing in `native_pages`. The
backend view includes their records, but each backend omits their user
translation. Restoring protection remaps the same contents. Fork shares
private pages copy-on-write (or copies them eagerly), including inaccessible
ones, and retains references to shared anonymous frames. Per-process
protection and unmap do not change a peer's translations. A shared frame remains classified as shared with one process
reference so a later fork still shares it.
Exit, exec replacement and process kill use the existing native release path.
That path retains backing when hardware table retirement fails.
If a metadata lease cannot be returned during final owner teardown, its lease
destructor transfers the exact frame generation to the page pool's sticky object
quarantine. The pool does not reallocate that frame. `OK_NATIVE_FRAMES` reports
`object_quarantine`, and `quarantined_kernel_page(index)` exposes the retained
canonical handle for diagnostics. Explicit `clear()` failure leaves the lease in
its mapping owner for correction or retry before that final teardown.

An in-capacity edit saves the replaced records, updates the ordered
directory under mm and passes the old slice and new bounds to
`execution::update_space`. The backend checks ordering at both boundaries,
stages missing tables and drains stale translations before any old frame
can be released. A refusal restores the saved slice. The directory keeps
its storage for small edits. Changes of length shift the trailing records.
A growing directory, a moving mremap and multi-owner revocation can still
require a full candidate. A metadata clone validates resident frame
generations in batches of up to 64 and checks that reservations carry
empty tokens. It acquires no extra references. A small anonymous edit,
a small private protection change, a one-page replacement or a native
unmap prepares up to three coalesced areas at the two boundaries.
Capacity is checked before table publication. Only a change in area count
shifts the suffix. Complex replacements still use `updated_memory_map`.

Unmap validates the removed slice before the table update. After the drain,
it releases ordinary frame references in runs of up to 64. The same path
handles a whole retired image. A partial failure records which owners were
consumed. If only the metadata release fails, a retry frees just that
metadata. File aliases retain their provider's release protocol.

A sibling may fault in the gap between clearing and installing a leaf.
It retries an accessible page if `translation_sequence` changed during entry.
A backend can also reject the saved PC before any instruction runs. After the
user window closes, capture takes `mm` and retries a missing translation on
the same handle only if the sequence changed and the PC is executable again.
Invalid frames still fail.

Fixed replacement keeps the old pages until then, so it can fail for lack of
temporary backing even when its final page count fits the process limit. `fork`
and exec still create a new space. If a backend fails to retire a space, its
pages are quarantined rather than reused through live translations.
One emergency quarantine record retains a candidate if a backend violates its
advertised slot limit. Exhausting that final record, duplicating a retained
space owner or failing to pin referenced backing stops execution immediately;
returning would allow a borrowed mapping view or frame to be freed.

The process's `mm` gate serializes VM updates. On the three SMP profiles,
[translation windows and TLB generations](../modules/smp.md) cover concurrent
entries and user copies. The other profiles run on one CPU.

## Bounds and remaining work

A process's mapping records form one contiguous run of kernel-object pages,
ordered by virtual address and followed by one retirement byte per record; with
exact frame tokens a second run holds them. Both runs grow by doubling while
the directory is unpublished; a directory whose view a backend holds refuses
ordinary insertion and growth. In-place updates use the mm writer protocol. The
user window bounds the record count (`user_window_pages`, 262,144 pages, or
196,608 on ARM). Table-walking backends allocate their translation tables from
the same reserve through `execution::allocate_table_pages`: each space's fixed
root tables plus one leaf page per populated 2 MiB (4 MiB on rv32 and ARM32,
whose page holds four 1 KiB coarse tables), released when the space retires.
LoongArch, MIPS and PPC refill from the records and need no tables. The
single-CPU backends grow their slot tables on demand and release them with
the last space. SMP backends keep fixed slots until shutdown. The object
reserve is the runtime objects' pages plus a sixteenth of the frames free at
activation, at least 256; user pages never take reserved frames, and
activation rejects RAM that cannot hold the reserve.

Coalesced `MemoryMap` areas have a separate limit. A change can need
space for an undo log or a larger directory and leaf tables for
2 MiB regions it populates first; tables it leaves empty stay with the space.
Capacity failure is reported without destroying the previous image. At least one
accessible image page must remain; fully inaccessible or empty spaces are not
supported by all current backends.

This is a bounded native VM slice, not completion of M1 or M5.
Runtime-sized allocators and copy-on-write fork (the default; see
[NATIVE_COW_FORK](NATIVE_COW_FORK.md)) arrived with `feat/mm-general`. Demand loading from mutable providers,
shared files on other providers, private file-fault `SIGBUS`,
unbounded heap growth and reclaim/OOM policy remain separate work.

## Verification

```sh
python3 scripts/test_space_table.py
python3 scripts/test_shared_backend_capture.py
python3 scripts/test_native_vm.py
python3 scripts/test_native_vm.py --sanitize
python3 scripts/test_native_mapping_pages.py
python3 scripts/test_native_mapping_pages.py --sanitize
python3 scripts/test_mapped_files.py
python3 scripts/test_mapped_files.py --eager
python3 scripts/test_split_file_io.py
```

The table model checks publication order, table accounting on refusal and
device cache ownership across matching generations. The capture model covers
entry retries and invalid frames. The VM test compiles the actual transaction
helpers with a fault-injectable backend. It checks zeroing, protection metadata
and filtering, partial unmap, holes, validation, allocation pressure, table and
area capacity and failure rollback. The mapped-file and split I/O models
exercise a read-only module area beside shared ext4 pages through fork,
exit, exec retirement and fixed replacement in both directions.
It does not prove user privilege or hardware isolation. Sanitizer mode enables
ASan/UBSan except unrelated virtual-device vptr instrumentation.

ObfuscationOS `posix-check` supplies the separate hardware gate: direct native
loads/stores, read-only and inaccessible-page faults in children, protection
restoration, private fork isolation, shared anonymous fork visibility,
partial unmap and pressure/reclamation. These
must pass through the exported Kernel SDK and each target's QEMU execution path.
The separate OS musl probe (`--require-heap`) executes mapped `brk`, fixed zero
replacement, malloc/calloc/realloc, alignment, repeated reuse and exhaustion
recovery. Its application is compiled with `-fno-builtin` so optimization cannot
remove the pressure loop or its libc calls. This flag does not rebuild libc.
