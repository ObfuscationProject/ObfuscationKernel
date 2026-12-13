#pragma once

#include "ok/core/types.hpp"

namespace ok::arch
{

// Makes instructions the CPU just stored as data in kernel memory visible to
// instruction fetch before that range first executes: data-cache clean to the
// point of unification and instruction-cache invalidation where the profile
// needs them (Arm, RISC-V, LoongArch, MIPS, PowerPC), nothing on x86. Selected
// per profile at build time (src/arch/code_publication.cpp).
//
// Scope: the Arm invalidation is broadcast to the inner-shareable domain and
// x86 is coherent. The LoongArch ibar, MIPS synci and PowerPC icbi sequences
// cover this CPU on those uniprocessor profiles. RISC-V fence.i is local to
// one hart, so on rv64 SMP publication also advances a code generation and
// sends every other online hart an IPI; each hart executes fence.i in
// synchronize_published_code() before it can next reach new code.
void publish_kernel_code(uptr begin, usize size) noexcept;

// On rv64 SMP: fence.i on this hart if code was published since it last
// synchronized. Called where a hart may next enter module code: after taking
// the kernel lock, on return from user mode (syscalls, kernel sections) and on
// an IPI. A no-op on every other profile and in hosted builds.
// published_code_pending() is the mask of other online harts that have not
// fenced the latest generation yet (always 0 where publication is coherent).
#if defined(OK_KERNEL_FREESTANDING) && defined(OK_ARCH_TARGET_RV64)
void synchronize_published_code() noexcept;
[[nodiscard]] u32 published_code_pending() noexcept;
#else
inline void synchronize_published_code() noexcept
{
}
[[nodiscard]] inline u32 published_code_pending() noexcept
{
    return 0;
}
#endif

} // namespace ok::arch
