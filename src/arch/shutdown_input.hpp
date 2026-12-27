#pragma once

#include "ok/core/types.hpp"

#if defined(OK_KERNEL_FREESTANDING)                                                                                    \
    && (defined(OK_ARCH_TARGET_ARM32) || defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_RV32)               \
        || defined(OK_ARCH_TARGET_RV64) || defined(OK_ARCH_TARGET_LOONGARCH64))
extern "C" ok::Status ok_platform_shutdown_input(bool stop);
#else
inline ok::Status ok_platform_shutdown_input(bool)
{
    return {};
}
#endif
