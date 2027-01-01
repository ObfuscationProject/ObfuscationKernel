#pragma once

#include "ok/core/types.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/smp.hpp"

#include <array>
#include <atomic>

namespace ok::arch
{

// Makes instructions the CPU just stored as data in kernel memory visible to
// instruction fetch before that range first executes: data-cache clean to the
// point of unification and instruction-cache invalidation where the profile
// needs them (Arm, RISC-V, LoongArch, MIPS, PowerPC), nothing on x86. Selected
// per profile at build time (src/arch/code_publication.cpp).
//
// Other CPUs. The Arm invalidation is broadcast to the inner-shareable domain
// and x86 keeps fetch coherent with stores, but a CPU that runs the new code
// still needs a context-synchronizing event (AArch64 isb), a serializing
// instruction (x86 cross-modifying code) or a local fence.i (RISC-V) after
// the stores. On the profiles that start secondary CPUs publication advances
// a code generation and sends every other online CPU an IPI (ipi_kick,
// no wait). Each CPU synchronizes in
// synchronize_published_code() before it can next reach module code (see
// there). The UP path needs no remote synchronization.
void publish_kernel_code(uptr begin, usize size) noexcept;

// The CPUs among the online ones that have not synchronized with the latest
// generation yet; 0 on the uniprocessor profiles and in hosted builds.
#if defined(OK_KERNEL_FREESTANDING)                                                                                    \
    && (defined(OK_ARCH_SMP_START) || defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_AARCH64)                \
        || defined(OK_ARCH_TARGET_RV64))
#define OK_CODE_PUBLICATION_SMP 1
[[nodiscard]] u32 published_code_pending() noexcept;
#else
[[nodiscard]] inline u32 published_code_pending() noexcept
{
    return 0;
}
#endif

namespace detail
{
// The published code generation and the last one each CPU synchronized with.
inline constinit std::atomic<uptr> code_generation{0};
inline constinit std::array<std::atomic<uptr>, ::ok::smp::max_cpus> synchronized_generation{};
} // namespace detail

// Synchronizes this CPU's instruction fetch with code published since it last
// did (fence.i, isb, or cpuid as the serializing instruction), one acquire
// load otherwise. Module code runs only under the big kernel lock or from a
// pointer handed out under it, so every path that can enter module code calls
// this first: taking the kernel lock (bkl_lock, bkl_try_lock), the return from
// user mode on every CPU (the start of every syscall, locked or free, and of
// every user-mode interrupt), every IPI (smp::receive_ipi), every interrupt
// handler call (IrqRouter::drain) and device acquisition
// (NativeModuleLoader::acquire_device). A pointer into module code that one
// CPU passes to another through shared memory outside those paths needs the
// receiver to call this before the call. A no-op on the uniprocessor
// profiles and in hosted builds.
inline void synchronize_published_code_on([[maybe_unused]] ::ok::smp::CpuId cpu) noexcept
{
#if defined(OK_CODE_PUBLICATION_SMP)
    if (cpu >= ::ok::smp::max_cpus)
    {
        return;
    }
    const auto published = detail::code_generation.load(std::memory_order_acquire);
    if (detail::synchronized_generation[cpu].load(std::memory_order_relaxed) == published)
    {
        return;
    }
#if defined(OK_ARCH_TARGET_RV64) || defined(OK_ARCH_TARGET_RV32)
    asm volatile("fence.i" ::: "memory");
#elif defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_ARM32)
    asm volatile("isb" ::: "memory");
#else
    u32 eax = 0, ebx, ecx = 0, edx;
    asm volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx)::"memory");
#endif
    detail::synchronized_generation[cpu].store(published, std::memory_order_release);
#endif
}

inline void synchronize_published_code() noexcept
{
#if defined(OK_CODE_PUBLICATION_SMP)
    synchronize_published_code_on(::ok::smp::current_cpu());
#endif
}

} // namespace ok::arch
