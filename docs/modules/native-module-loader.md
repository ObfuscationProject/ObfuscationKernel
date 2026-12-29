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
- every undefined symbol must be listed in the SDK's `module/exports.txt`,
  or exported by a module this one requires (below).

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

### Imports from other modules

A module that imports another module's exports names that module:

```cpp
OK_MODULE_REQUIRES("linux-compat");   // once per required module
```

The macro appends the NUL-terminated name to `.ok_module_requires`, a
section without `SHF_ALLOC` that is never loaded. The contract is the same in
the loader and in the SDK packaging step (manifest `module_import_profile`
`okmod-requires-v1`):

- every required module must be live, or the load is refused (`not_found`,
  `OK_MODULE_REFUSED reason=requires module=<name>`) before anything is
  allocated;
- the list is checked when the file is read: at most 8 distinct names, each
  shorter than the descriptor's 48-byte name field, and not the module's own
  name;
- each required module gets a dependency reference for as long as the
  importer is loaded, whether or not a symbol binds to it, so the required
  module cannot unload first;
- an undefined symbol resolves against the kernel export table, then against
  the exports of the required modules only. A symbol that only a live module
  outside that list exports is refused (`denied`,
  `OK_MODULE_REFUSED reason=undeclared symbol=<name>`), and so is one nobody
  exports (`not_found`, `reason=unresolved`).

For the packager, a module object's export names are the NUL-terminated
strings of `.rodata.ok_module_export_names`, one per export record.
`tools/export_sdk.py` provides the reference readers (`module_requirements`,
`module_export_names`) and the check (`check_module_imports`) that the
ObfuscationOS packaging step adopts. Given the export names of the modules
it ships, the check refuses:

- a requirement that is not supplied;
- an import that only an unrequired module provides;
- an import nobody provides.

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
   kernel and every live module), take a dependency reference on each
   required module, run the constructor tables (`.init_array`, or
   `.ctors` from bare-metal toolchains) and call `init`.

The required modules are checked in step 2, from the file bytes.

Any failure before `init` releases the frames and leaves no table entry. A
failed `init` closes RCU submissions and checks callback ownership before
unwinding. Once producers are gone the loader retires any remaining
managed PCI claims before inspecting IRQ handlers, mappings and charged
memory. A failed retirement keeps the module defunct. The shutdown stop
phase retires claims after each successful callback and restores the bridge
configuration once every module has stopped.

A clean unwind withdraws published devices, runs destructors,
drops dependencies and releases frames. The returned status keeps its code
and a message that pointed into the released module is replaced.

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
- an interrupt handler or context in its memory belongs to an unmanaged
  binding or another owner (`IrqRouter::handlers_within`).

The pre-exit check permits this generation's PCI-managed handlers so
`exit` can quiesce and release them. The driver must drain callbacks before
destroying their state. After PCI cleanup the final image check includes
every binding, regardless of owner.

An absent `exit` returns `denied`. The module can drain callbacks during
`exit`. If that call fails the module stays live and can still submit.
Successful exit and failed initialization close the slot generation for
task and queue creation, timers, delayed work and RCU callbacks. A producer
that passed admission counts until it finishes publishing. Cleanup checks
for producers, registered tasks (including workers), armed or running
timers and queued, ready or executing RCU callbacks before any destructor.
Admission stays closed through destruction.

Cleanup withdraws every unreferenced device even when the module must stay
resident. A referenced device keeps its name until the last release. Exit
must still withdraw devices itself. Leftover devices at successful exit,
references or outstanding execution make the module `defunct` without
running destructors. Its name, objects, image and dependencies remain.
After destruction the loader checks memory, mappings and file ownership
before releasing dependencies and frames.

Module loads and device publications share one nonzero 32-bit generation
sequence. A failed placement can consume a generation. Once the last is
issued, further allocations return `overflow` without reusing an identity.

All calls are serialized under the kernel lock. Module code may run on any
CPU once its device is acquired.

## Kernel exports

`src/core/module_exports.cpp` is the whole import surface:

- the module lifecycle calls;
- the kernel memory services of GPU plan K1: heap, page runs and
  identity-domain DMA (`module-services.md`);
- the freestanding C/C++ runtime: `mem*`, `strlen`, `atexit`,
  `operator delete`, and the `__cxxabiv1` type-info vtables for `-frtti`
  objects;
- libgcc helpers on the 32-bit profiles;
- the clock and the CPU index (inline on AArch64);
- serialized configuration access, [PCI function ownership and resource
  services](drivers.md#native-pci-attachment), typed device IRQ binding and
  [event waits, signals and bounded queue polling](modules.md#device-completion-and-irq-polling).

Debug builds add the in-guest check's callback. Adding an export widens
the module ABI. The SDK exporter reads the table back from the shipped `kernel.elf` into
`module/exports.txt`.

### Kernel state in header-inline code

Header-inline kernel code keeps state in inline variables (the lock order
records `smp::lock_debug_cpus`, the check counters `smp::check_cpus`, the lock
statistics, `smp::cpu_modes`, `smp::spin_service`, the violation handler and
the shared RAM and ext4 name gate `fs::name_gate`).
Compiled into a module, each would be a weak or unique copy private to the
module: a driver's serving gate would see a null spin service (no interrupt
serving while it spins) and its lock holds would stay out of the kernel's
order checks and counters. Such variables are declared with
`OK_KERNEL_STATE` (`ok/core/kernel_state.hpp`): inline in the kernel image,
`extern` in a module build (`-DOK_NATIVE_MODULE_BUILD` is part of the SDK's
`module_cxxflags`), and listed in the export table, so a module imports the
kernel's object like any other export. Binding the module's own copies at
load time instead does not work everywhere: the compiler addresses a defined
object PC-relatively, and on LoongArch the kernel image lies beyond the
+-2 GiB reach of module memory, while an external object goes through a GOT
slot the loader fills. The guest check's provider returns its view of
`&smp::spin_service` and the check requires the kernel's address
(`shared_state=pass`). The OS packaging step refuses a module that defines an
`ok::` vague-linkage object, so new shared state cannot fork silently.

## Instruction-cache publication

`arch::publish_kernel_code` (`src/arch/code_publication.cpp`) runs after the
image is written: AArch64 `dc cvau` per line, `ic ialluis`, barriers; Arm
DCCMVAU, ICIALLUIS and BPIALLIS; RISC-V `fence.i`; LoongArch `ibar`; MIPS
`synci` per SYNCI_Step and `jr.hb`; PowerPC `dcbst`/`icbi` per 32-byte line;
nothing on x86. The Arm sequences reach the inner-shareable domain and x86 is
coherent; LoongArch, MIPS, PowerPC and rv32 are uniprocessor profiles here.

### Other CPUs

The stores and cache maintenance above are not enough for a CPU that did not
run them. RISC-V `fence.i` is local to one hart; AArch64 needs a
context-synchronizing event (`isb`) on the CPU that will execute the code even
after the broadcast invalidation (Linux's arm64 `flush_icache_range` kicks
every CPU for the same reason); x86 needs a serializing instruction on the
executing CPU for cross-modified code. So on the three profiles that start
secondary CPUs (x86_64, aarch64, rv64) publication also advances a code
generation and sends every other online CPU an IPI (`ipi_kick`, no wait).
`arch::synchronize_published_code()` (inline in
`ok/arch/code_publication.hpp`) costs one acquire load when nothing changed and
otherwise runs `fence.i`, `isb` or `cpuid` and records the generation.

Every way another CPU can reach module code passes through it first:

- the big kernel lock (`bkl_lock`, `bkl_try_lock`): the loader, module init
  and exit, driver attach and every `bkl_required` path run under it;
- the return from user mode on every CPU (the rv64, aarch64 and x86_64
  `enter` paths): every syscall, locked or free, and every user-mode
  interrupt start there, so free syscalls and the per-CPU native step are
  covered whether or not they take the lock;
- every IPI (`smp::receive_ipi`), which also makes idle CPUs synchronize
  promptly;
- every interrupt handler call (`IrqRouter::drain` before it runs the
  handler snapshot), wherever the bottom half runs;
- device acquisition (`NativeModuleLoader::acquire_device`).

A pointer into module code that one CPU hands to another through shared
memory outside these paths needs the receiver to synchronize before the call;
nothing in the kernel or the OS does that today (the OS caches driver
pointers at boot under the lock, and its callers on other CPUs reach them
from syscalls, which start at the user-mode return).

Waiting for the other CPUs inside the publication is not an option: a CPU
spinning for the big kernel lock does not serve interrupts, so a publisher
that waited under the lock could deadlock with it. The lazy scheme needs no
wait. `arch::published_code_pending()` reports the CPUs that have not caught
up yet. The guest module check reports `code_sync` and `online_cpus` (it runs
before secondary CPUs start); the debug SMP boot publishes once more with
every secondary online and prints `OK_SMP_CODE_SYNC scope=hardware cpus=N
pending=0 code_sync=pass`, which `scripts/qemu_test.py` requires when printed;
the OS boot glue, which loads its driver modules with every CPU online,
reports `OK_DRIVER_MODULE code_sync=pass online_cpus=N`.

## Authority

The `load_module` system call (`src/core/kernel_syscalls.cpp`) admits only
an administrative caller before it reads the path or runs the loader:
`core::check_module_control` (`src/core/module_control.hpp`) requires the
caller's effective UID 0 or kernel credentials, the rule `clock_settime`
uses, and refuses everyone else with `StatusCode::permission` (EPERM). The
effective identity decides: a process whose real UID is 0 but effective UID
is not is refused, a set-user-ID root program is admitted. Linux's
`CAP_SYS_MODULE` has no counterpart because this kernel has no capability
sets. In-kernel loads (the OS boot glue's `preload_driver_modules`, the
loader's own `load`/`load_file`) do not pass through the system call. There is
no unload system call; unload stays an in-kernel operation.

The native user runtime does not route syscall 1025 today: its dispatcher
returns ENOSYS for every number it does not marshal, `load_module` included,
so the gate guards the kernel's syscall table (reached by in-kernel dispatch
and by the hosted Linux ABI model) and any future native routing.

## Locking

The loader runs under the big kernel lock: module load and unload (by image
or by VFS path), module init and exit with their device publication and
withdrawal, device acquisition and release, and unload refusal. That is the
"Modules and extensions" path of `docs/modules/locking.md`; the `load_module`
system call is a `bkl_required` row. Each entry point carries
`smp::check_bkl("module.*")`, counted as `bkl_asserts` in
`OK_SMP_KERNEL_CHECKS` once the runtime armed its checks. No new rank is
needed:

- the kernel export table is a constant section, read without a lock;
- the module table, dependency counts and device table are BKL state;
- `load_file` takes the VFS gates (`vfs_namespace` 14, `fs_provider` 19) and
  the frame allocator (`frame` 74) inside the BKL (10), in rank order;
- the code generation counters are atomics outside the lock order: the
  publisher increments under the BKL, each CPU writes only its own word.

## Evidence

- Model: `scripts/test_module_loader.py --toolchain-root <tc>` builds the
  fixture modules (`tests/kernel/modules/`: provider, consumer, the consumer
  without its requirement, memory) with every cross compiler,
  relocates them with the host-built engine and requires byte-identical
  sections from GNU ld placing the same sections at the same addresses
  (imports defined by the linker script), plus stub decoding for far imports;
  relocation numbers are checked against `<elf.h>`. On every profile it
  also reads the import contract from the same objects with the SDK readers:

  - the consumer requires the provider;
  - the provider exports three names;
  - the consumer's imports pass `check_module_imports`;
  - the undeclared variant's imports are refused.

  `scripts/test_module_exports.py` covers the SDK export-list reader and the
  import-contract readers and check on synthesized objects of both classes
  and byte orders, and `scripts/test_module_control.py` the credential gate.
- QEMU guest (scope=hardware): the debug kernel embeds the fixture modules;
  the `module-loader` test point loads, relocates and runs them (virtual
  calls from the kernel into module code, jump tables, constructors, calls
  back into kernel exports and from one module into the other), checks the
  requires, unresolved-import, undeclared-import, ABI, dependency and
  live-object refusals, unload, reload and loading by VFS path, and requires
  every frame back. It also dispatches the actual `load_module` table handler
  with an ordinary user, a real-only root and a set-user-ID root: the first
  two are refused with permission and load nothing, the third loads. The
  `module-services` test point loads a third fixture that exercises the
  kernel memory exports (`module-services.md`). It prints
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
  Protecting module pages needs a kernel mapping layer first. GPU stage K1
  added one for module mappings on x86_64, aarch64 and ppc
  (`module-services.md`, row 3); module images are not placed through it yet.
- Module signatures, module parameters, native routing of the `load_module`
  system call and an unload request from user space.
- Liveness checks for kernel registries other than interrupt lines (timers,
  wait queues, kernel processes) once modules use them.
- Linux `.ko` images are still refused; adapting them is OS-owned work on top
  of this loader.

## Shutdown inventory

Every live native module registers one `native_module_register_shutdown`
callback during init to qualify for shutdown. It covers all devices and tasks,
even an enabled queue without a consumer. Missing callbacks, defunct owners
and failed checks refuse shutdown. Under the BKL and network gate the loader
asks for immutable capability during PREPARE and checks mutable state only
in final preflight after requests drain. Recursive checks and changes to
the inventory or device publications are refused during inspection.
It freezes the inventory on successful final inspection. `Kernel`
owns both checks and the stop walk. After IRQ retirement it stops attached
playback, platform input and the extension before calling the loader once
in descending slot order. An attached driver must tolerate the earlier
service reset. An unacknowledged reset prevents a clean storage seal.
The loader prints `OK_MODULE_SHUTDOWN phase=… module=…` before each
synchronous call. Each module must bound its own waits. A hung callback
leaves its name on the console and prevents further progress. Native
callbacks cannot be cancelled safely. A returned stop failure leaves the
inventory sealed. The loader continues independent stops and returns the
first failure. No ordering between dependent drivers is guaranteed. Retain references and
storage, avoid exit or unload, and return reset failures. An owner delegated
to the distribution checks that delegation and leaves storage usable for seal.
