# Userland Development

This document describes the native C UAPI 0.24.0 for freestanding programs
and ABI tests. Linux personalities have separate syscall tables.

## Public UAPI

Downstream code should include:

```c
#include <ok/uapi/syscall.h>
```

This header is C-compatible and exposes:

- `OK_UAPI_VERSION_*` version macros;
- `OK_SYS_*` syscall numbers, including reserved numbers and native-only calls;
- `OK_E*` errno values returned as negative syscall results;
- file, access, memory-map, fcntl, seek, `arch_prctl`, futex, and file-mode
  constants;
- native 0.1.x structs: `ok_timespec`, `ok_timeval`, `ok_iovec`, `ok_stat`,
  `ok_rlimit`, and `ok_sysinfo`.

The [event queue](modules/event-queue.md) uses `ok/uapi/event_queue.h`.
The [window service](modules/window-service.md) uses `ok/uapi/window.h`.
All roles must CONNECT with `OK_WINDOW_UAPI_VERSION` (3). Other versions
fail with EOPNOTSUPP. Read whole 56-byte `ok_window_event` records.
Popup and candidate CONFIGURE events include fitted coordinates.
Service roles stay with the live opening process. The root manager
designates the shell and input method separately. Designate the next
open before the child opens the node to use the service reserve.
The shell owns layers and task requests. The program and engine authenticate their private socket
peers against a 64-bit field. The kernel offers one press at a time and
orders engine decisions and program dispatch by serial. See the
[field contract and example](modules/window-service.md#text-fields-and-keys).
Terminals can opt into [PTY fields](modules/window-service.md#pty-fields)
of window interface version 3. Use `BEGIN_PTY_FIELD` on the window
connection with the master's descriptor and `WRITE_PTY_TEXT`
with the returned generation for every conversion, including retries.
Keep private and unsupported terminals on direct input.
The manager can inspect picture readiness, shell ownership, engine
connection and activity with `GET_DESKTOPS`. `RETIRE_SHELL` withdraws
the observed shell generation without ending the desktop. Use
`GET_BUDGET` before sizing pictures. CREATE_BUFFER rejects ordinary
pictures above the permanent two-picture limit with EOVERFLOW. Shell
layers and candidates have a share of their own for two pictures. The child event syscall
is separate from these ioctls.

The roadmap tests compile this header into the kernel test path and assert that
the constants and native struct layouts match the C++ kernel implementation.

## Syscall ABI

All ten native backends use the common syscall number table. The register
contract is:

| Profile | Entry instruction | Number | Arguments 0–5 | Result |
| --- | --- | --- | --- | --- |
| i386 | `int 0x80` | `eax` | `ebx`, `ecx`, `edx`, `esi`, `edi`, `ebp` | `eax` |
| x86_64 | `syscall` | `rax` | `rdi`, `rsi`, `rdx`, `r10`, `r8`, `r9` | `rax` |
| aarch64 | `svc #0` | `x8` | `x0..x5` | `x0` |
| arm32 | `svc #0` | `r7` | `r0..r5` | `r0` |
| rv64, rv32 | `ecall` | `a7` | `a0..a5` | `a0` |
| loongarch64 | `syscall 0` | `a7` | `a0..a5` | `a0` |
| mips | `syscall` | `v0` | `a0..a3`, `t0`, `t1` | `v0` |
| mips64 | `syscall` | `v0` | `a0..a5` | `v0` |
| ppc | `sc` | `r0` | `r3..r8` | `r3` |

Successful calls return a non-negative value. Failed calls return `-OK_E*`.
Unknown or intentionally unsupported calls return `-OK_ENOSYS`.
This is the Obfuscation UAPI, not the platform-specific Linux ABI. In
particular, MIPS does not signal errors through `a3`, and PPC does not use
`CR0.SO`. The OS libc shim converts negative syscall results into `errno`.

## Stable For 0.1.x

The following areas are intended to remain stable across 0.1.x:

- syscall number assignments in `ok/uapi/syscall.h`;
- negative errno return convention;
- descriptor constants and memory-map flags exposed by the UAPI header;
- native layouts for `ok_timespec`, `ok_timeval`, `ok_iovec`, `ok_stat`,
  `ok_rlimit`, and `ok_sysinfo`.

`OK_SYS_OK_DEBUG` (1024) and `OK_SYS_LOAD_MODULE` (1025) reserve numbers
for the trusted kernel table. In both debug and release builds native
programs receive `-OK_ENOSYS` (-38) for either call, including as root.
No user arguments are read. See [module authority](modules/native-module-loader.md#authority).

## Implemented Syscall Groups

The trusted-buffer kernel/model table handles the calls below. Only the checked
subset listed in [Native execution](NATIVE_EXECUTION.md) is exposed to actual user
programs; internal model support does not imply native syscall support:

- descriptor I/O: `read`, `write`, `pread64`, `pwrite64`, `readv`, `writev`,
  `lseek`, `fsync`, `fdatasync`, `truncate`, `ftruncate`, `close`, `close_range`,
  `dup`, `dup2`, `dup3`, `fcntl`, and `ioctl`;
- paths and metadata: `open`, `openat`, `creat`, `stat`, `lstat`, `fstat`,
  `newfstatat`, `mkdir`, `mkdirat`, `unlink`, `unlinkat`, `rmdir`, `chdir`,
  `fchdir`, `getcwd`, `access`, `faccessat`, `faccessat2`, `getdents`, and
  `getdents64`;
- clocks and identity: `getpid`, `getppid`, `gettid`, uid/gid queries,
  `clock_gettime`, `clock_getres`, `nanosleep`, `clock_nanosleep`,
  `gettimeofday`, `time`, `uname`, `getrlimit`, `prlimit64`, and `sysinfo`;
- startup/runtime probes: `brk`, `mmap`, `mprotect`, `munmap`, `arch_prctl`,
  `futex`, `getrandom`, `set_tid_address`, `set_robust_list`, `rseq`,
  `rt_sigaction`, `rt_sigprocmask`, `sched_yield`, `exit`, `exit_group`, and
  `umask`.

Linux images with a usable user counter receive a versioned
[clock helper](qualification/PC_DEADLINES_USER_CLOCK.md) through
`AT_SYSINFO_EHDR`. The ordinary clock calls remain available on every profile.

The native runtime implements `fork`, `execve`, `wait4`, `pipe` and `poll` against
the canonical scheduler resources. Native parents can poll a process-local
[child event descriptor](modules/process-resources.md#native-child-events).
The internal trusted-buffer table retains its separate model handlers.

## Native ABI Notes

Native real/effective/saved UID/GID setters and getters are separately
advertised by the strict SDK credential capability. See
[Native process credentials](qualification/NATIVE_CREDENTIALS.md) for authorization, the
single-live-thread restriction and the checked-copy contract.

`ok_stat` is the native 0.1.x metadata layout. Its `type` field uses
`OK_NODE_*`, while `mode` carries Unix-style type and permission bits such as
`OK_MODE_REGULAR`, `OK_MODE_DIRECTORY`, and `OK_MODE_PERMISSION_MASK`.

`uname` currently writes a kernel-native structure rather than a Linux libc
`struct utsname`. Downstream code should prefer `OK_UAPI_VERSION_*` for feature
checks until a public `ok_utsname` layout is frozen.

Pointers, syscall arguments and the OS shim's `off_t` follow the native word
size; fixed-width UAPI integers remain the declared width on ELF32 and ELF64.
Vectored I/O accepts up to 1024 checked native-word `ok_iovec` entries and
moves the first 16 that are not empty, 4096 bytes at most. Positioned I/O leaves the shared descriptor offset
unchanged. `fsync` and `fdatasync` synchronize mounted ext4 through device FLUSH;
RAM files have no persistent backing.

The trusted-buffer `mmap` handler allocates bounded kernel memory-map records.
The native boundary implements demand-zero anonymous `mmap`, explicit
`MAP_POPULATE`, `mprotect`, partial `munmap` and `brk` through the architecture
backends. Fork shares resident private pages copy-on-write. See
[native VM](qualification/NATIVE_VM.md) for the supported protections and resource bounds.

## What Is Still Missing

ObfuscationOS supplies crt0, static linker scripts, libc wrappers, `/init` and
an external-program shell for all ten profiles. Native execution, address-space
switching and timer traps are exercised in QEMU; physical hardware validation
is separate. The retained MIPS CPUs lack hardware NX, and execution uses the
boot CPU rather than hardware SMP. See [Native execution](NATIVE_EXECUTION.md)
for platform limits.

Persistent ext4 roots use real Virtio disks on i386, x86_64, arm32, aarch64,
rv32, rv64 and loongarch64. MIPS, MIPS64 and PPC still need block transports;
they execute userland from the boot archive. The supported ext4 subset has no
journal and requires offline recovery after an interrupted mutation.

Remaining work includes general VM and allocation, signals, threads, calibrated
clocks and blocking sleeps, sockets and broader device interfaces, dynamic
linking and full POSIX/Linux ABI behavior.
