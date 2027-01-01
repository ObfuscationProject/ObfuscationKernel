# Low user addresses

An ET_EXEC linked at 0x400000 needs its actual virtual addresses.
Moving its load segments would leave absolute references in the program.
The distinction between PIE and fixed linkage belongs to the executable,
independently of its syscall personality.

## Current layout

The bounds in `include/ok/arch/execution.hpp` also size the mapping
directory. They are policy within each backend's translation constraints.

| Profiles | User interval (end excluded) | What occupies the surrounding address space |
| --- | --- | --- |
| x86_64 | 0x00010000–0x80000000 | Two private user directories and a shared high supervisor branch. |
| i386 | 0x00010000–0x80000000 | PAE slots 0 and 1 belong to the process. Slots 2 and 3 hold supervisor RAM and devices. |
| aarch64 | 0x00010000–0x40000000 | TTBR0 root slot 0 is private. Low MMIO belongs exclusively to kernel ASID 0. RAM starts at 1 GiB. |
| arm32 | 0x10000000–0x40000000 | The user tables fit between privileged identity mappings for low MMIO and RAM. |
| rv64 | 0x00010000–0x80000000 | Two private Sv39 middle tables cover the low 2 GiB. Traps enter M-mode with physical access. |
| rv32 | 0x40000000–0x80000000 | Sv32 bounds the set of leaf tables below virt RAM. Traps enter M-mode with physical access. |
| loongarch64 | 0x40000000–0x80000000 | PLV0 has direct access through DMW0. PLV3 TLB refill uses the bounded user records. The floor is a software choice. |
| mips, mips64 | 0x40000000–0x80000000 | The kernel runs in unmapped KSEG0. The window uses the upper GiB of the low 2 GiB user segment. Software refill could cover more of that segment. |
| ppc | 0x40000000–0x80000000 | Book E retains the supervisor's 256 MiB identity mapping at zero. User refill uses a separate bounded directory above that mapping. The gap up to 1 GiB is policy. |

## Fixed loads and automatic placement

On the four profiles with a 64 KiB guard, fixed loads and explicit mappings
can begin at 0x10000. The automatic layout base remains 0x10000000 on
aarch64 and 0x40000000 on i386, x86_64 and rv64. The loader adds 32 MiB
for a PIE and 512 MiB for the interpreter. Automatic mmap starts its
search 16 MiB above that base.

## AArch64 translations

The kernel and processes use TTBR0 with TTBR1 disabled. Only the kernel
root maps the first 256 MiB as supervisor device blocks. These entries
must be non-global, even though the devices have fixed physical addresses.
Otherwise a cached block could override a user page at the same address.
Every CPU reserves ASID 0 for the kernel and invalidates a user ASID
before assigning it to another space.

Process roots share the supervisor RAM block at 1 GiB, the mapping window
at 2 GiB and the optional PCI configuration directory at 3 GiB. Entry
runs with interrupts masked and accesses only shared RAM after switching
to a user root. The exception bridge saves the frame there and restores
the kernel root before the first interrupt claim, callback or diagnostic.
This also lets early boot, driver modules and secondary CPUs keep the
same MMIO pointers.

## i386 PAE

The BIOS loads the image at physical 1 MiB. The bootstrap enters at
0x101000, maps the first 2 MiB temporarily and jumps to the high image.
The high GDT and stack survive removal of the low branch and a CR3
reload. INIT/SIPI uses a separate temporary root for the trampoline at
physical 0x8000. The AP jumps to its direct alias before loading the
permanent kernel CR3. Neither permanent kernel root nor process roots
inherit the low identity mapping.

PDPT slot 2 maps physical 0–1 GiB at 0x80000000–0xc0000000. The kernel
and modules use that alias for RAM, including page tables, backing pages,
the VGA console and E820 reads. CR3, task-gate roots, PAE entries and DMA
use physical addresses. Slot 3 keeps the PCI windows and APIC registers
at their physical addresses. The managed RAM limit remains 1 GiB.

Each process allocates two private page directories. The full 2 MiB
region number selects a slot throughout the mapping lifetime. In
particular, pages at 0x08048000 and 0x48048000 may have unrelated
permissions and backing. The native probe executes at the former and
writes to the latter.

## x86_64 virtual addresses

All intervals exclude the upper bound. PML4 slot 511 is supervisor-only.
The last four entries of its PDPT have these uses.

| Start | Use |
| --- | --- |
| 0xffffffff00000000 | Slots 508 and 509 reach physical 1–3 GiB for firmware, including ACPI near the end of low RAM on large PCs. |
| 0xffffffff80000000 | Slot 510 directly maps physical 0–1 GiB with 2 MiB leaves. The image starts at 0xffffffff80100000. |
| 0xffffffffc0000000 | Slot 511 holds devices. The first 2 MiB select the ECAM block under the PCI configuration lock. |
| 0xffffffffd0000000 | 64 MiB of 4 KiB kernel mappings for buffer pages and device ranges, with PAT attributes. |
| 0xffffffffe0000000, 0xfffffffff8000000 | The two 32 MiB uncached PCI placement windows. |
| 0xfffffffff0000000 | Temporary native BAR mapping for the domain supervisor. |
| 0xfffffffffec00000, 0xfffffffffee00000 | Uncached I/O and local APIC blocks. |

The managed RAM policy remains the first physical GiB. E820 ranges above
it remain visible as excluded, including RAM above 4 GiB. Every eligible
frame, the metadata carve, the bootstrap stack, all interrupt and task
stacks, CPU state, kernel tables, module images and the linked archive
have one direct address. This keeps code, data and loaded modules within
signed 32-bit reach. Extending managed RAM would need a larger separate
map and a placement constraint or separate executable window for modules.

Firmware tables above physical 3 GiB are out of reach. A PC with more low
RAM than that (QEMU's i440FX with 3 to 3.5 GiB) therefore runs without
ACPI: one processor and no soft power-off.

## x86_64 boot and restart

The raw BIOS payload still loads at physical 1 MiB and enters at
0x101000. The Multiboot address fields and ELF load addresses are
physical too, but the kernel still has no Multiboot memory-map decoder
([handoff](../qualification/BOOT_MEMORY_HANDOFF.md)): only the BIOS
sector supplies the map it needs. The stub builds the high branch and a
temporary non-global identity translation for the first 2 MiB. After
enabling long mode it jumps to the full high address, reloads the
descriptor pointer, removes the low branch and flushes CR3 before C++
runs. Linker symbols used by C++ are high even for the reserved
bootstrap extent.

For each INIT/SIPI the BSP writes the trampoline at physical 0x8000
through the direct map. Only a temporary startup root maps it low.
The AP starts with a physical CR3, takes its high stack and jumps high,
switches to the permanent kernel root before joining the kernel, and
installs its own GDT, TSS, IDT and GS base. The startup root keeps its low
entry: a processor that arrives after the BSP gave up on it still has to
execute the halt loop of the trampoline, and nothing else loads that
root. A restart repeats this work without inserting any low mapping into
a running root.

## x86_64 address ownership

* The boot reader translates bounded firmware reads. The physical map,
  reservations, APIC identifiers, PCI resources and MSI destinations
  remain physical. Translate MMIO only for CPU access. The VGA console
  uses the direct alias of 0xb8000. Framebuffers in RAM use that same
  direct-map convention and advertise the physical scanout address.
* The existing frame handle and the runtime mapping record's backing
  field hold the supervisor address. This lets slabs, file buffers,
  stacks, user page fills, module relocation and the archive reader
  dereference their storage directly. Subtract the offset for physical
  diagnostics, DMA, CR3 and page-table entries. Fault PCs, stack traces,
  ELF symbols and process map addresses remain virtual.
* Use pointer-taking helpers for table and DMA encoding, typed pointers
  for the inverse and a separate conversion for device windows. Check
  the direct interval before admitting backing. The physical frame
  number is never a fallback pointer. The ordinary kernel root has no
  low branch, so a missed conversion faults there. The first 64 KiB
  are vacant even on a process root. A null kernel dereference after
  trap setup takes the fatal kernel page fault path. A bogus nonzero
  pointer can still coincide with user memory while on a process CR3.
* Build x86_64 kernel and module C++ with the kernel code model.
  The small model can emit unsigned absolute R_X86_64_32 references
  which cannot represent high addresses. Rebuild modules with the matching
  SDK. The loader already checks R_X86_64_32S and PC-relative
  reach. No relocation truncation or change to exported layouts is
  needed. External drivers must also use physical DMA addresses.

## x86_64 roots and access

A process has one root. PML4[0] links its own PDPT and two user page
directories. The full 2 MiB region number selects one of 1024 slots
through creation, fault, rollback, device insertion, zap and retirement.
Page zero through 0xffff stay absent. Mappings consume records on demand.
The native link address and automatic placement bases stay fixed.
ELF admission, fixed ranges, stack guards, advice, locking, procfs and
copies use the same half-open bounds. Check the start before subtracting
it from the end. Expanding past 2 GiB would require more directories,
a wider installed-leaf index, review of address results treated as
signed 32-bit values and a new upper stack layout.

PML4[511] shares the kernel branch, so traps use the incoming CR3.
SYSCALL swaps GS and loads a trusted stack. The existing dispatch
switches and PCID generations stay in place. Return uses IRETQ after
checking the executable PC, SP and TLS bounds, with no SYSRET path.
Copies walk user leaves and use the direct alias with the checked
permissions. User translations are never global. Writers still quiesce
windows and invalidate stale generations before reuse. Global buffer
mappings retain their cross-CPU PGE flush protocol.

Each liblinux worker has a private root. Its low addresses describe
only the exchange ABI, worker image, stack and grants. Its separate
high branch maps just the transition text, saved root, descriptor
tables and trusted trap stacks at their native addresses. Never copy
the native high branch into this root. Split and seal the direct aliases
for the block probe. Drop global translations on transitions so a
worker cannot inherit a cached native window. Hardware queues, heap
bus tables and coherent grants carry physical addresses.
