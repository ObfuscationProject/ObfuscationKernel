# Kernel worktrees

This plan tracks the joined batch 5 tree. The [source guide](ARCHITECTURE.md)
maps current code. See [module history](modules/modules.md#abi-history)
for earlier SDK generations. Distribution milestones live in ObfuscationOS.

## Rules

1. Keep one topic per worktree under `wt/kernel-<topic>`. Use
   `feat/<topic>`, `refactor/<topic>`, `chore/<topic>` or the joined
   batch branch convention. Keep the original four-to-six-week limit.
   Merge before opening a successor.
2. A worktree that changes exported headers, the UAPI or the SDK manifest bumps
   `kernel_module_abi_version` once, at merge, and has a paired ObfuscationOS
   worktree that consumes the new SDK through `--kernel_sdk`.
3. The fast lane uses x86_64, arm32 (32-bit) and ppc (big-endian)
   with `xmake -b okernel && xmake test`. Before merge check all ten
   profiles, the `kernel-sdk` export and the paired OS consumer.
4. Receipts go to ObfuscationEvidence under `receipts/ObfuscationKernel@<sha>/<branch>/`.
   Per-slice notes go to `docs/qualification/`. Subsystem documents under
   `docs/modules/` describe current behavior.
5. Tests move with code. Label models `scope=model` and emulated device
   execution `scope=hardware`. Neither establishes physical hardware support.
6. Freestanding C++23, static dispatch for architecture/scheduler/hot paths,
   runtime virtual interfaces only at device/filesystem/module boundaries, the
   allocation contract in `DEVELOPMENT.md`.

## Implemented work

These are source milestones. Use the qualification notes and external
receipts for the tests run on any particular revision.

| Worktree | Current code |
| --- | --- |
| WT1.1 `mm-general` | [Boot maps, frames and slab](modules/memory.md), page promises, COW fork and process limits. Eager fork is still selectable. |
| WT1.2 `irq-wait-time` | [Platform IRQs](modules/interrupts.md), wait tickets, clocks and deadlines. Device polling remains a fallback. |
| WT1.3 `ext4-layout` | [Eight public ext4 headers](../include/ok/fs/ext4/README.md) group the implementation. Start with `layout.hpp`. |
| WT1.4 `user-runtime-split` | [Runtime units](../src/user/README.md) and architecture signal headers. The rescue applications live in `src/rescue/`. |
| Linux personality and shared loader | Profile codecs, [static and dynamic ELF](qualification/LINUX_DYNAMIC_LOADER.md), file mappings, threads and [signals](modules/syscalls.md). |
| WT2.1 `smp-bringup` and scaling | [Secondary CPUs and hotplug](modules/smp.md) on x86_64, aarch64 and rv64. Per-CPU user queues, [ranked locks](modules/locking.md) and [RCU](modules/rcu.md). |
| WT2.2 `tty-jobctl` | [Console lease, PTYs, /dev/pts and job control](modules/tty.md). Process jobs use a separate native API. |
| WT2.3 `net-core` | [IPv4 and IPv6](modules/network.md), UDP, TCP, socket waits and configuration. |
| WT2.4 `storage-durable` | [Journalled ext4](modules/ext4-storage.md), ordered data, batched transactions, checkpoints, recovery and clean shutdown. |
| WT2.5 `module-loader` | [ET_REL loader](modules/native-module-loader.md), symbol resolution, dependency holds, code publication and unload checks. |
| WT2.6 `display-input-uapi` | [Seat, display and input nodes](modules/display-input.md). [Windows](modules/window-service.md), [audio](modules/audio.md) and [descriptor services](modules/desktop-abi.md) support the OS session. |

## Joined batch 5

The SDK has module ABI 110, public UAPI 0.25.0 and manifest schema 1.
Build all consumers against the same export. A version number alone
cannot distinguish intermediate builds from the joined headers.

- [Scheduling](modules/scheduler.md) includes time-sharing attributes,
  idle CPU placement on wake, peer handoff and bounded returns. The
  [call paths](modules/syscalls.md) include queued signals, CPU clocks,
  memory locks, clone3, pidfds and file transfers.
- Linux [System V IPC](modules/sysv-ipc.md) and [POSIX message queues](modules/mqueue.md)
  have different quotas, lifetimes and wait rules. Route netlink supports
  configuration, notifications and the mq_notify thread cookie.
- [Networking](modules/network.md) includes carrier reporting, manual IPv6
  configuration, UDP shutdown and shared binds. [Procfs](modules/procfs.md)
  exposes process accounting, IPC and network state.
- [Storage](modules/filesystem.md) includes tagged requests, cached transfers,
  ext4 range operations and superblock recovery, FAT, exFAT and ISO 9660.
  [PCI](modules/drivers.md) includes function claims and message interrupts.
  [Memory pressure](modules/memory-pressure.md) is optional.

## Remaining work and checks

- Use the [Linux program matrix](qualification/LINUX_PROGRAMS.md) to
  separate missing operations from configurations that need a guest test.
  Check process exit and signal races during blocked IPC, route overflow
  and replay after interrupted storage writes.
- For changes to SMP, check AP startup, timer preemption and interrupt
  routing separately. Include a boot with a secondary unavailable.
  Seven profiles have no secondary CPU startup path.
- Keep driver qualification, disk-root policy, Linux driver adaptation,
  application workloads and desktop integration with the paired OS.
  Test standalone boot and consumption of the exported SDK separately.
- Physical-machine and release qualification need their own evidence.
  Record results against the build and profile actually exercised.
