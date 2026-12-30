# Kernel source guide

Start with [the boot loop](../src/core/kernel_main.cpp) for a system problem.
Start with [the runtime step](../src/user/runtime/entry.cpp) for a program
problem. Paths below are relative to the kernel checkout. Public kernel
declarations live under `include/ok/`. Most definitions live under `src/`.

## From reset to the first process

1. [xmake/arch.lua](../xmake/arch.lua) selects one profile. Follow
   `src/arch/<profile>/boot.S` to `kernel_main`. x86_64 also has
   `boot16.S`. Both x86 profiles use `src/arch/x86_common/platform.cpp`.
2. `prepare_memory` in [vm.cpp](../src/user/runtime/vm.cpp) calls
   [discover_kernel_memory](../src/boot/boot_memory.cpp). For firmware
   input see `src/boot/raw_handoff.cpp` and `src/boot/fdt.cpp`.
   x86 uses E820. Malta uses board data. The other boards use
   device trees, including LoongArch via EFI.
   `kernel_main` discovers power controls and the realtime source and
   initializes PCI.
3. [ok_kernel_entry](../src/core/entry.cpp) calls
   [Kernel::boot](../src/core/kernel.cpp). Look here for memory initialization,
   the initial filesystem, driver and module registration, POSIX services
   and the network stack. Debug builds also run `run_debug_test_suite`.
   With a debug extension, its self-test and start precede secondary CPU
   startup. The normal boot path calls the extension's start hook later,
   after the archive startup attempt.
4. [start_secondary_cpus](../src/smp/bringup.cpp) handles x86_64, aarch64 and
   rv64. Check the online mask before assuming another CPU runs. The other
   seven profiles run on the boot CPU.
5. If the image supplies `ok_boot_archive`, `kernel_main` starts the window
   service and calls `ok_start_userland`. In `src/user/runtime/entry.cpp`,
   `start` initializes the execution backend and attempts platform IRQ
   setup. Devices can fall back to polling. It mounts the archive, calls
   the optional `ok_boot_filesystem` hook and starts services including
   shared memory and optional playback. Follow `install_init` in
   `src/user/runtime/loader.cpp` to see how the kernel loads
   `archive.initial_program`. The distribution chooses the root and init path.
6. `desktop_loop` in `kernel_main.cpp` handles deferred interrupts, kernel
   tasks, service deadlines, input, user steps and shutdown. Follow
   `ok_step_userland` through `src/core/entry.cpp`. For another CPU read
   `src/user/runtime/smp.cpp`. For shutdown read `src/core/native_shutdown.cpp`
   and [platform power](modules/platform-power.md).

In debug mode, a successful userland start enters the loop before
the debug exit hook. In release mode, the boot CPU enters the loop
through a started extension or `kernel_gui`. If both are absent, the
console prints “Halting because no boot extension was supplied and
kernel_gui is disabled.” The CPU then halts even if the archive supplied
a program. See [the release benchmark fixture](../tests/linux/bench/fixture.cpp).
The `OK_NATIVE scope=hardware init=loaded` marker precedes user execution.

## Follow a system call

- [The loader](../src/user/runtime/loader.cpp) selects the personality.
  Check `include/ok/abi/linux_exec.hpp` and `linux_dynamic_exec.hpp`
  for Linux ELF admission. The kernel can load an interpreter. The
  distribution supplies it and its libraries.
- Start at `src/arch/<profile>/execution.S` and `execution.cpp` for trap
  state, return instructions and translations. The shared interface is
  [execution.hpp](../include/ok/arch/execution.hpp). For CPU primitives
  follow `ArchOperations` to `ops.cpp` in the selected directory.
  [Static dispatch](modules/static-dispatch.md) describes the model boundary.
- In `src/user/runtime/entry.cpp` find `run_step`, `repeat_immediate`,
  `route_linux` and `route_native`. A completed call can return directly.
  For a longer call check [dispatch_policy.hpp](../src/user/runtime/dispatch_policy.hpp),
  descriptor checks and `resume_needs_lock`. A row eligible to run without
  the big kernel lock can still need it for the actual object or wait.
- For Linux numbers start with [linux_profile_data.hpp](../include/ok/abi/linux_profile_data.hpp)
  and [linux_dispatch.hpp](../include/ok/abi/linux_dispatch.hpp).
  `ClassifiedCall` also recognizes calls outside the generated operation
  list. Check the socket and desktop codecs before concluding ENOSYS.
  For native numbers start with [syscall.h](../include/ok/uapi/syscall.h).
  See [system calls](modules/syscalls.md) and [the runtime file map](../src/user/README.md).
- For a blocked call follow its owner in `src/user/runtime/`, the ticket
  in `include/ok/sched/wait_registration.hpp` and the wake in
  `src/sched/scheduler.cpp`. Check signal interruption and retirement too.

## Subsystem entry points

| Question | Where to look first |
| --- | --- |
| Who runs next? | [Scheduler](modules/scheduler.md) in `src/sched/scheduler.cpp`. Read `include/ok/sched/run_queue.hpp` for queue selection. See `scheduler.hpp` and `SchedulerState::expire_batch` for deadlines. See [process resources](modules/process-resources.md) and [jobs](modules/process-jobs.md). |
| Who owns a page? | [Memory](modules/memory.md) in `src/memory/memory.cpp` and `slab.cpp`. For faults, COW and mappings read `src/user/runtime/vm.cpp`, `demand.inc` and [pressure](modules/memory-pressure.md) in `pressure.inc`. |
| Where does a signal go? | `src/user/runtime/signals.cpp`, `jobctl.cpp` and `timers.cpp`. See `include/ok/arch/*/signal.hpp` for frames. rv32 and rv64 share `riscv/`. |
| Which file or descriptor? | [VFS](modules/filesystem.md) in `src/fs/vfs.cpp`. Follow `src/posix/path.cpp`, `fd.cpp` and `src/sched/descriptions.cpp`. For generated files see [procfs](modules/procfs.md) and [sysfs](modules/sysfs.md). |
| Where does a write become durable? | `src/fs/page_cache.cpp`, [ext4](modules/ext4-storage.md) in `src/fs/ext4_fs.cpp` and `ext4_journal.cpp`, then [block I/O](modules/block-sessions.md) in `src/driver/block.cpp` and `include/ok/block/sessions.hpp`. For removable media see `volume.cpp`, `fat_fs.cpp` and `iso9660.cpp` under `src/fs/`. |
| What wakes a reader? | `src/user/runtime/wait.cpp`, [epoll](modules/desktop-abi.md) in `desktop.cpp`, [inotify](modules/inotify.md) in `src/fs/inotify.hpp`, [event queues](modules/event-queue.md) in `event_queue.cpp`. For [IPC](modules/ipc.md) see `pipe.cpp`, `futex.cpp`, [System V](modules/sysv-ipc.md) in `sysv.hpp` and [POSIX queues](modules/mqueue.md) in `mqueue.cpp` under `src/user/runtime/`. |
| Who owns a terminal? | [TTY](modules/tty.md) in `src/user/runtime/tty.cpp` and `pty.cpp`. Pair and foreground group changes live under `src/sched/`. |
| Which socket or interface? | [Network](modules/network.md) in `src/user/runtime/net.cpp`, `src/net/` and `include/ok/net/`. Route netlink uses `include/ok/user/linux_route_dump.hpp` and `linux_route_change.hpp`. Local sockets use `src/sched/unix_*.inc`. |
| Which CPU or interrupt? | [SMP](modules/smp.md) in `src/smp/`. [IRQs](modules/interrupts.md) in `src/interrupt/platform_irq.cpp`. See `src/arch/clock.cpp` and `realtime.cpp` for clocks. Check [lock ranks](modules/locking.md) in `include/ok/smp/lock.hpp` and [RCU](modules/rcu.md) in `rcu.hpp` there. |
| How does a driver attach? | [Drivers](modules/drivers.md) in `src/driver/`. [Built-ins](modules/modules.md) use `src/core/module.cpp`. [Native ELF](modules/native-module-loader.md) uses `module_loader.cpp`, `module_elf.hpp` and `module_exports.cpp`. See [services](modules/module-services.md) and [module files](modules/module-files.md). |
| Where are the diagnostics? | `src/core/entry.cpp` emits the boot report. Start with `tests/kernel/debug/suite.cpp` for the test points, `src/gui/gui.cpp` for the compositor and `src/rescue/shell.cpp` for the debug shell. |
| Where does a frame or event go? | [Display and input](modules/display-input.md) in `src/driver/display_seat.cpp` and `src/user/runtime/display.cpp`. [Window service](modules/window-service.md) in `src/window/node.cpp` and `service.cpp`. [Audio](modules/audio.md) in `src/audio/node.cpp`. |

## Build and evidence

The ten profiles are i386, x86_64, aarch64, arm32, rv64, rv32, loongarch64,
mips (O32), mips64 (N64) and ppc (32-bit). The build uses freestanding
C++23. CPU and scheduling policies bind at compile time. Devices,
filesystems and module services can choose providers at runtime.

The kernel owns platform support, a [basic compositor](modules/gui.md)
and [rescue tools](modules/debug-shell.md). ObfuscationOS owns its desktop,
session policy, external drivers and applications. It consumes the matching
architecture and mode from `build/sdk/<arch>/<mode>`. See
[the exporter](../tools/export_sdk.py) for manifest schema 1,
[module.hpp](../include/ok/core/module.hpp) for module ABI 108 and
[the C headers](../include/ok/uapi/) for UAPI 0.24.0.

Use `tests/host/` for models, `tests/kernel/` for in-kernel checks and
`scripts/qemu_test.py` for boot marker requirements. A model can run
inside a guest. Check the specific hardware marker or program result
before claiming trap delivery, isolation, AP startup or user execution.
See [the Linux program checklist](qualification/LINUX_PROGRAMS.md).
