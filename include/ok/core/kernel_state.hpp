#pragma once

// Kernel state that header-inline kernel code shares with native modules
// (the lock order records, check counters, CPU modes, the spin service). The
// kernel image defines each such variable inline. A native module build
// (OK_NATIVE_MODULE_BUILD, from the SDK manifest's module_cxxflags) declares
// it extern instead and imports the kernel's definition through the module
// export table (src/core/module_exports.cpp), so module code reads and
// writes the kernel's state and never a private copy, and reaches it through
// whatever addressing the profile uses for external data (the LoongArch GOT,
// for one, where the kernel image is out of PC-relative reach). The OS
// packaging step refuses a module that still defines an ok:: vague-linkage
// object.
//
//     OK_KERNEL_STATE SpinService spin_service OK_KERNEL_STATE_INIT({});
#if defined(OK_NATIVE_MODULE_BUILD)
#define OK_KERNEL_STATE extern
#define OK_KERNEL_STATE_INIT(...)
#else
#define OK_KERNEL_STATE inline constinit
#define OK_KERNEL_STATE_INIT(...) __VA_ARGS__
#endif
