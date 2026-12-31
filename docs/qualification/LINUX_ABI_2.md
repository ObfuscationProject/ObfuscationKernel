# Dynamic Ubuntu programs on x86_64

## Scope

The guest ran the host's Ubuntu 24.04 x86_64 programs, interpreter and
shared libraries on a disposable journalled ext4 root. The kernel and the
ObfuscationOS maintenance image were separate debug builds joined through
module ABI 110. QEMU used TCG, one CPU, virtio block and no network card.
The socket endpoints both ran in the guest. These checks do not cover
physical hardware, the other nine guests or a distribution install.

The baseline and changed kernels had temporary logging at Linux result
encoding in a scratch copy. The log recorded PID, syscall number, negative
result and the first three argument words. This covers errors passing through
that function. A fast return that writes a register directly can bypass it.
The counts include the bash process running each script and its children.
They exclude the separate musl probe. Logs and host binaries are not
repository inputs.

## Workloads

Use a fresh disk for each run. Stage the maintenance root with the OS
`tools/mkext4.py` in journalled mode at 256 MiB. Insert the programs at
`/usr/bin`, their `ldd` dependencies at the reported absolute paths,
bash at `/bin/sh` and the Python 3.12 standard library with the dependencies
of its extension modules. Supply local passwd and group records, files-only
NSS, an empty Git template directory and a writable home. Include GCC's
cc1, collect2, plugin, startup objects, libraries, stdc-predef.h, as and ld.
Check the disk with `e2fsck -fn` and compare the programs read back through
debugfs to the originals. Run each script with bash, errexit and pipefail,
`LC_ALL=C`, `PATH=/usr/bin:/bin`, `GIT_PAGER=cat` and bytecode writes off.
Check output and a separate shell success marker. The input file contains
three lines, `red 2`, `blue 3` and `red 5`, each ending in a newline.

All 18 cases exited zero on both kernels with their required data present.
The first GCC disk lacked stdc-predef.h. Adding it to the image let the
baseline complete the build. The counts below use that repeat for GCC.
No kernel fix was needed for that failure.

| Program | Use | Before | After | Limits |
| --- | --- | --- | --- | --- |
| ls | Long listing of the input | 19 bytes, warning about an unimplemented function | 19 bytes, no warning | No ACL or label data |
| Other coreutils | mkdir, cp -p, ln -s, stat, mv, cat, rm -r | Size and contents matched | Same | No attribute preservation |
| bash | Command substitution, test and pipeline to tr | 42 and PIPELINE | Same | Noninteractive |
| grep, sed, awk | Match line numbers, substitute colours, sum by key | Lines 1 and 3, green, 7 | Same | C locale |
| find | Find a regular file and run wc -l | 3 lines | Same | Small tree |
| tar, gzip | Create and extract, compress and decompress | Both cmp checks passed | Same | No archive xattrs |
| git | Init, add, status and cached diff --stat | Three insertions | Same | Local index only |
| perl | Sum numeric fields | 10, time returned ENOSYS | 10, time succeeded | No external modules |
| make, gcc | Shell recipe and compile, link and execute a C program | make-ok, gcc-ok | Same | Minimal headers and one translation unit |
| Python subprocess | Capture echo output | child | Same | One child |
| Python threading | Start, append and join | [42] | Same | One worker |
| Python asyncio | Await a timer | async-ok | Same | No load test |
| Python sqlite3 | Create, insert, commit, close and reopen | [(42,)] | Same | Single connection at a time |
| Python socket | Connect and send over IPv4 loopback | tcp-ok | Same | No external traffic |

## Error inventory

| x86_64 number | Caller | Before | After |
| --- | --- | --- | --- |
| 334 rseq | glibc startup across the workloads | 62 ENOSYS | No errors seen |
| 201 time | Perl with an output pointer and five Python startups with NULL | 6 ENOSYS | No errors seen |
| 192 lgetxattr, 194 listxattr | ls | One ENOSYS each | One EOPNOTSUPP each |
| 196 flistxattr | cp -p | One ENOSYS | One EOPNOTSUPP |

Linux on an attribute-capable host filesystem returned ENODATA for a
missing user attribute and an empty list. The guest providers cannot store
attributes. The Linux manual pages for getxattr, setxattr, listxattr and
removexattr permit ENOTSUP in that case. ENOTSUP and EOPNOTSUPP have the
same value. Returning success on a change would risk silent metadata loss.

Other observed pairs were close and fcntl EBADF, lseek and fadvise64
ESPIPE, ioctl ENOTTY, wait4 ECHILD, mkdir EEXIST, readlink EINVAL or
ENOENT, access, connect, statfs and newfstatat ENOENT, and openat ENOENT
or ENXIO. One timed futex wait returned ETIMEDOUT on a successful join
workload. These include optional file and service lookups, probes of closed
descriptors and a shell without a controlling terminal. Host spot checks
reproduced the descriptor, terminal, pipe and non-link errors. No other
incompatible errno was established. Pointer values alone do not establish
which file every lookup named.

The first runs reported `held_asserts=9` for the TCP exchange. The transfer
held the network service gate as a local operation, and the check accepted
only a whole transaction. The check knows both now, and the counter stays 0.

## Targeted checks

Run `python3 scripts/test_linux_rseq_xattr.py` for simulated memory,
profile numbers, O32 stack input, target time layouts and interruption
checks. Build [the guest probe](../../tests/linux/rseq_xattr.c) with
static musl. With the SysToolchain compiler prefix in `B`, the musl
sysroot's usr directory in `S` and a scratch directory in `TMPDIR`, use

```sh
"${B}-gcc" -std=gnu11 -O2 -Wall -Wextra -Werror -fno-pie -static -nostdinc \
  -isystem "$S/include" -nostdlib -D_REENTRANT "$S/lib/crt1.o" "$S/lib/crti.o" \
  tests/linux/rseq_xattr.c -Wl,-z,noexecstack "$S/lib/libc.a" -lgcc "$S/lib/crtn.o" \
  -o "$TMPDIR/probe"
"${B}-elfedit" --output-osabi GNU "$TMPDIR/probe"
"$TMPDIR/probe" --rseq-only
```

The OSABI tag selects Linux for this static probe. The host control skips
the guest filesystem expectations. Run the full probe with no arguments
in the guest. It checks CPU fields, a timer interruption of an x86_64
critical section, thread, fork and exec state, raw time copyout and all
twelve attribute calls. Negative controls include an O_PATH descriptor
and a dangling symlink. See the
[syscall limits](../modules/syscalls.md#linux-restartable-sequences).

The uninstrumented x86_64 debug build passed standalone boot and the OS
SDK build. With one virtual CPU the guest ran all 18 workloads and the
probe successfully. With two virtual CPUs it repeated the probe and the
Python threading, subprocess, asyncio and loopback cases successfully.
CPU migration is covered by the model. These runs did not force migration.
The remaining nine profiles were compiled and linked in debug mode only.
