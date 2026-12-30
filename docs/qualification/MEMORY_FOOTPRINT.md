# Kernel memory footprint

The x86_64 release layout saves **10,704,864 bytes of static objects** at
idle. Twelve empty diagnostic windows used to reserve 6,220,800 bytes of
pixels. Two empty diagnostic disks reserved another 4,456,448 bytes.
The kernel paid both costs even when the distribution supplied its own
display and storage drivers. Boot memory discovery also retained three
temporary records.

The 64 MiB text system and 128 MiB desktop are **guest acceptance targets**.
The results below cover standalone kernel images, target layouts and
host-backed allocator tests. They exclude the distribution archive, loaded
modules, applications and desktop buffers. All page counts use 4 KiB pages.

## Linked release images

The input was `/media/data1/tab-work/alpha2/krel/kernel-batch4/<profile>/build/linux/<profile>/release/kernel.elf`.
For each target I used the compiler prefix in its xmake dependency file
under `build/.deps/okernel/linux/<profile>/release/src/core/kernel.cpp.o.d`
and the matching tools under `~/.cache/systoolchain-0.1.0/tc`.

```sh
"${prefix}size" "$elf"
"${prefix}objdump" -h "$elf"
"${prefix}nm" -S -C -t d "$elf"
```

Text, data and BSS are GNU size totals in bytes. The measured span is
`_kernel_end - _kernel_start`, including section alignment and
`.bootstrap_bss`. Count the bootstrap reservation only once. Include weak
objects (type V) when ranking symbols or the RAM framebuffer disappears.

| Profile | Text | Data | BSS | Span before KiB | Linked Kernel bytes | Estimated span after KiB |
|---|---:|---:|---:|---:|---:|---:|
| i386 | 3105607 | 397008 | 19840704 | 22804 | 15661824 | 12472 |
| x86_64 | 4011326 | 1139816 | 21684736 | 26220 | 16228992 | 15768 |
| aarch64 | 2793374 | 726752 | 20632480 | 23596 | 16055360 | 13312 |
| arm32 | 2997497 | 801436 | 19882408 | 23136 | 15768896 | 12800 |
| rv64 | 2378042 | 711218 | 20462088 | 23008 | 16055360 | 12724 |
| rv32 | 2490172 | 801454 | 19877662 | 22632 | 15768896 | 12296 |
| loongarch64 | 3496728 | 1150968 | 20322208 | 24392 | 16055360 | 14104 |
| mips | 3533672 | 723476 | 17802664 | 21552 | 15768896 | 11216 |
| mips64 | 3489720 | 1087024 | 18250144 | 22300 | 16055360 | 12012 |
| ppc | 4253628 | 768684 | 18198632 | 22684 | 15768896 | 12348 |

The shared builds differ in age. Only x86_64 matched this tree's starting
`sizeof(Kernel)`. Its text total also changed by 712 bytes during inspection.
The table uses the first readings. The estimate replaces the linked
`kernel_instance()::kernel` with the new measured object, subtracts the three
scratch symbols and rounds up to a page. It holds other code, data and padding
fixed. A fresh link is needed for an exact result. The five changed x86_64
translation units alone grew by 6,931 text bytes in their relocatable objects
before link-time selection and alignment. Mixing objects from different
Kernel layouts would give an invalid image.

## Static objects before and after

The comparable measurements below come from target C++23 layout probes.
I used GCC 14.2.0 with each profile's xmake release architecture flags,
defines and freestanding options, using the matching pre-change headers
from the x86_64 build tree for all targets, then this worktree's headers.
An array of `sizeof(T)` bytes gives a sized symbol in a compile-only object.
The probes also recorded constant sizes and alignments in assembly for
private runtime fields. No target code ran.

| Profile | Kernel before B | Kernel after B | Discovery scratch before B | Scratch after B | Static bytes saved |
|---|---:|---:|---:|---:|---:|
| i386 | 15785856 | 5121280 | 40796 | 0 | 10705372 |
| x86_64 | 16228992 | 5568896 | 44768 | 0 | 10704864 |
| aarch64 | 16228992 | 5568896 | 44768 | 0 | 10704864 |
| arm32 | 15892608 | 5228032 | 44688 | 0 | 10709264 |
| rv64 | 16228992 | 5568896 | 44768 | 0 | 10704864 |
| rv32 | 15892608 | 5228032 | 44688 | 0 | 10709264 |
| loongarch64 | 16225088 | 5564992 | 44768 | 0 | 10704864 |
| mips | 15892608 | 5228032 | 44688 | 0 | 10709264 |
| mips64 | 16225088 | 5564992 | 44768 | 0 | 10704864 |
| ppc | 15892608 | 5228032 | 44688 | 0 | 10709264 |

The following objects are **inside** Kernel. Values are bytes. The other
32-bit profiles share the arm32 layout. The SMP group is x86_64, aarch64
and rv64. The other 64-bit group is loongarch64 and mips64.

| Member | i386 | Other 32-bit | SMP | Other 64-bit |
|---|---:|---:|---:|---:|
| GUI module before → after | 6773516 → 552828 | 6773528 → 552840 | 6773792 → 553216 | 6773792 → 553216 |
| VirtIO disk before → after | 4194392 → 8296 | 4194392 → 8296 | 4194432 → 12448 | 4194432 → 12448 |
| RAM disk before → after | 262196 → 4420 | 262200 → 4424 | 262208 → 4704 | 262208 → 4704 |
| Scheduler, unchanged | 2340160 | 2412672 | 2624960 | 2624000 |
| VFS, unchanged | 921696 | 927952 | 1009600 | 1008480 |
| Logical display, unchanged | 520460 | 520460 | 520472 | 520472 |

Large objects **outside** Kernel remain in the image on both sides.

* The 960 × 540 firmware console costs 2,073,600 bytes on all except mips,
  mips64 and ppc. Firmware can retain its address through rescue handoff.
* The device page cache costs 311,312 bytes on arm32, rv32, mips and ppc,
  and 475,168 on loongarch64 and mips64. Refill and user-copy paths use it.
* All ten images contain 262,208 bytes of path pages, 132,096 bytes of
  transfer buffers and a 131,073-byte ELF buffer (524,289 on ppc).
  The entry-stack pool object is 120,428 bytes on i386, 121,496 on other
  32-bit profiles and 189,728 on 64-bit profiles. The stacks themselves
  are separate. The supplied x86_64 System V table is 243,064 bytes and
  was left alone.

## Cost of a process and thread

These costs are unchanged. The PCB includes the resource record and the
first eight TCBs. A further eight threads need one bank. There are 32
slots per process, 1,024 process slots and 8,192 native stack leases.
The scheduler already contains the slot index (444 bytes per process on
32-bit, 464 on 64-bit). Do not charge it again on spawn.

| Profile | PCB B | Resources B | Process fields B | Process pages | TCB B | Bank pages | Lease fields B | Stack run pages | Registry pages / slots |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| i386 | 22560 | 6660 | 38336 | 15 | 1392 | 3 | 6656 | 20 | 12 / 93 |
| x86_64 | 27584 | 8144 | 49088 | 19 | 1824 | 4 | 8192 | 20 | 11 / 73 |
| aarch64 | 27584 | 8144 | 49088 | 19 | 1824 | 4 | 8192 | 20 | 11 / 73 |
| arm32 | 22960 | 6664 | 41408 | 16 | 1440 | 3 | 7104 | 20 | 12 / 85 |
| rv64 | 27584 | 8144 | 49088 | 19 | 1824 | 4 | 8192 | 20 | 11 / 73 |
| rv32 | 22960 | 6664 | 41408 | 16 | 1440 | 3 | 7104 | 20 | 12 / 85 |
| loongarch64 | 27584 | 8144 | 49088 | 19 | 1824 | 4 | 8192 | 20 | 11 / 73 |
| mips | 22960 | 6664 | 41920 | 16 | 1440 | 3 | 7168 | 20 | 12 / 85 |
| mips64 | 27584 | 8144 | 49600 | 19 | 1824 | 4 | 9152 | 21 | 11 / 73 |
| ppc | 22960 | 6664 | 41408 | 16 | 1440 | 3 | 9600 | 21 | 12 / 85 |

* Follow `process_columns` then `bind_timer_fields`, `lease_fields` and
  `lease_indexes` in `src/user/runtime/entry.cpp` and `timers.cpp`.
  Align each element as in `OwnerRows::field`, then round each row to
  64 bytes. Round the PCB separately to 64 bytes and add process fields
  before rounding to pages. File I/O requests for all 32 thread slots
  already cost 26,368 / 28,672 / 36,352 bytes per process on i386 /
  other 32-bit / 64-bit. They remain stable while a call is parked.
* A native stack run includes 16 usable pages, two mapped canary pages
  and the lease fields rounded to pages. The pool can retain one spare.
  Registry growth takes one record page plus stable indexes of 448 bytes
  per slot on i386 or 512 elsewhere, rounded up together. Registry pages
  remain at the high-water mark. User stacks are separate. Exec normally
  reserves at least 16 user pages and initially populates only part.
* Retirement storage provisions at least `2 × owners + 1` records, 53 per
  page on 32-bit and 32 on 64-bit. At boot the idle process, 13 built-in
  driver processes and GUI module therefore cost 904 KiB on i386, 964 KiB
  on other 32-bit profiles or 1,144 KiB on 64-bit for these process runs
  and one retirement page. These are kernel records without native leases.
  This subtotal excludes later owners and other subsystem allocations.

## CPUs, stacks and page tables

These are unchanged. The linked image includes a 1 MiB boot stack on
**every** profile. It remains CPU 0's service stack. The common column is
a selected subtotal per configured slot, including the scheduler's
128-byte CpuSlot and one sixteenth of the linked arrays for
`detail::records`, `check_cpus`, `kernel_cpus`, `evidence_cpus`,
`lock_stat_cpus`, `bkl_cpus`, `cpu_time`, `cpu_modes`, `free_cpus`,
`entry_cpus`, `cpu_armed` and `cpu_interrupts`. The largest of these
arrays is `free_cpus` at 704 bytes per slot on 64-bit or 384 on 32-bit.
Other counters and embedded per-CPU fields are outside this subtotal.
The current tree also has 64-byte rows for timer arms, block traffic
and cache deltas. These rows and architecture storage exist even on
machines with fewer than 16 CPUs.

| Profile | Common B/slot | Arch block B/slot | Additional static stacks | Service stack per AP | Static translation storage | User table pages | Space slot B |
|---|---:|---:|---|---:|---|---|---:|
| i386 | 1536 | — | 64 KiB interrupt | — | 2 pages + 32 B PDPT | 2 + L2 | 104 |
| x86_64 | 2176 | 1344 | 64 KiB BSP, 16 KiB/AP, 24 KiB IST/CPU | 256 KiB | 4 boot + 32 window + 1 PDPT copy | 3 + L2 | 152 |
| aarch64 | 2176 | 1216 | 64 KiB BSP | 256 KiB | 2 kernel + 33 window + 1 ECAM | 2 + L2 | 144 |
| arm32 | 1600 | — | 4 KiB trap | — | 32 B temporary ECAM root | 4 + L4 | 72 |
| rv64 | 2176 | 640 | 2 KiB fault/hart | 256 KiB | M-mode direct | 2 + L2 | 168 |
| rv32 | 1600 | — | service stack | — | M-mode direct | 1 + L4 | 80 |
| loongarch64 | 2176 | — | service stack | — | direct window | refill | 64 |
| mips | 1600 | — | service stack | — | KSEG0 | refill | 40 |
| mips64 | 2176 | — | service stack | — | KSEG0 | refill | 64 |
| ppc | 1600 | — | service stack | — | TLB1 | refill | 40 |

Static tables are in pages unless marked in bytes. The table describes
current sources, including aarch64's ECAM directory absent from the older
ELF. x86_64 reserves 15 AP interrupt stacks and three 8 KiB IST stacks
for each CPU. The three SMP backends request 64 contiguous frames per
secondary during bring-up, retaining them across hotplug. Fifteen such
stacks cost 3.75 MiB beyond the image.

L2 and L4 count distinct aligned 2 MiB and 4 MiB regions with installed
leaf storage, including deferred admissions. Empty leaves can persist to
retirement. ARM32 packs four coarse tables per page and aligns the root
to 16 KiB. Refill backends read the mapping records directly. All profiles
also pay for the space registry. The first page holds
`floor(4096 / slot_bytes)` entries. SMP adds stable pages up to 2,065
slots. Other backends double the run on growth. Slot sizes use each
backend's `Space` in `SpaceTable::Entry`.

For each reserved mapping slot, `MappingPages` needs 37 bytes on 32-bit
or 49 on 64-bit including its retirement byte. The separate exact frame
token costs 20 bytes on i386, 24 on other 32-bit profiles and 32 on
64-bit. Round each run to pages and allow for spare capacity, replacement
runs during growth and separate user backing.

## Boot reservations

The complete linked span above is reserved at the physical address below.
The extra ranges come from `qemu_entry_memory_plan` and `kernel_memory_plan`.
The actual firmware map determines how much RAM overlaps these exclusions.

| Profile | Image base | Other reservations and managed window |
|---|---|---|
| i386, x86_64 | 0x100000 | Low 1 MiB including E820, BIOS pad through 5 MiB already covered, APIC/ROM and both PCI windows. First GiB managed. |
| aarch64 | 0x40080000 | First 512 KiB of RAM, FDT and firmware reservations. 1 GiB from 0x40000000. |
| arm32 | 0x40010000 | First 64 KiB of RAM, FDT and firmware reservations. 256 MiB from 0x40000000. |
| rv64 | 0x80000000 | Low device area, FDT and firmware reservations. 56-bit physical window. |
| rv32 | 0x80000000 | Same low exclusions, plus the final 4 KiB below 4 GiB. |
| loongarch64 | 0x90000000 | EFI tables, command-line page, FDT, I/O and PCIe holes. Requires RAM at the high image address. |
| mips, mips64 | 0x10000 | PROM block, vector page, I/O hole. KSEG0 reaches 512 MiB with 256 MiB below the hole. |
| ppc | 0x1000000 | Low 16 MiB, FDT and PCI aperture. Managed extent bounded by the loader and 256 MiB. |

Page zero and every partial or firmware-reserved page are excluded.
For F eligible frames in R ranges, the metadata carve is
`ceil((24F + 8 × ceil(F/64) + R × sizeof(FrameRange) + 7) / 4096)`
pages from the highest suitable range. A range costs 12 or 24 bytes on
32-bit or 64-bit. Do this after reservations and before counting free
frames. The following limits share the remaining RAM.

* Slab can use one quarter of managed pages. Non-atomic calls leave
  `clamp(floor(managed/128), 16, 256)` frames free.
* Process, retirement and stack runs leave 32 frames. Native user quota
  leaves the greater of 256 frames and a sixteenth of free frames at
  activation. These are admission limits, not additional allocated runs.

## What changed and what was checked

[Diagnostic disk storage](../modules/drivers.md#diagnostic-disk-storage)
now grows a page at a time. The inline page covers sectors 0–4 used by
SimpleFS formatting. Both devices together can grow by 1,086 pages.
[Diagnostic surfaces](../modules/gui.md) cost 127 contiguous pages each
and retain direct pixel indexing. The startup animation returns its
surface on completion. A failed allocation returns `no_memory` and boot
can skip the animation. Full occupancy can cost more than the previous
arrays due to page rounding and indexes. Fragmentation or slab contention
can reject a surface earlier. No scheduler, trap, user VM or IPC hot path
was changed. There is no throughput measurement.

The two FirmwareMemory records and one QualifiedBootMemory workspace
now expire on return from discovery. The qualified copy and normalized
map stay live. GCC's x86_64 stack report gives 38,944 bytes for discovery
itself and 24,784 for qualification, excluding nested calls. This is not
a complete stack bound. Boot text remains linked. The linker collects
entry code into the live text section and reserves the whole image.
Reclaim needs page-separated sections and proof that secondary startup,
hotplug, exception paths and firmware references cannot reach them.

| Check | Result and scope |
|---|---|
| Ten cross-compiler layout probes | Measured object sizes and row arithmetic. No execution. |
| Freestanding release object builds | All five changed x86_64 units compiled. i386 GUI and block units also compiled. No unimplemented compare-exchange, hosted allocation or missing disk destructor references in the inspected GUI and block objects. |
| `python3 scripts/test_memory_footprint.py` | Passed with host-backed 64 and 128 MiB maps and an illustrative 20 MiB reservation. Metadata took 67 and 163 pages. Twelve surfaces plus a fully backed VirtIO model peaked at 2,547 slab pages on each. Checks exhaustion, rollback of multi-page writes and overlapping SimpleFS replacement, zero holes, restart, surface deletion and focus, splash release, capacity and final frame balance. |
| `python3 scripts/test_boot_memory.py` | Passed EFI and Malta decoding, reservation plans and map conversion with synthetic inputs. It does not run the freestanding discovery stack. |

## Integration still required

The exported layout and `BlockDevice` interface changed. Coordinate one
module ABI bump at merge from ABI 108 and rebuild matching SDK consumers.
Relink each standalone image and compare linker bounds again. Then boot
the distribution's text image with 64 MiB and desktop with 128 MiB, check
that the loader actually supplies RAM at the linked address, and record
firmware exclusions, frame availability after init, AP stack charges,
peak desktop buffers, rescue transitions and shutdown. Validate on real
hardware separately. Neither product target has been demonstrated here.
