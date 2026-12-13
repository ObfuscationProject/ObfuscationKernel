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
// Scope: the Arm invalidation is broadcast to the inner-shareable domain; the
// RISC-V fence.i, LoongArch ibar, MIPS synci and PowerPC icbi sequences cover
// this CPU (the uniprocessor profiles, and the rv64 boot hart; see
// docs/modules/native-module-loader.md for the rv64 remote-hart limit).
void publish_kernel_code(uptr begin, usize size) noexcept;

} // namespace ok::arch
