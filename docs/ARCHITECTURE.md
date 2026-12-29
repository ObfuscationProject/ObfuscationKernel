# Architecture overview

ObfuscationKernel provides mechanisms: processes, memory, files, networking,
terminals, windows and drivers' interfaces. ObfuscationOS decides how they are used.
Everything a user sees, the picture composition included, is a program outside
the kernel.

```mermaid
flowchart TB
  subgraph OS["ObfuscationOS, user mode"]
    APPS["applications, desktop shell, compositor, services"]
    LIBS["musl and okgui, or okcrt"]
  end
  subgraph ENTRY["system calls"]
    LINUX["Linux personality<br/>src/user, include/ok/abi"]
    NATIVE["native interface<br/>include/ok/uapi"]
  end
  subgraph SVC["kernel services"]
    WINDOW["windows<br/>src/window"]
    SCHED["processes, scheduler, signals<br/>src/sched, src/user"]
    TTY["terminals, pipes, sockets, epoll<br/>src/sched, src/posix"]
    FS["VFS, page cache, ext4<br/>src/fs"]
    NET["IPv4, IPv6, UDP, TCP<br/>src/net, include/ok/net"]
  end
  subgraph PLAT["platform"]
    MM["frames, slab, address spaces<br/>src/memory, src/user/runtime"]
    IRQ["interrupts, clocks, CPUs<br/>src/interrupt, src/smp"]
    ARCH["ten architecture backends<br/>src/arch"]
  end
  DRV["driver modules, built by ObfuscationOS"]
  APPS --> LIBS --> LINUX & NATIVE
  LINUX & NATIVE --> SVC --> PLAT
  DRV --> SVC
  DRV --> IRQ
```

## Where things are

| Directory | Contents | Document |
| --- | --- | --- |
| `src/arch`, `include/ok/arch` | Entry, address spaces and CPU operations of each profile | [static dispatch](modules/static-dispatch.md) |
| `src/core` | Startup, the service loop, module management | [modules](modules/modules.md) |
| `src/memory` | Physical frames, slab, entry stacks | [memory](modules/memory.md) |
| `src/sched` | Process and thread records, run queues, waits, pipes and Unix sockets | [scheduler](modules/scheduler.md) |
| `src/user` | Program start, address spaces, both system call interfaces, signals | [user mode](modules/user-mode.md) |
| `src/posix`, `src/fs` | Descriptors, path resolution, RAM files, ext4, FAT | [filesystem](modules/filesystem.md) |
| `src/net` | Protocols and sockets | [network](modules/network.md) |
| `src/window` | Desktops, windows, focus, input, the clipboard and the lock | [window service](modules/window-service.md) |
| `src/smp`, `src/interrupt` | Locks, RCU, secondary CPUs, interrupt controllers | [SMP](modules/smp.md), [locking](modules/locking.md), [RCU](modules/rcu.md) |
| `src/audio` | Playback for one session at a time | [audio](modules/audio.md) |
| `src/rescue`, `src/gui` | The rescue shell and its screen, built only with `kernel_gui` | [debug shell](modules/debug-shell.md) |

## Rules of the code

- Freestanding C++23. Architecture operations and the scheduler policy are
  selected when the kernel is built, through concepts and templates. Virtual
  interfaces exist only where a provider is chosen while the system runs:
  devices and modules.
- Kernel objects have an owner and a charge. Allocation can fail and every
  caller handles that. Fixed limits are written down with the object.
- Locks have ranks and a CPU takes them in rising order. Work that may wait does
  not hold a spin lock.

## Interfaces

Three version numbers are separate contracts:

| Interface | Consumer | Where |
| --- | --- | --- |
| Module ABI | Driver modules and boot extensions of ObfuscationOS, built for one exact SDK | `include/ok/core/module.hpp` |
| UAPI | Native programs: numbers, errors, records and device requests | `include/ok/uapi` |
| SDK manifest schema | The build of ObfuscationOS | `tools/export_sdk.py` |

Programs for musl use the Linux system call conventions of their profile. That
is source compatibility for ports. Running Linux binaries is not promised.

## Start

1. The profile's entry code (`src/arch/<profile>`) enables the kernel's CPU mode.
   i386 and x86_64 start from a BIOS disk image, the others from the image the
   board's loader starts.
2. The kernel reads its memory map (E820 or FDT), sets up the allocators, and
   finds the interrupt controllers, the clock and the way to switch the power off.
3. Secondary CPUs come online on x86_64, aarch64 and rv64.
4. The boot extension of ObfuscationOS loads the driver modules and mounts the root,
   which replays its journal if the last run ended without a shutdown.
5. The window service publishes its node and the first program, `/init`, starts.

## Architecture-Specific Operations

The architecture-independent kernel code depends on `ok::arch::ArchOperations`.
The concrete implementations are separate files:

| Profile | Implementation |
| --- | --- |
| `i386` | `src/arch/i386/ops.cpp` |
| `x86_64` | `src/arch/x86_64/ops.cpp` |
| `aarch64` | `src/arch/aarch64/ops.cpp` |
| `arm32` | `src/arch/arm32/ops.cpp` |
| `rv64` | `src/arch/rv64/ops.cpp` |
| `rv32` | `src/arch/rv32/ops.cpp` |
| `loongarch64` | `src/arch/loongarch64/ops.cpp` |
| `mips` | `src/arch/mips/ops.cpp` |
| `mips64` | `src/arch/mips64/ops.cpp` |
| `ppc` | `src/arch/ppc/ops.cpp` |

Inline assembly is used for low-level primitives such as cycle counters, memory
fences, interrupt control, halt, and early boot entry. The freestanding library
profile keeps privileged instructions guarded where they must still compile
under non-system test builds; the bootable kernel target uses the real
architecture entry files for implemented system targets.

## Distribution boundary

ObfuscationOS consumes an artifact. The `kernel-sdk` target exports a
self-contained SDK under `build/sdk/<arch>/<mode>`, and the OS checks its
manifest before it uses a header, a library or a boot artifact. Both repositories
support the same ten profiles.

The kernel keeps the window service, the display and input interfaces, essential
platform support and the rescue shell. ObfuscationOS owns the device drivers, the
compositor, the desktop, sessions and accounts. Its drivers are relocatable
modules the kernel links when the system starts.

POSIX interfaces, the Linux system call conventions and Linux driver interfaces
are three different contracts. Reading the metadata of a Linux module says
nothing about running it.

## What is tested, and what is not

All ten profiles run their own tests, the desktop and the storage paths in QEMU.
Secondary CPUs are tested on three. Models that run on the build host say so in
their output and prove no hardware behaviour. No profile has been qualified on a
physical machine. Speed against Linux is measured in QEMU
([study](PERFORMANCE_VS_LINUX.md)).
