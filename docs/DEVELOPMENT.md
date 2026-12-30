# Development Standard

The project language, comments, commit messages, and documentation are English.

## Code Style

- Use C++23.
- Prefer clear module boundaries over broad global state.
- Keep RTTI enabled.
- Use concepts/templates and static dispatch for architecture operations,
  scheduler policy selection and other high-frequency paths.
- Use virtual interfaces only at runtime device, filesystem and module-service
  boundaries where implementations can actually change at runtime.
- Preserve all ten architecture profiles; share mechanisms through typed policies
  instead of coupling generic code to x86_64.
- Return `ok::Status` or `ok::Result<T>` from kernel module operations.
- Keep `okernel` freestanding: no hosted STL containers, hosted heap allocation,
  exceptions, libc calls, or external C++ runtime dependencies. Kernel-owned
  physical/page/object allocation is permitted under the contract below.
- Keep comments short and reserved for non-obvious behavior.
- Do not introduce architecture-specific code into generic modules.

## Error Handling

Kernel APIs do not throw exceptions. Public module methods return `Status` or
`Result<T>`. A caller must check the result before dereferencing values.

## Kernel allocation contract

Kernel-owned allocation must be fallible and return `Status`/`Result`; do not
introduce implicit `new`, hosted allocation or exceptions. Each allocator must
define its owner, accounting limit, allocation context and reclamation condition.
Check sizes, alignment and capacity before publishing an allocation. Capacity
failure must leave existing owners and accounting intact; never silently truncate
a supplied physical memory map. Reservations override usable RAM declarations.

`FrameAllocator` metadata (range table, free bitmap, one `PageDescriptor` per
frame) is sized from the supplied map and lives in caller-owned storage; at boot
it is carved from discovered RAM. The frame lock protects physical ownership
and outstanding user promises. Pressure can reclaim clean, unpinned file
pages outside that lock without issuing I/O.
`ChargeAccount` charges are per owner with an explicit limit; a charge failure
is distinct from exhaustion. Ownership handles carry the allocator identity and
a generation; callers must retire all mappings, references and I/O pins before
release. Bookkeeping does not prove those external lifetimes have ended. The
allocator must outlive its handles and cannot be copied or moved.
Reinitialization requires all frames and promises to be released.

Boot RAM and reservations are discovered on every profile and the frame
metadata is carved from them. `SlabAllocator` is the kernel object allocator
under this contract: owned by the `MemoryManager`, charged per page and per
owner, with `boot`/`kernel`/`atomic` contexts and an atomic frame reserve, and
returning empty pages to the frame allocator. Keep device work out of direct reclaim.
The optional [pressure policy](modules/memory-pressure.md) handles
unfunded user faults at housekeeping boundaries. IRQ and SMP callers
remain responsible for synchronized reference, TLB and DMA retirement.

## Architecture Work

Each architecture must provide:

- An `ArchTraits` specialization.
- A static `NativeInstructions<Architecture>` backend satisfying the architecture
  instruction concept; `ArchOperations` selects the configured target at compile time.
- Interrupt entry and return strategy.
- User-mode entry strategy.
- Memory-management constants and page-table model.
- A QEMU debug test path.
- Documentation under `docs/arch/`.

## Tests

Every new module feature needs debug-kernel coverage that is reached through
`kernel_main` and validated by `xmake qemu-test` for bootable system targets.
Architecture features need either direct debug test coverage or a documented
qemu-system test until that architecture has a bootable `kernel.bin`.

Debug-only test points live behind `OK_ENABLE_TEST_POINTS`, which xmake defines
only in debug mode. QEMU tests require debug mode and fail if the kernel does
not emit `OK_MODE debug` and a non-zero `debug_test_points` count.

Before submitting architecture-sensitive changes, run:

```sh
xmake f -c -y -m debug -a x86_64
xmake -y -b okernel
xmake qemu-test
```

Hosted and QEMU runners live in `scripts/test_*.py`. `scripts/hosted_suite.py`
classifies every one of them, and `xmake hosted-test --output=DIR` (a new
directory outside the source tree) runs the self-contained set; `--toolchain-root=DIR` (a directory holding the ten
SysToolchain `<triple>/` trees) adds the cross-compile and per-architecture QEMU
probe runners, `--ext4-fixture` builds the clean journalled ext4 image with
e2fsprogs and adds the runners that take it, and `xmake hosted-test --list`
shows each runner's class, the inputs of those it cannot run and the reason
for each quarantined runner. The suite refuses an unclassified runner with
required arguments. `xmake native-probe` runs the configured architecture's
QEMU execution probe with the SysToolchain compiler and QEMU. CI runs both.

Runners that build from a retained source snapshot copy `include/`, `src/` and
`tests/` (`hosted_closure.SNAPSHOT_TREES`) or the quoted include closure of the
files they name (`hosted_closure.include_closure`), never the checkout root.
When a runner lists kernel sources explicitly, check the link closure when a
generic `src/` unit gains a dependency, and give hosted execution mocks every
function of `ok::arch::execution` the runtime calls.

### Hosted build time

The suite shares GCC objects under `OUTPUT/objects`. Pass `--no-cache` to
`scripts/hosted_suite.py` for a direct build, or `--object-store DIR` to
reuse a trusted directory outside the checkout. Standalone runners opt in
with `OK_HOSTED_OBJECTS` set to an absolute directory. Use `--cache-mib N`
only for a private job store, once the suite owns all its writers.
All links, executions and result checks run on cache hits.

The eleven CI shards use `scripts/hosted_times.json`. Update cold seconds
from the uploaded `hosted-times-*` summaries, summing the ten rows for a
split runner. Move a newly measured name out of its estimate group.
Keep `PROFILE_GROUPS` in `scripts/hosted_schedule.py` limited to runners
whose ten separate `--arch` invocations cover the entire default invocation.
Use `--only NAME --shard I/11 --ext4-fixture` to repeat the CI selection
or omit `--shard` to run the whole model. See the
[timing and coverage notes](qualification/HOSTED_CI_TIME.md).

## Repository boundaries

ObfuscationKernel exports an architecture/mode-specific SDK with native headers,
UAPI, core and boot libraries, linker script, image and manifest. ObfuscationOS
consumes these artifacts, including when linking its own early-boot extensions.
Do not introduce an embedded kernel checkout in the OS repository.

Core mechanisms, platform support, native extension interfaces, the basic
compositor and kernel diagnostics belong here. Distribution desktop/session
policy, external modules/drivers, Linux driver adapters and ordinary applications
belong in ObfuscationOS. Extension lifecycle callbacks are not a reason to make
the kernel depend on a distribution class or application name.

Model tests must identify their scope. Booting a test in QEMU does not turn
metadata/page-table/scheduler model checks into hardware execution tests. Keep
real trap delivery, address-space isolation, application execution and module
relocation as separate acceptance milestones.
