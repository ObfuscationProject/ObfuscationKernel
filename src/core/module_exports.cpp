// The kernel export table: every symbol a native module may import, by its
// linkage name. A module that references anything else fails to load with the
// missing name reported. Additions widen the module ABI and move with an ABI
// bump (docs/modules/native-module-loader.md lists the classes).
//
// The records are emitted by OK_MODULE_EXPORT inside one never-called
// function, so they stay in statement order between the two labels; the
// references they make pull each exported definition into the image.

#include "ok/core/module_loader.hpp"

#include "ok/arch/clock.hpp"
#include "ok/arch/native.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/lock.hpp"

extern "C"
{
void *memcpy(void *, const void *, ok::usize);
void *memmove(void *, const void *, ok::usize);
void *memset(void *, int, ok::usize);
int memcmp(const void *, const void *, ok::usize);
void *memchr(const void *, int, ok::usize);
ok::usize strlen(const char *);
int atexit(void (*)());
void __cxa_pure_virtual();
void ok_platform_console_write_char(char);
extern const ok::ModuleExportRecord ok_kernel_module_exports_begin[];
extern const ok::ModuleExportRecord ok_kernel_module_exports_end[];

// Compiler support routines GCC emits calls to on the 32-bit profiles (wide
// division, shifts and Arm EABI helpers). The kernel links libgcc; these
// references keep the ones modules need in the image. Never called from C++.
#if defined(__i386__) || defined(__mips__) && !defined(__mips64) || defined(__powerpc__) || \
    defined(__riscv) && __riscv_xlen == 32 || defined(__arm__)
void __udivdi3();
void __divdi3();
void __umoddi3();
void __moddi3();
#endif
#if defined(__powerpc__) || defined(__mips__) && !defined(__mips64)
void __ashldi3();
void __ashrdi3();
void __lshrdi3();
#endif
#if defined(__arm__)
void __aeabi_uidiv();
void __aeabi_idiv();
void __aeabi_uidivmod();
void __aeabi_idivmod();
void __aeabi_uldivmod();
void __aeabi_ldivmod();
void __aeabi_llsl();
void __aeabi_llsr();
void __aeabi_lasr();
void __aeabi_lmul();
#endif
}

void operator delete(void *) noexcept;
void operator delete(void *, ok::usize) noexcept;

namespace ok
{
#if defined(OK_ENABLE_TEST_POINTS)
namespace test
{
// The in-guest module loader check's kernel callback (debug builds only).
u32 module_fixture_kernel_mix(u32 value);
} // namespace test
#endif

#if defined(OK_KERNEL_FREESTANDING)
namespace
{
[[gnu::used]] void kernel_module_export_table()
{
    asm volatile(".pushsection .rodata.ok_module_exports,\"a\"\n\t"
                 ".balign " OK_MODULE_STRINGIFY(__SIZEOF_POINTER__) "\n\t"
                 ".globl ok_kernel_module_exports_begin\n"
                 "ok_kernel_module_exports_begin:\n\t"
                 ".popsection");

    // Module lifecycle and device publication.
    OK_MODULE_EXPORT(native_module_publish_device);
    OK_MODULE_EXPORT(native_module_withdraw_device);
    OK_MODULE_EXPORT(native_module_log);

    // Freestanding C and C++ runtime support.
    OK_MODULE_EXPORT(memcpy);
    OK_MODULE_EXPORT(memmove);
    OK_MODULE_EXPORT(memset);
    OK_MODULE_EXPORT(memcmp);
    OK_MODULE_EXPORT(memchr);
    OK_MODULE_EXPORT(strlen);
    OK_MODULE_EXPORT(atexit);
    OK_MODULE_EXPORT(__cxa_pure_virtual);
    OK_MODULE_EXPORT(ok_platform_console_write_char);
    OK_MODULE_EXPORT_ADDRESS(static_cast<void (*)(void *) noexcept>(&::operator delete));
    OK_MODULE_EXPORT_ADDRESS(static_cast<void (*)(void *, usize) noexcept>(&::operator delete));
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv117__class_type_infoE");
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv120__si_class_type_infoE");
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv121__vmi_class_type_infoE");
#if defined(__i386__) || defined(__mips__) && !defined(__mips64) || defined(__powerpc__) || \
    defined(__riscv) && __riscv_xlen == 32 || defined(__arm__)
    OK_MODULE_EXPORT(__udivdi3);
    OK_MODULE_EXPORT(__divdi3);
    OK_MODULE_EXPORT(__umoddi3);
    OK_MODULE_EXPORT(__moddi3);
#endif
#if defined(__powerpc__) || defined(__mips__) && !defined(__mips64)
    OK_MODULE_EXPORT(__ashldi3);
    OK_MODULE_EXPORT(__ashrdi3);
    OK_MODULE_EXPORT(__lshrdi3);
#endif
#if defined(__arm__)
    OK_MODULE_EXPORT(__aeabi_uidiv);
    OK_MODULE_EXPORT(__aeabi_idiv);
    OK_MODULE_EXPORT(__aeabi_uidivmod);
    OK_MODULE_EXPORT(__aeabi_idivmod);
    OK_MODULE_EXPORT(__aeabi_uldivmod);
    OK_MODULE_EXPORT(__aeabi_ldivmod);
    OK_MODULE_EXPORT(__aeabi_llsl);
    OK_MODULE_EXPORT(__aeabi_llsr);
    OK_MODULE_EXPORT(__aeabi_lasr);
    OK_MODULE_EXPORT(__aeabi_lmul);
#endif

    // Device drivers: clock, CPU identity and the platform interrupt service.
    OK_MODULE_EXPORT(arch::initialize_clock);
    OK_MODULE_EXPORT(arch::monotonic_nanoseconds);
#if !defined(__aarch64__)
    // AArch64 reads the CPU index inline (TPIDR_EL1).
    OK_MODULE_EXPORT(arch::detail::NativeInstructions<arch::configured_architecture()>::cpu_index);
#endif
    OK_MODULE_EXPORT(interrupt::platform_irqs_started);
    OK_MODULE_EXPORT(interrupt::bind_platform_irq);
    OK_MODULE_EXPORT(interrupt::unbind_platform_irq);
    OK_MODULE_EXPORT(interrupt::drain_platform_irqs);
    OK_MODULE_EXPORT(interrupt::wait_for_interrupt);
    OK_MODULE_EXPORT(interrupt::wait_for_line);
    OK_MODULE_EXPORT(interrupt::count_device_wait);
    OK_MODULE_EXPORT(interrupt::pci_intx_line);
    OK_MODULE_EXPORT(interrupt::virtio_mmio_line);
    OK_MODULE_EXPORT(interrupt::post_event);
    OK_MODULE_EXPORT(interrupt::drive_events);

    // Kernel state that header-inline code reads and writes (inline variables,
    // emitted weak or unique in every object that uses them): a module's own
    // copy binds to these (module_elf::PreemptingResolver), so the lock order
    // records, check counters and the spin service are the kernel's. The OS
    // packaging refuses a module that defines one the kernel does not export.
    OK_MODULE_EXPORT(smp::lock_violation_handler);
    OK_MODULE_EXPORT(smp::cpu_modes);
    OK_MODULE_EXPORT(smp::spin_service);
    OK_MODULE_EXPORT(smp::lock_stat_cpus);
    OK_MODULE_EXPORT(smp::check_cpus);
    OK_MODULE_EXPORT(smp::lock_debug_cpus);

#if defined(OK_ENABLE_TEST_POINTS)
    OK_MODULE_EXPORT(test::module_fixture_kernel_mix);
#endif

    asm volatile(".pushsection .rodata.ok_module_exports,\"a\"\n\t"
                 ".globl ok_kernel_module_exports_end\n"
                 "ok_kernel_module_exports_end:\n\t"
                 ".popsection");
}
} // namespace

std::span<const ModuleExportRecord> kernel_module_exports()
{
    // The table function is referenced so its unit (and the records) link.
    asm volatile("" ::"r"(&kernel_module_export_table));
    return {ok_kernel_module_exports_begin, ok_kernel_module_exports_end};
}
#else
// Hosted model builds (position-independent host executables) cannot emit
// absolute symbol records and never load modules: no kernel exports.
std::span<const ModuleExportRecord> kernel_module_exports()
{
    return {};
}
#endif

} // namespace ok
