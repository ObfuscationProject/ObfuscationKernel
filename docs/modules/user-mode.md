# User mode

`UserSpaceManager` and the simulated `UserModeGateway` in `src/user/user.cpp`
exercise context records. A boot archive uses a separate execution path.

1. `ok_start_userland` calls `user::native::start`. Follow `install_init`
   and `load` in [loader.cpp](../../src/user/runtime/loader.cpp).
   EI_OSABI 0 selects the native static executable path. Linux requires
   EI_OSABI 3 and ABI version 1 on both MIPS profiles or 0 elsewhere.
   The main image and its PT_INTERP loader have separate admission checks.
2. The [runtime step](../../src/user/runtime/entry.cpp) picks a thread,
   checks pending work and enters with an owned kernel stack. See
   [VM](memory.md), [signals and calls](syscalls.md) and
   [the bounded return](scheduler.md#bounded-return).
3. Inspect `src/arch/<profile>/execution.cpp` and `execution.S` for the
   actual privilege transition. The profile strings describe models.
   For example, `include/ok/arch/profiles.hpp` names `sret` on RISC-V.
   Both backends install `mtvec` and return with `mret`.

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
