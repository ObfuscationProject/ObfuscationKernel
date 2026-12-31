# Low user addresses

An x86_64 ET_EXEC linked at 0x400000 needs its actual virtual addresses.
Moving its load segments would leave absolute references in the program.
The distinction between PIE and fixed linkage belongs to the executable,
independently of its syscall personality.

## Current layout

The bounds in `include/ok/arch/execution.hpp` also size the mapping
directory. They are policy within each backend's translation constraints.

| Profiles | User interval (end excluded) | What occupies the surrounding address space |
| --- | --- | --- |
| x86_64, i386 | 0x40000000–0x80000000 | The first GiB is the supervisor identity window. Each CR3 shares its directory. The next PDPT entry owns the user directory. High slots include device windows. i386 uses PAE. |
| aarch64, arm32 | 0x10000000–0x40000000 | The virt board has low MMIO and RAM beginning at 1 GiB. The user tables fit between privileged identity mappings. AArch64 uses TTBR0 with TTBR1 disabled. |
| rv64, rv32 | 0x40000000–0x80000000 | The window fits below virt RAM. Sv39 dedicates a root slot to it and Sv32 bounds the set of leaf tables. Traps enter M-mode with physical access. There is no shared low kernel directory imposing this floor. |
| loongarch64 | 0x40000000–0x80000000 | PLV0 has direct access through DMW0. PLV3 TLB refill uses the bounded user records. The floor is a software choice. |
| mips, mips64 | 0x40000000–0x80000000 | The kernel runs in unmapped KSEG0. The window uses the upper GiB of the low 2 GiB user segment. Software refill could cover more of that segment. |
| ppc | 0x40000000–0x80000000 | Book E retains the supervisor's 256 MiB identity mapping at zero. User refill uses a separate bounded directory above that mapping. The gap up to 1 GiB is policy. |

## x86_64 options

`boot.S` maps the first GiB using 512 large pages. In `execution.cpp`,
initialization saves the present supervisor slots and space creation
copies them into each PDPT. Traps need code, tables, per-CPU objects and
stacks under the incoming CR3. Frame and page-table addresses double as
kernel pointers below 1 GiB. The address 0x400000 is inside this map.
Changing just the lower bound risks aliasing or exposing kernel memory.

* **Move the kernel and direct map high.** Keep a low bootstrap mapping
  through the jump and AP startup, then retain only high supervisor
  mappings in process roots. Relink code, convert physical pointers
  explicitly, and move trap, stack and device mappings. This consumes
  high virtual space and page tables but preserves access to all RAM
  and avoids a CR3 switch on ordinary entry.
* **Separate the roots.** Keep the kernel's low identity map in its own
  root. Map only a supervisor entry island in every user root, including
  transition stacks and the descriptor and interrupt data needed before
  switching CR3. This keeps kernel address capacity at the cost of extra
  translations, entry/exit switches, nested-fault handling and explicit
  user-copy access.
* **Carve a hole.** Split the low supervisor directory, reserve the same
  hole in every kernel mapping and relocate all conflicting code, data
  and allocations. Each address granted this way costs direct-map space.
  A fixed hole cannot accommodate arbitrary executable layouts.

Prefer a high kernel and direct map on x86_64. Keep native link addresses
stable. Extend the directory and range checks together, preserve a null
guard, and audit fixed mmap, ELF, stack growth, copy, fault and TLB paths.
Test supervisor-only access under user CR3, interrupt and nested entry,
and AP startup before enabling low loads. Other profiles need their own
table and capacity reviews. This proposal changes no bounds.
