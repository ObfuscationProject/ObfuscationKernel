# Bounded Linux positional I/O

The explicitly marked static Linux personality admits pinned `pread64` and
`pwrite64` syscalls on all ten architecture profiles. They share the ordinary
open descriptions, filesystem objects and checked native user-copy primitives.
This is a bounded bootstrap slice, not complete off64, signals, libc cancellation,
concurrent VM, async I/O, SMP or general Linux compatibility.

The raw offset is signed64: one LP64 word, adjacent slots3/4 on i386/RV32,
and an aligned pair4/5 after unused slot3 on ARM32/MIPS O32/PPC. MIPS copies
exactly stack+16 and stack+20; target byte significance determines pair order.
Negative offsets reject with EINVAL before descriptor lookup. Invalid descriptors,
nonseekable pipes/consoles and access-mode errors precede data copying.

Offsets and admitted transfer endpoints cannot exceed the target native signed
word limit (INT32_MAX for32-bit profiles). Rejection is EOVERFLOW, with no high-half
truncation. Counts above target SSIZE_MAX reject EINVAL. The adapter stages
up to 4096 bytes at a time and checks each read destination before the
provider call. A copy fault returns EFAULT before progress or the number
of bytes in completed chunks after progress. Zero-length writes never
extend the file.

Native `pwrite` writes at its supplied position. Linux `pwrite64` samples
`O_APPEND` once under the position lock. In append mode it checks the
endpoint at EOF and uses the provider's append operation. The file writer
gate keeps the reported bytes together across chunks even when another
description appends. Both policies leave the shared position unchanged on
success and failure. Close or replacement of the descriptor during the
transfer leaves the original pin in effect.

SDK/module ABI14 requires fresh producer/consumer artifacts; native UAPI0.4.0
is unchanged. Provisional SDK14 exports from different unintegrated candidates
are not interchangeable. `scripts/test_linux_positional.py --sanitize` is a
hosted model; disable LeakSanitizer explicitly where the sandbox's ptrace policy
prevents it (`ASAN_OPTIONS=detect_leaks=0`). ASan/UBSan remain active.

OS `scripts/test_musl_userland.py --require-positional` runs the cumulative public
musl probe twice and checks exact offline `/home/musl-positional` bytes `aXYZef!`
and e2fsck. The runner rejects missing, extra, truncated or altered execution
markers. Actual target execution requires the corresponding retained result;
compilation and hosted tests alone do not qualify a profile.
