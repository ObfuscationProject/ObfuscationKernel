# User mode

`UserSpaceManager` and the simulated `UserModeGateway` in `src/user/user.cpp`
exercise context records. A boot archive uses a separate execution path.

1. `ok_start_userland` calls `user::native::start`. Follow `install_init`
   and `load` in [loader.cpp](../../src/user/runtime/loader.cpp).
   The [ELF rule](#elf-personality) applies after script resolution.
   The main image and its PT_INTERP loader have separate admission checks.
2. The [runtime step](../../src/user/runtime/entry.cpp) picks a thread,
   checks pending work and enters with an owned kernel stack. See
   [VM](memory.md), [signals and calls](syscalls.md) and
   [the bounded return](scheduler.md#bounded-return).
3. Inspect `src/arch/<profile>/execution.cpp` and `execution.S` for the
   actual privilege transition. The profile strings describe models.
   Both RISC-V backends install `mtvec` and return with `mret`, the
   instruction named by their user transition profiles.

| Profile | Return to user |
| --- | --- |
| i386, x86_64 | IRET, IRETQ respectively |
| aarch64, arm32 | ERET, MOVS PC, LR respectively |
| rv64, rv32 | MRET from machine mode |
| loongarch64 | ERTN |
| mips, mips64 | ERET in `src/arch/mips_common/execution_asm.h` |
| ppc | RFI |

The [program checklist](../qualification/LINUX_PROGRAMS.md) separates
source support from guest execution. The loader rejects writable executable
segments. Hardware permission checks depend on the backend.

The [low user address layouts](../design/LOW_USER_ADDRESSES.md) admit
fixed ELF segments from 0x10000 on x86_64, i386, aarch64 and rv64.
The exclusive upper bound is 0x40000000 on aarch64 and 0x80000000 on the
other three. Native links, PIE biases and automatic mmap placement retain
their bases. Both PC profiles reach the high kernel through a supervisor
branch. Copies validate user bounds and permissions and access the backing
through its direct alias.

## ELF personality

The OS linker script `lib/okcrt/user.ld` links static System V ET_EXEC
images with text, rodata and data loads. It discards notes and has no
PT_INTERP or PT_DYNAMIC. This static form is reserved for native exec on
all profiles. Static Linux ET_EXEC needs EI_OSABI 3. There is no reliable
way to identify the intended syscall set of arbitrary unmarked static
machine code, including by looking at notes or the entry address.

ET_DYN or **either** PT_INTERP or PT_DYNAMIC excludes native exec.
Only a fully admitted Linux dynamic image can run in that case. Linux
main images accept EI_OSABI 3 (version 1 on MIPS o32/n64, 0 elsewhere)
or, for dynamic linkage, System V 0 with version 0. A failed check never
tries another personality. Neither the caller, path nor interpreter can
override the main image. This rule selects a calling convention only.
The file and interpreter both need execute permission, credential and
resource checks are unchanged, and both paths enforce the same user
window and prohibit writable executable loads.

Linux ET_EXEC with PT_DYNAMIC requires PT_INTERP. ET_DYN uses a bias
of layout_base + 32 MiB. With PT_INTERP the loader runs first at its
own bias of layout_base + 512 MiB. Without it, a static PIE or the
loader itself starts at the relocated main entry. Both require a
mapped program table, PT_DYNAMIC, non-executable PT_GNU_STACK and
an executable entry. Only an interpreted PIE requires explicit
PT_PHDR. AT_ENTRY and AT_PHDR always refer to the main image.

Linux exec always emits AT_BASE (zero without an interpreter), AT_FLAGS
and AT_HWCAP2 (zero), AT_CLKTCK (100), AT_PLATFORM, AT_HWCAP and
AT_MINSIGSTKSZ. The minimum follows the profile's signal stack check.
The platform string, executable name and random bytes live on the
initial stack. The per-exec snapshot includes their pointers and the
optional clock ELF address. Procfs adds the same constant suffix as
the loader, including AT_NULL. AT_RSEQ_FEATURE_SIZE and AT_RSEQ_ALIGN are absent.
[Registration](syscalls.md#linux-restartable-sequences) accepts the baseline 32-byte record.

| Profile | AT_PLATFORM | AT_HWCAP | Minimum stack bytes |
| --- | --- | --- | --- |
| x86_64 | x86_64 | 0x07800001 | 2048 |
| i386 | i686 | 0x07800001 | 2048 |
| aarch64 | aarch64 | 3 | 5120 |
| arm32 | v7l | 0x8b044 | 2048 |
| rv64, rv32 | riscv64, riscv32 | 0x112d | 2048 |
| loongarch64 | loongarch64 | 8 | 4096 |
| mips, mips64 | mips, mips64 | 0 | 2048 |
| ppc | ppc | 0x80800000 | 2048 |

These are conservative profile masks. For example x86 saves FXSAVE
state and makes no AVX promise. See [low user addresses](../design/LOW_USER_ADDRESSES.md)
for fixed executables outside the current window.

## Native exec image construction

The native loader checks execute permission and retains each resolved file.
`resolve_scripts` follows up to four interpreter hops. The original
command supplies comm and AT_EXECFN. The last 256-byte script probe doubles as the initial ELF prefix. The loader
extends it from its previous end through the program headers, the PT_INTERP
path and any required architecture records. The dynamic interpreter has
its own retained identity and grows its prefix within the 64 KiB admission
limit. Both files reuse prefix bytes for loadable segments. Script hops
release their references before following the next name.

Archive RAM files and Ext4Node fill private destinations in batches of up to
16 pages. Other providers can use the bounded FileBuffer fallback. Each
segment page has its leading gap, BSS and final padding cleared. File bytes
come directly from the prefix or the provider. A failed transfer discards
the image before creating a user address space. A retained identity does
not freeze concurrent file contents.

Exec keeps the page-aligned areas it admitted for both images, the stack
and any signal trampoline. It merges adjacent areas with identical access.
The frame validation pass also collects the physical address range for
Linux image diagnostics.

The ordered mapping directory checks page overlap on insertion. An ascending
page needs one comparison with the last record. Other insertions use binary
search and keep the frame tokens and retirement bytes in the same order.
