# ObfuscationKernel

ObfuscationKernel is a freestanding C++23 kernel built with xmake.
Start with the [source guide](docs/ARCHITECTURE.md) to trace boot,
program loading, system calls and device I/O.

Each profile builds a library and a standalone image. The distribution
can supply a boot archive, an initial program and a root filesystem.
The kernel has native and Linux call paths, per-CPU scheduling, shared
memory, pipes, local sockets, [System V IPC](docs/modules/sysv-ipc.md)
and [POSIX message queues](docs/modules/mqueue.md). The
[network stack](docs/modules/network.md) handles IPv4, IPv6, UDP, TCP
and route netlink. [Ext4](docs/modules/ext4-storage.md) has separate
journalled and non-journalled writers. Support depends on the volume
features and the block provider.

The public C interface starts at [syscall.h](include/ok/uapi/syscall.h)
(UAPI 0.25.0). Kernel modules use ABI 111. Linux call numbers and data
layouts depend on the profile. See the [program limits](docs/qualification/LINUX_PROGRAMS.md)
before choosing a binary.

The optional [liblinux driver domain](docs/modules/liblinux.md) runs a
scheduled MIT Virtio network fixture on x86_64 and aarch64. The x86_64
boot CPU also runs an early MIT block fixture. Both are disabled by
default. See the [guest checks](docs/qualification/LIBLINUX.md) before
reserving test devices.

## Supported Architecture Profiles

- `i386`
- `x86_64`
- `aarch64`
- `arm32`
- `rv64`
- `rv32`
- `loongarch64`
- `mips`
- `mips64`
- `ppc`

## Quick Start

```sh
xmake f -c -y -m debug -a x86_64
xmake -y -b okernel
xmake test
```

The debug boot check looks for `OK_TEST_PASS arch=x86_64` and other
serial markers. A standalone boot does not exercise an OS desktop.

## Cross Toolchains

The default build requests `systoolchain 0.1.1` from ObfuscationRepo.
To use a local installation, set `--systoolchain_dir=DIR` at configuration.
The selected toolchain provides the cross compiler, binutils and QEMU.
See [xmake/arch.lua](xmake/arch.lua) for target triples and flags.

## QEMU Tests

```sh
xmake qemu-test
```

Use debug mode. `xmake qemu-test` builds and runs `okernel_image`.
Use `xmake qemu-test -a i386` for a temporary target change.
`xmake qemu-window-test` opens a display. Malta and ppce500 use a
serial virtual console. `xmake qemu-gui` enables the rescue GUI.

Both modes enter `kernel_main`. Debug enables `OK_ENABLE_TEST_POINTS`.
The rescue shell, file manager and task manager build with debug test
points or `kernel_gui`. Other builds link `src/rescue/disabled.cpp`.
The basic compositor is in `src/gui/`.

## Architecture Implementations

Generic kernel modules call the compile-time `ok::arch::ArchOperations` alias.
`ArchitectureOperations<A, Instructions>` uses concepts and static dispatch;
each architecture supplies `NativeInstructions<A>` under `src/arch/<arch>/ops.cpp`.
Those files provide architecture-specific cycle counters, fences, interrupt
control and halt primitives. Profile traits describe syscall and user-transition
models; native execution backends separately implement hardware trap entry/return.
Inline assembly is guarded
by compiler target macros so profile checks can still run on a normal host
compiler, while real cross builds compile the matching target assembly.

`okernel` is built as freestanding C++23 with exceptions disabled and RTTI kept
enabled. The kernel library avoids hosted containers and allocation-heavy APIs;
fixed-capacity kernel containers live in `include/ok/core/fixed.hpp`.

## Source format

C and C++ sources follow the PACE clang-format style in `.clang-format`, with
clang-format pinned to one version because releases format differently:

```bash
pip install clang-format==22.1.8
python3 scripts/format.py          # rewrite in place
python3 scripts/format.py --check  # what CI runs
```

`scripts/format.py` lists the files it leaves alone (generated headers, the SDK
contract markers and preprocessed assembly). The commit that reformatted the tree
is in `.git-blame-ignore-revs`:

```bash
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

## Documentation

- [Implementation plan (worktrees)](docs/PLAN.md)
- [Build](docs/BUILD.md)
- [Boot Profiles](docs/BOOT.md)
- [Testing](docs/testing/qemu.md)
- [Development Standard](docs/DEVELOPMENT.md)
- [v0.1.0 Roadmap](docs/ROADMAP.md)
- [Userland Development](docs/USERLAND.md)
- [Native execution and acceptance](docs/NATIVE_EXECUTION.md)
- [Validation snapshot](docs/VALIDATION.md)
- [Architecture Overview](docs/ARCHITECTURE.md)
- [POSIX Roadmap](docs/POSIX.md)
- [Architecture Notes](docs/arch/)
- [Module Notes](docs/modules/)
- [Qualification notes](docs/qualification/README.md)
- [Kernel Modules](docs/modules/modules.md)
- [GUI](docs/modules/gui.md)

## Kernel SDK and distribution boundary

Export a built architecture/mode for downstream ObfuscationOS:

```sh
xmake f -y -m debug -a x86_64
xmake -y -b kernel-sdk
```

`build/sdk/<arch>/<mode>` contains the core and boot archives, native/UAPI
headers, linker script, standalone image and a checksummed manifest. The OS
consumes this artifact and compiles its own external modules, desktop and driver
adapters; it does not embed or rebuild kernel sources. All ten kernel profiles
remain supported. See [Architecture](docs/ARCHITECTURE.md).

The host [static dispatch check](scripts/test_static_dispatch.py) uses
model backends. The secondary CPU paths are x86_64, aarch64 and rv64.
See [native execution](docs/NATIVE_EXECUTION.md) for profile limits and
[the native loader](docs/modules/native-module-loader.md) for supported
ET_REL relocations. Neither host checks nor QEMU establish physical
machine support.

## Licence

The kernel is under the GNU General Public License, version 3
([LICENSE](LICENSE)). Two sets of interface headers have terms of
their own, so that programs under other licences can use them:

- [include/ok/uapi](include/ok/uapi) is under the Mozilla Public
  License 2.0 ([text](include/ok/uapi/LICENSE)). A program that
  includes these headers keeps its own licence, open or closed. Who
  distributes a changed header publishes the changed file.
- [include/liblinux](include/liblinux) is under the MIT licence
  ([text](include/liblinux/LICENSE)).
