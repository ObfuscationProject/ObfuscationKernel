# Native module loader

`ok::NativeModuleLoader` (`include/ok/core/module_loader.hpp`,
`src/core/module_loader.cpp`) loads executable kernel modules: ELF relocatable
objects placed in kernel frames, relocated against the kernel export table and
the exports of live modules, and initialized in place. It is separate from the
built-in `ModuleManager` graph (`modules.md`) and from the text `OKMOD`
package metadata that `ModuleImageLoader` parses; metadata parsing is not code
loading, and this loader is the only path that executes module code.

Module ABI 87 introduced it (WT2.5, `feat/module-loader`); see the ABI
history in `modules.md`.

## What a module is

One ELF `ET_REL` object for the kernel's exact profile, built against the
exported SDK:

- compile with the manifest's `cxxflags` plus `module_cxxflags` and its
  `defines` (`-fno-pic -fno-pie -fno-common`, no unwind tables; RISC-V and
  LoongArch add `-mno-relax`, MIPS `-mno-abicalls`);
- merge the objects with `<triple>-ld -r` plus `module_ldflags` (MIPS64 adds
  `--oformat=elf64-bigmips`; this toolchain's `ld -r` defaults to o32);
- every undefined symbol must be listed in the SDK's `module/exports.txt`
  (or exported by another module loaded first).

The module includes `ok/core/module_abi.hpp` and declares exactly one
descriptor:

```cpp
OK_NATIVE_MODULE("virtio-rng", "1", init, exit);   // exit may be nullptr
```

The descriptor lives in section `.ok_module`. Its magic, ABI generation,
size, flags, name and version carry no relocations, so the loader reads them
from the file bytes and refuses another ABI generation before it allocates
anything. A module exports symbols to later modules with

```cpp
OK_MODULE_EXPORTS() { OK_MODULE_EXPORT(my_function); }
```

which emits `{address, linkage name}` records into
`.rodata.ok_module_exports`; the kernel's own table
(`src/core/module_exports.cpp`) is built the same way, so importers match
the exact C++ linkage name, including the profile's `usize` spelling.

## Loading

`load(image)` (or `load_file(path)` through the bound VFS, which stages the
file in frames and releases them afterwards):

1. parse and validate the ELF header, section table, symbol table and
   relocation sections against the profile (class, byte order, machine,
   REL or RELA, bounds, alignment up to a page, no TLS, no extended section
   indices);
2. read the descriptor (magic, ABI, size, flags, a unique name);
3. plan the layout: `SHF_ALLOC` sections in four page-aligned classes, text
   (with the branch stubs at its end), rodata, data (with the GOT at its end)
   and bss; allocate the image's frames from the kernel allocator under a
   16 MiB budget for all live modules;
4. copy the bytes, zero the rest, resolve every undefined symbol against the
   kernel export table and then the live modules' exports (a weak undefined
   symbol may resolve to zero), and apply each relocation;
5. publish the text to instruction fetch (`arch::publish_kernel_code`);
6. validate the export table (names inside the image, unique against the
   kernel and every live module), take a dependency reference on each module
   an import resolved to, run the constructor tables (`.init_array`, or
   `.ctors` from bare-metal toolchains) and call `init`.

Any failure before `init` releases the frames and leaves no table entry. A
failed `init` unwinds the module (devices it published are withdrawn,
destructors run, dependencies dropped, frames released); the returned status
keeps its code, and a message that pointed into the released module is
replaced.

The relocation engine (`src/core/module_elf.hpp`) is header-only and free of
kernel state. The profile is a template argument (`Rules<A>`, `Profile<A>`):
the kernel instantiates only `arch::configured_architecture()`, host tests
instantiate all ten. Supported relocations:

| Profile | Form | Relocations |
| --- | --- | --- |
| i386 | REL | 32, PC32, PLT32 |
| x86_64 | RELA | 64, PC32, PLT32 (stub when out of range), 32, 32S, PC64, GOTPCREL, GOTPCRELX, REX_GOTPCRELX |
| aarch64 | RELA | ABS64/32/16, PREL64/32/16, MOVW_UABS_G0..G3, LD_PREL_LO19, ADR_PREL_LO21, ADR_PREL_PG_HI21(_NC), ADD_ABS_LO12_NC, LDST8..128_ABS_LO12_NC, TSTBR14, CONDBR19, CALL26/JUMP26 (stub), ADR_GOT_PAGE, LD64_GOT_LO12_NC |
| arm32 | REL | ABS32, TARGET1, REL32, CALL/JUMP24/PC24 (stub), MOVW/MOVT_ABS, MOVW/MOVT_PREL, PREL31; V4BX ignored |
| rv64, rv32 | RELA | 32, 64, BRANCH, JAL, CALL, CALL_PLT, PCREL_HI20 with PCREL_LO12_I/S pairing, GOT_HI20, HI20, LO12_I/S, RVC_BRANCH, RVC_JUMP, ADD/SUB 8..64, SUB6, SET6..32, 32_PCREL; RELAX and ALIGN ignored (no relaxation) |
| loongarch64 | RELA | 32, 64, 32/64_PCREL, B16, B21, B26 (stub), CALL36, PCREL20_S2, ABS_HI20/LO12, ABS64_LO20/HI12, PCALA_HI20/LO12, GOT_PC_HI20/LO12, GOT_HI20/LO12, ADD/SUB 6..64; RELAX, ALIGN, MARK_* ignored |
| mips | REL | 32, 26 (stub across a 256 MiB region), HI16 with LO16 pairing, LO16, PC16; JALR ignored |
| mips64 | RELA | 32, 64, 26 (stub), HI16, LO16, HIGHER, HIGHEST, PC16; composite types other than (T, NONE, NONE) refused |
| ppc | RELA | ADDR32, ADDR16(_LO/_HI/_HA), REL24 and PLTREL24 with zero addend (stub), REL14, REL32, REL16_LO/HI/HA |

Every value is range-checked; an unsupported type, an overflow or a site that
runs past its section refuses the load. Stubs exist only for branches to
imports (module-internal branches are always in range): x86_64 `jmp *0(%rip)`,
AArch64 `ldr x16; br x16`, Arm `ldr pc, [pc, #-4]` (also interworks to a Thumb
import), LoongArch `lu12i.w/ori/lu32i.d/lu52i.d/jirl` through `$t8`, MIPS
`lui/(d)addiu/jr $t9`, PowerPC `lis/addi/mtctr/bctr` through `r12`. i386 and
RV32 need none (32-bit wraparound reaches everything); RV64 relies on the
+-2 GiB `auipc` range around a kernel at 0x80000000.

## Objects, dependencies and unload

A module publishes devices through its context:

```cpp
native_module_publish_device(context, ModuleDeviceClass::display, "virtio-gpu0",
                             "os.driver.display.v1", &device);
```

A consumer (kernel code or a distribution's static glue) acquires one by
class, name and the exact interface name, and gets a counted
`ModuleDeviceRef` whose `object` it casts to the interface both sides compile
against. The kernel never interprets the object; the interface name is the
type check. `unload(name)` is refused (`busy`) while:

- another live module imported one of its symbols (dependency count);
- a consumer holds a reference to one of its devices;
- a bound interrupt handler or handler context lies in its memory
  (`IrqRouter::handlers_within`).

Otherwise it calls `exit` (absent: `denied`, the module stays loaded). An
`exit` that fails leaves the module live; one that leaves devices published
makes it `defunct`: its memory is never released and the name is never
reused, because something may still reach it. A clean exit is followed by the
destructor tables, the release of its dependency references and its frames.

All calls are serialized under the kernel lock. Module code may run on any
CPU once its device is acquired.

## Kernel exports

`src/core/module_exports.cpp` is the whole import surface: the module
lifecycle calls, the freestanding C/C++ runtime (`mem*`, `strlen`, `atexit`,
`operator delete`, the `__cxxabiv1` type-info vtables for `-frtti` objects),
libgcc helpers on the 32-bit profiles, the clock, the CPU index (inline on
AArch64), and the platform interrupt service drivers use. Debug builds add the
in-guest check's callback. Adding an export widens the module ABI; the SDK
exporter reads the table back from the shipped `kernel.elf` into
`module/exports.txt`.

## Instruction-cache publication

`arch::publish_kernel_code` (`src/arch/code_publication.cpp`) runs after the
image is written: AArch64 `dc cvau` per line, `ic ialluis`, barriers; Arm
DCCMVAU, ICIALLUIS and BPIALLIS; RISC-V `fence.i`; LoongArch `ibar`; MIPS
`synci` per SYNCI_Step and `jr.hb`; PowerPC `dcbst`/`icbi` per 32-byte line;
nothing on x86. The Arm sequences reach the inner-shareable domain and x86 is
coherent; LoongArch, MIPS, PowerPC and rv32 are uniprocessor profiles here.

RISC-V `fence.i` is local to one hart, so on rv64 publication also advances a
code generation and sends every other online hart an IPI (`ipi_kick`, no
wait). Each hart runs `arch::synchronize_published_code()`, which executes
`fence.i` when the generation moved, at every point where it could next reach
module code: after taking the kernel lock (`bkl_lock`, `bkl_try_lock`), on
return from user mode (syscalls and kernel sections start there) and on an
IPI. The publisher holds the kernel lock while it loads, so a hart that takes
the lock afterwards, or enters from user mode, has fenced first.
`arch::published_code_pending()` reports harts that have not caught up yet;
the guest check reports `code_sync` and `online_cpus`, and the OS boot glue,
which loads modules after secondary harts are online, reports it as well.

## Evidence

- Model: `scripts/test_module_loader.py --toolchain-root <tc>` builds the two
  fixture modules (`tests/kernel/modules/`) with every cross compiler,
  relocates them with the host-built engine and requires byte-identical
  sections from GNU ld placing the same sections at the same addresses
  (imports defined by the linker script), plus stub decoding for far imports;
  relocation numbers are checked against `<elf.h>`.
  `scripts/test_module_exports.py` covers the SDK export-list reader.
- QEMU guest (scope=hardware): the debug kernel embeds the fixture modules;
  the `module-loader` test point loads, relocates and runs them (virtual
  calls from the kernel into module code, jump tables, constructors, calls
  back into kernel exports and from one module into the other), checks the
  unresolved-import, ABI, dependency and live-object refusals, unload, reload
  and loading by VFS path, and requires every frame back. It prints
  `OK_MODULE_LOADER scope=hardware ...`, which `scripts/qemu_test.py` requires
  on all ten profiles. This is emulated hardware, not a physical machine.
- OS consumer: ObfuscationOS `feat/drivers-as-modules` builds its Virtio
  block, entropy and network drivers as modules against the SDK and loads them
  from the boot archive.

## Not yet

- W^X. The layout already puts text, rodata, data and bss on separate pages,
  but no profile has a kernel page table the loader could change per page:
  the Arm kernels run with the MMU off outside user entries, x86 maps kernel
  RAM with 2 MiB identity blocks shared with the kernel image, MIPS runs in
  unmapped KSEG0/CKSEG0, LoongArch through direct-map windows, RISC-V in
  M-mode without translation and PowerPC through a few large TLB1 entries.
  Protecting module pages needs a kernel mapping layer first.
- Module signatures, module parameters and an unload request from user space
  (the `load_module` system call reaches `load_file`; there is no unload call).
- Liveness checks for kernel registries other than interrupt lines (timers,
  wait queues, kernel processes) once modules use them.
- Linux `.ko` images are still refused; adapting them is OS-owned work on top
  of this loader.
