# Native user runtime layout

The native runtime is one service that every online CPU runs under the big
kernel lock, except for the kernel sections it admits (`docs/modules/smp.md`),
compiled as separate translation units with one responsibility each. `runtime/private.hpp` is the only
header the units share; it declares exactly what crosses a unit boundary.
`runtime/section.hpp` is `section.cpp`'s own header, included only by
`entry.cpp`, which runs the sections it admits.

| Unit | Responsibility |
| --- | --- |
| `runtime.cpp` | Service state (entry-stack pool, syscall origins, VFS continuations, failure and shutdown state), diagnostics output, native thread preparation and retirement, syscall result encoding, process completion, shutdown, termination and release |
| `runtime/loader.cpp` | ELF admission, the initial stack (argv/envp/auxv), image installation, `/init` installation and `execve` |
| `runtime/vm.cpp` | Native page pool and backend table storage, address-space quarantine and retirement, an exiting process's memory teardown (with its seat0 retirement), mmap/mprotect/munmap/brk, fork page sharing and copies |
| `runtime/wait.cpp` | poll/select readiness waits and wait4 child waits |
| `runtime/futex.cpp` | futex wait/wake/requeue/wake-op, shared futex keys, robust lists and `clear_child_tid` |
| `runtime/pipe.cpp` | Blocking pipe read/write continuations, including vectored I/O |
| `runtime/pty.cpp` | PTY pair I/O continuations and their owners (raw and ptmx-style pairs), PTY VTIME expiry, the job-control gate of slave reads and writes |
| `runtime/tty.cpp` | Terminals: console ingress, echo and OPOST output, prepared console reads, terminal ioctls, the job-control gate of every terminal call, the terminal signal outboxes, and the SDK marker checks (docs/modules/tty.md) |
| `runtime/net.cpp` | Native and Linux UDP receive owners, TCP immediate operations, native UDP socket calls |
| `runtime/signals.cpp` | Private signal delivery, frames and waits, signal interruption of blocking calls, per-architecture signal state |
| `runtime/jobctl.cpp` | Job control: the signal generation core of every sender, kernel-originated signals and their owed retries, native SIG_DFL/SIG_IGN dispositions, parent notification, the orphaned-group pass, default stops and the settle pass, the background-terminal decision (docs/modules/tty.md section 9) |
| `runtime/timers.cpp` | Linux interval timers: `ITIMER_REAL`, `alarm` and the `timer_create` family, their expiry service and signal records |
| `runtime/interrupts.cpp` | The interrupt report (`OK_IRQ_PLATFORM`, `OK_IRQ_EVENTS`, `OK_IRQ_COMPLETIONS`, `OK_TIMER_LATENCY`, `OK_TIMERS`, `OK_SMP_CPUS`, `OK_SMP_IRQS`, `OK_NET_WAITS`, the `OK_SMP_KERNEL` lines, `OK_SMP_HOTPLUG` with the `smp_hotplug_test` knob), the lock-violation recorder and the arming of the kernel-section checks |
| `runtime/display.cpp` | Display, input and seat descriptors: seat lease ioctls, display ioctls (info, dumb buffers, present, vblank waits), event reads, dumb buffer mappings and the seat0 retirement of an exiting process (docs/modules/display-input.md) |
| `runtime/entry.cpp` | `start`/`step`, user entry through entry-stack leases, syscall dispatch, the kernel-section hook and the choke-point drain |
| `runtime/smp.cpp` | Secondary CPUs' share of the runtime: the unlocked user entry, per-CPU entries and their eviction (`prepare_eviction`, `commit_eviction`), the secondary step and the hotplug leave hook (`ok_smp_cpu_leaving`) |
| `runtime/section.cpp` | Kernel sections: the commit handler, decline accounting with its no-effect digest, the shadow comparison of identity calls; `runtime/section.hpp` holds admission, the section bodies and `run_section` (templates `entry.cpp` instantiates for the configured profile) |

Self-contained helpers that hosted tests also include stay as headers beside the
units: `native_syscall_origin.hpp`, `native_shared_capture.hpp`,
`native_syscall_restart_publication.hpp`, `native_poll_mask.hpp`,
`futex_word.hpp` (atomic futex user-word operations through
`execution::user_word`), `linux_udp_*.hpp`, `tcp_*.hpp` and `signals/*.hpp`.

Architecture signal frames, delivery, sigreturn decoding and the private
readiness state live in one `include/ok/arch/<arch>/signal.hpp` per
architecture (`i386`, `x86_64`, `aarch64`, `arm32`, `riscv` for rv32 and rv64,
`loongarch64`, `mips`, `mips64`, `ppc`); `runtime/private.hpp` selects the
configured one.

Rules:

- A helper used by one unit stays in that unit's anonymous namespace; only
  cross-unit entities are declared in `runtime/private.hpp`. Public entry points
  stay declared in `include/ok/user/`, `native_lifecycle.hpp` and
  `signals/private_signal_scheduler_relocation.hpp`.
- All runtime state is constant-initialized. The kernel never runs static
  constructors, so no runtime object may carry an `.init_array` entry.
- Hosted tests reach private state by compiling every unit as one translation
  unit through `tests/host/native_runtime_units.hpp`; runner scripts exclude
  `src/user/runtime.cpp` and `src/user/runtime/*.cpp` from separate compilation.
- New code goes into the unit that owns its responsibility. Headers under
  `src/user/` are self-contained (`#pragma once`); textual fragments included in
  the middle of a namespace are not reintroduced.
  `scripts/check_runtime_split.py` enforces both and keeps `runtime.cpp` from
  regrowing.
