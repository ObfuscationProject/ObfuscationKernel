# Linux dynamic images and shared-object mappings on ten profiles

Slice of `feat/shared-loader-support`, the kernel pairing of ObfuscationOS
WT3.1 `feat/shared-musl-loader` (OS `docs/qualification/SHARED_MUSL_LOADER.md`
holds the gap survey and the guest results).

## What changed

- `include/ok/abi/linux_dynamic_exec.hpp`: `DynamicExec<Profile>` admits a
  Linux dynamic main program (ET_EXEC or ET_DYN with one `PT_INTERP`; an ET_DYN
  also needs the `PT_PHDR` musl derives its load bias from)
  and its interpreter (ET_DYN, no `PT_INTERP`) for each of the ten profiles,
  selected at compile time. It replaces the x86-64-only `X86DynamicExec`.
  Every image keeps W^X loads, page-disjoint `PT_LOAD` segments, a
  nonexecutable `PT_GNU_STACK` and exact readable mappings for `PT_PHDR`,
  `PT_DYNAMIC`, `PT_INTERP` and `PT_TLS` (a TLS zero fill may not escape the
  loads; a `PT_TLS` without file bytes needs no offset/address congruence, as
  the RISC-V linker emits for `.tbss`-only programs). `PT_NOTE`, `PT_GNU_EH_FRAME`, `PT_GNU_PROPERTY` and the processor
  records each profile's linker emits (ARM `EXIDX`, RISC-V attributes, MIPS
  `REGINFO`/`OPTIONS`/`ABIFLAGS`) are admitted as file metadata; anything else
  is refused.
- The interpreter path comes from the image: absolute, NUL-terminated, no
  embedded NUL, at most 255 bytes, inside the 64 KiB admission prefix. It is
  resolved like any path (`/lib/ld-musl-<arch>.so.1` is a symlink to
  `/usr/lib/libc.so` in the OS image); the old pinned x86-64 path is gone.
  Main ELF `EI_OSABI` 3 still selects the Linux personality.
- Load biases: an ET_DYN main program maps at `layout_base + 32 MiB`, the
  interpreter at `layout_base + 512 MiB` (x86 and the other `0x40000000`
  windows: `0x42000000` and `0x60000000`, as before on x86-64; arm32 and
  aarch64: `0x12000000` and `0x30000000`). An ET_EXEC main program keeps its
  link address, on x86_64 down to `user_begin` at `0x10000`. These are fixed qualification addresses; there is no ASLR.
  The auxiliary vector carries `AT_BASE`, the relocated `AT_PHDR`/`AT_ENTRY`
  and `AT_RANDOM` on every profile (`encode_auxv` was already generic).
- `mmap`/`mprotect`: Linux-personality processes may request `PROT_EXEC` or
  `PROT_READ | PROT_EXEC`; `PROT_WRITE | PROT_EXEC` fails with `EACCES`. A
  private file mapping's pages wholly beyond EOF are staged inaccessible
  instead of refusing the call (musl's `map_library` reserves the whole span
  first). See [NATIVE_VM](NATIVE_VM.md).
- MIPS o32/n64 and PPC e500v2 private ELF admissions take a linkage role
  (static executable, dynamic executable, interpreter); the default role keeps
  every earlier refusal; the PPC attribute record may also name the
  struct-return convention (r3/r4 or memory), which libstdc++ and musl built
  by powerpc-eabi GCC carry. The loader derives the role from the image and also
  admits the MIPS interpreter's ABI-flags record. The PPC soft-float attribute
  proof covers the main program only: a shared libc's section table lies
  beyond any bounded prefix. `dlopen`ed objects are mapped by user space and
  are not admitted by any kernel check.

## Tests

| Test | Scope | Result |
| --- | --- | --- |
| `scripts/test_linux_dynamic_exec.py` | model: synthesized PIE/ET_EXEC/interpreter images per profile with negative controls; optional real musl PIE and `libc.so` | ten profiles pass; the 30 OS-built programs (three per profile) pass with their `libc.so` |
| `scripts/test_native_vm.py` | model: `check_linux_executable_and_eof_mappings` (musl's map_library sequence, W^X, native refusal) and the changed past-EOF case | ten profiles, both fork variants |
| `scripts/test_native_signal_mips_o32.py`, `scripts/test_native_signal_mips64_n64.py` | model: linkage roles; o32 also admits the real mips `dyn-hello` and `libc.so` | pass |
| `scripts/test_ppc32_elf_linkage.py` | model: PPC linkage roles | 14 checks pass |
| `xmake -b okernel`, `xmake -b kernel-sdk` | build and SDK export | ten profiles |
| `xmake test` | QEMU boot (fast lane) | x86_64, arm32, ppc: 2/2 each |
| OS `xmake shared-musl-test` against these SDKs | QEMU guest execution: ld.so startup, `dlopen` with dynamic TLS, threads with deferred cancellation, missing-interpreter rollback | ten profiles, 60/60 checks (OS `SHARED_MUSL_LOADER.md`) |

Kernel `52fa35d` (code identical to the branch head), SysToolchain 0.1.0,
QEMU 10.2.0. Receipts: ObfuscationEvidence
`receipts/ObfuscationKernel@52fa35d/feat/shared-loader-support/`.

## Limits

- No ASLR, no `PT_GNU_RELRO` enforcement by the kernel (musl seals RELRO
  itself with `mprotect`), no `DT_TEXTREL` support: W^X stays, so musl fails
  `dlopen` of a text-relocated object cleanly.
- A process has at most 64 VM areas (`max_memory_areas`, 16 before this
  branch: a C++ program on dynamic musl ran out at its fourth `std::thread`,
  each thread holding a stack and a guard page); beyond that `mmap` fails
  with `ENOMEM`.
- Past-EOF pages fault with `SIGSEGV`, not `SIGBUS`.
- Module ABI: these changes touch exported headers (`include/ok/abi`,
  `include/ok/user`), so the branch takes module ABI 89 over display-input's
  88 (`modules.md`). UAPI stays 0.17.0: no UAPI header changes.
