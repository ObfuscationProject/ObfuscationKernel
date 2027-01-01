# aarch64

The `aarch64` profile has a native EL1/EL0 execution backend for QEMU virt
with GICv2, in addition to the architecture-neutral model tests.

## Boot and platform

- `boot.S` supplies the Linux `Image` header, accepts EL1 or EL2 boot entry,
  enters EL1, establishes the kernel stack and clears `.bss`.
- `platform.cpp` supplies PL011 serial I/O, RAM framebuffer and virtio input.
- `linker.ld` places the kernel at `0x40080000`.
- `ops.cpp` provides statically selected architecture instructions.

## Driver domain

The opt-in [liblinux worker](../modules/liblinux.md) executes at EL1t
with a private TTBR0, VBAR and SP_EL0. The exception frame on SP_EL1
survives a worker stack fault. Local invalidation on both switches drops
global native translations as well as domain entries. The fixture uses
general registers only, with FP access disabled during the slice.
The supervisor handles SVC 0x81, the physical timer PPI and GICv2
device interrupts. The NIC uses a dedicated modern virtio-mmio slot.
A domain with a PCI function of its own has a page directory for the
gigabyte from 0x80000000. Its registers are Device-nGnRE and write
combining memory is Normal non-cacheable.

## Native execution

`execution.cpp` and `execution.S` implement `ok::arch::execution`:

- 4 KiB user pages, 39-bit virtual addressing, TTBR0 address-space switching,
  explicit MAIR/TCR setup and TLB invalidation.
- User window `[0x10000, 0x40000000)` with automatic layout based at
  0x10000000. Low MMIO blocks are non-global and private to kernel ASID 0.
  Traps restore the kernel root before accessing devices. User pages enforce
  read-only and execute-never permissions; writable executable mappings fail.
- Real EL0 entry using `eret` and synchronous return to the original kernel
  stack on `svc`, architectural physical timer IRQ 30, or CPU fault.
- SVC number in `x8`, arguments in `x0` through `x5`, return value in `x0`.
- Saved `x0` through `x30`, SP, PC, NZCV, all 32 SIMD registers, FPCR/FPSR,
  TPIDR_EL0 and TPIDRRO_EL0. The shared frame's register slot 31 stores FPCR
  in its low 32 bits and FPSR in its high 32 bits; `fs_base`/`gs_base` store
  the two thread-ID registers. [Repeated identity calls](../qualification/SYSCALL_RETURN.md)
  can retain Q registers. FPCR and FPSR still switch on every entry.
- Fault classification from ESR_EL1/FAR_EL1, safe user-copy validation across
  every requested page, and stable generation-checked address-space handles.

Every CPU executes user code through its own `CpuBlock` (`TPIDR_EL1`) under
per-CPU ASIDs (`docs/modules/smp.md`). Each address space owns a level-1
root, a level-2 directory and one level-3 table per populated 2 MiB, all
allocated from the runtime's table storage and released with the space; the
slot table is fixed (`fixed_space_slots`) and its storage never moves, so the
entry path validates a space inside its user window without taking a lock.
Walkers use acquire loads for newly linked tables. A write-to-execute switch
clears the leaf and drains old writers before cleaning the page and broadcasting
the instruction-cache invalidation. Only then is the executable leaf installed.
Application backing pages belong to the caller; the backend owns page tables
only.
Every root also links the kernel mapping window (`0x80000000`, 64 MiB of
4 KiB pages, `docs/modules/module-services.md`) at entry 2. The MAIR adds
Normal non-cacheable (index 2) and Device-nGnRE (index 3) for it. The window's
first mapping turns the kernel's own translation (`kernel_root`, MMU and both
caches) on when `initialize()` has not run yet, as in debug kernels whose test
points map before the runtime starts; `initialize()` then accepts that state.
The initial identity layout assumes QEMU virt RAM in `[0x40000000, 0x80000000)`
and MMIO below `0x10000000`; it does not discover memory from a device tree.
GICv3, SVE and general physical-page allocation remain future work. This is a native mechanism, not a claim of complete POSIX conformance.

## Hardware acceptance test

From the kernel repository:

```sh
python3 scripts/test_native_aarch64.py --toolchain toolchains/aarch64-elf
```

The standalone test builds independently of xmake configuration and runs
QEMU twice, entering at EL1 and EL2. It executes actual EL0 machine code and
checks SVC registers, TLS, SIMD/FPCR preservation, distinct physical backing
at the same virtual address, timer preemption of a non-cooperative loop,
supervisor isolation, read-only/NX/unmapped faults, invalid instructions,
user-copy bounds and kernel TTBR0 restoration. Both runs use two CPUs by
default (`--smp`). One secondary, started through PSCI, first runs EL0 code
under its own ASID through a remap shootdown and its next entry
(`OK_NATIVE_SMP`), then takes a GIC SPI routed to it (made pending through
GICD_ISPENDR) in EL0 and in its idle wait, holds the kernel lock across a
device wait that the boot CPU's top half ends while it spins in
`lock_kernel_serving_interrupts()`, and retargets its line away
(`OK_NATIVE_GIC cpus=2`). Last, it polls in a free syscall (mode
`KERNEL_FREE`) while the boot CPU holds the kernel lock across a device wait
for the SPI routed to it; the poll runs the top half whose IPI ends that wait
(`free_poll_serve=pass`). With `--smp 1` the boot CPU's interrupt wait takes
the SPI instead (`OK_NATIVE_GIC cpus=1`). Successful runs emit
`OK_NATIVE_TEST_PASS scope=hardware architecture=aarch64`; serial logs are
written under `build/native-tests/aarch64`.

`xmake qemu-test` separately validates the standalone debug kernel, while the
OS integration tests validate applications linked against the exported SDK.
Metadata model tests do not substitute for either execution path.
