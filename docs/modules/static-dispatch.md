# Static CPU operations and scheduling policy

The kernel is compiled for one ISA per build. All ten profiles remain supported:
`i386`, `x86_64`, `aarch64`, `arm32`, `rv64`, `rv32`, `loongarch64`, `mips`,
`mips64`, and `ppc`.

`ArchOperations` aliases `ArchitectureOperations<configured_architecture()>`.
Profile properties and context construction are visible to the compiler as
`constexpr` operations. Native instruction functions bind directly to the
`NativeInstructions<ISA>` specialization in that ISA's `src/arch/*/ops.cpp`.
There is no architecture-operation vtable. `ArchitectureInstructions` checks
the native backend contract; tests can supply a concrete recording backend.

Use `configured_arch_operations()` when retrieving the compiled CPU operations.
The compatibility `arch_operations(architecture)` accessor requires the argument
to match the compiled target and traps on an internal programming error.
Configuration boundaries should call `validate_architecture()` and report its
`unsupported` status before using the accessor. This interface cannot select a
foreign ISA at runtime.

`BasicScheduler<Policy>` similarly calls a concrete policy satisfying the
`SchedulerPolicy` concept. The default `Scheduler` alias uses `RoundRobinPolicy`.
The shared `SchedulerState` implementation owns control blocks and accounting;
the policy is stored by value. The scheduler cannot be copied.

Runtime registration remains appropriate for loadable modules, device drivers,
and their interrupt callbacks. This refactor does not erase those boundaries or
turn every object into a template.

`hardware_thread_count()` is profile metadata. See [SMP](smp.md) for
discovery and startup. The [native runtime](user-mode.md) enters user
mode after [the scheduler](scheduler.md) selects a thread.

Run `python3 scripts/test_static_dispatch.py` for the host checks. It compiles and
runs the same tests under each profile macro, with two different scheduling
policies and two recording architecture instantiations. The tests check all ten
profiles at compile time and reject a foreign process target before mutation.
Real target compilation and QEMU boot tests remain separate validation layers.

`ProcessManager` refers to the scheduler. `Process` and `Thread` alias
its [control blocks](process-resources.md).
