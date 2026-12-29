// The kernel export table: every symbol a native module may import, by its
// linkage name. A module that references anything else fails to load with the
// missing name reported. Additions widen the module ABI and move with an ABI
// bump (docs/modules/native-module-loader.md lists the classes).
//
// The records are emitted by OK_MODULE_EXPORT inside one never-called
// function, so they stay in statement order between the two labels; the
// references they make pull each exported definition into the image.

#include "ok/arch/clock.hpp"
#include "ok/arch/native.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/core/module_services.hpp"
#include "ok/display/device.hpp"
#include "ok/driver/pci.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/lock.hpp"

extern "C"
{
    void* memcpy(void*, const void*, ok::usize);
    void* memmove(void*, const void*, ok::usize);
    void* memset(void*, int, ok::usize);
    int memcmp(const void*, const void*, ok::usize);
    void* memchr(const void*, int, ok::usize);
    ok::usize strlen(const char*);
    int atexit(void (*)());
    void __cxa_pure_virtual();
    void ok_platform_console_write_char(char);
    extern const ok::ModuleExportRecord ok_kernel_module_exports_begin[];
    extern const ok::ModuleExportRecord ok_kernel_module_exports_end[];

// Compiler support routines GCC emits calls to on the 32-bit profiles (wide
// division, shifts and Arm EABI helpers). The kernel links libgcc; these
// references keep the ones modules need in the image. Never called from C++.
#if defined(__i386__) || defined(__mips__) && !defined(__mips64) || defined(__powerpc__)                               \
    || defined(__riscv) && __riscv_xlen == 32 || defined(__arm__)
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

void operator delete(void*) noexcept;
void operator delete(void*, ok::usize) noexcept;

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
    OK_MODULE_EXPORT(native_module_register_shutdown);
    OK_MODULE_EXPORT(native_module_publish_device);
    OK_MODULE_EXPORT(native_module_withdraw_device);
    OK_MODULE_EXPORT(native_module_log);

    // Kernel memory for modules (GPU plan K1, ok/core/module_services.hpp):
    // the heap (row 1), page runs (row 2), kernel virtual mappings (row 3)
    // and identity-domain DMA (row 6).
    OK_MODULE_EXPORT(native_module_allocate);
    OK_MODULE_EXPORT(native_module_free);
    OK_MODULE_EXPORT(native_module_allocate_pages);
    OK_MODULE_EXPORT(native_module_get_pages);
    OK_MODULE_EXPORT(native_module_put_pages);
    OK_MODULE_EXPORT(native_module_page_references);
    OK_MODULE_EXPORT(native_module_page_of);
    OK_MODULE_EXPORT(native_module_page_head);
    OK_MODULE_EXPORT(native_module_physical_address);
    // Kernel virtual mappings (row 3).
    OK_MODULE_EXPORT(native_module_vmap);
    OK_MODULE_EXPORT(native_module_vunmap);
    OK_MODULE_EXPORT(native_module_ioremap);
    OK_MODULE_EXPORT(native_module_iounmap);
    OK_MODULE_EXPORT(native_module_mapping_grant);
    OK_MODULE_EXPORT(native_module_kernel_translation);
    OK_MODULE_EXPORT(native_module_dma_map);
    OK_MODULE_EXPORT(native_module_dma_unmap);
    OK_MODULE_EXPORT(native_module_dma_sync_for_device);
    OK_MODULE_EXPORT(native_module_dma_sync_for_cpu);
    OK_MODULE_EXPORT(native_module_dma_allocate_coherent);
    OK_MODULE_EXPORT(native_module_dma_free_coherent);
    OK_MODULE_EXPORT(native_module_dma_coherent);
    // Blocking contexts (rows 8 to 11): kernel tasks, work queues, timers
    // and sleeps, wait queues, completions, mutexes, RCU.
    OK_MODULE_EXPORT(native_module_task_create);
    OK_MODULE_EXPORT(native_module_task_wake);
    OK_MODULE_EXPORT(native_module_task_stop);
    OK_MODULE_EXPORT(native_module_task_should_stop);
    OK_MODULE_EXPORT(native_module_task_current);
    OK_MODULE_EXPORT(native_module_task_yield);
    OK_MODULE_EXPORT(native_module_may_wait);
    OK_MODULE_EXPORT(native_module_workqueue_create);
    OK_MODULE_EXPORT(native_module_workqueue_destroy);
    OK_MODULE_EXPORT(native_module_queue_work);
    OK_MODULE_EXPORT(native_module_queue_delayed_work);
    OK_MODULE_EXPORT(native_module_mod_delayed_work);
    OK_MODULE_EXPORT(native_module_flush_workqueue);
    OK_MODULE_EXPORT(native_module_flush_work);
    OK_MODULE_EXPORT(native_module_cancel_work_sync);
    OK_MODULE_EXPORT(native_module_cancel_delayed_work);
    OK_MODULE_EXPORT(native_module_cancel_delayed_work_sync);
    OK_MODULE_EXPORT(native_module_timer_arm);
    OK_MODULE_EXPORT(native_module_timer_cancel);
    OK_MODULE_EXPORT(native_module_timer_cancel_sync);
    OK_MODULE_EXPORT(native_module_msleep);
    OK_MODULE_EXPORT(native_module_usleep_range);
    OK_MODULE_EXPORT(native_module_wait_event);
    OK_MODULE_EXPORT(native_module_wake_up);
    OK_MODULE_EXPORT(native_module_complete);
    OK_MODULE_EXPORT(native_module_complete_all);
    OK_MODULE_EXPORT(native_module_wait_for_completion);
    OK_MODULE_EXPORT(native_module_try_wait_for_completion);
    OK_MODULE_EXPORT(native_module_mutex_lock);
    OK_MODULE_EXPORT(native_module_mutex_trylock);
    OK_MODULE_EXPORT(native_module_mutex_unlock);
    OK_MODULE_EXPORT(smp::rcu_check);
    OK_MODULE_EXPORT(smp::rcu_checkpoint);
    OK_MODULE_EXPORT(smp::rcu_guard_enter);
    OK_MODULE_EXPORT(smp::rcu_guard_valid);
    OK_MODULE_EXPORT(smp::rcu_guard_leave);
    OK_MODULE_EXPORT(native_module_rcu_read_lock);
    OK_MODULE_EXPORT(native_module_rcu_read_unlock);
    OK_MODULE_EXPORT(native_module_synchronize_rcu);
    OK_MODULE_EXPORT(native_module_call_rcu);
    OK_MODULE_EXPORT(native_module_rcu_barrier);
    // Module files (GPU plan K2, ok/core/module_files.hpp): character
    // devices (row 12), user copies (row 13), anonymous files (row 14) and
    // the sysfs description of a module device (row 16).
    OK_MODULE_EXPORT(native_module_register_chrdev);
    OK_MODULE_EXPORT(native_module_unregister_chrdev);
    OK_MODULE_EXPORT(native_module_chrdev_major);
    OK_MODULE_EXPORT(native_module_chrdev_add_node);
    OK_MODULE_EXPORT(native_module_chrdev_remove_node);
    OK_MODULE_EXPORT(native_module_file_wake);
    OK_MODULE_EXPORT(native_module_copy_from_user);
    OK_MODULE_EXPORT(native_module_copy_to_user);
    OK_MODULE_EXPORT(native_module_get_user);
    OK_MODULE_EXPORT(native_module_put_user);
    OK_MODULE_EXPORT(native_module_user_range);
    OK_MODULE_EXPORT(native_module_anon_file_create);
    OK_MODULE_EXPORT(native_module_file_install);
    OK_MODULE_EXPORT(native_module_file_get);
    OK_MODULE_EXPORT(native_module_file_reference);
    OK_MODULE_EXPORT(native_module_file_put);
    OK_MODULE_EXPORT(native_module_sysfs_device);
    OK_MODULE_EXPORT(native_module_unmap_mapping_range);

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
    OK_MODULE_EXPORT_ADDRESS(static_cast<void (*)(void*) noexcept>(&::operator delete));
    OK_MODULE_EXPORT_ADDRESS(static_cast<void (*)(void*, usize) noexcept>(&::operator delete));
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv117__class_type_infoE");
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv120__si_class_type_infoE");
    OK_MODULE_EXPORT_NAMED("_ZTVN10__cxxabiv121__vmi_class_type_infoE");
#if defined(__i386__) || defined(__mips__) && !defined(__mips64) || defined(__powerpc__)                               \
    || defined(__riscv) && __riscv_xlen == 32 || defined(__arm__)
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
    OK_MODULE_EXPORT(interrupt::bind_device_irq);
    OK_MODULE_EXPORT(interrupt::unbind_device_irq);
    OK_MODULE_EXPORT(interrupt::drain_platform_irqs);
    OK_MODULE_EXPORT(interrupt::wait_for_interrupt);
    OK_MODULE_EXPORT(interrupt::wait_for_line);
    OK_MODULE_EXPORT(interrupt::wait_for_event);
    OK_MODULE_EXPORT(interrupt::signal_event);
    OK_MODULE_EXPORT(interrupt::poll_device_irq);
    OK_MODULE_EXPORT(interrupt::count_device_wait);
    OK_MODULE_EXPORT(interrupt::pci_intx_line);
    OK_MODULE_EXPORT(interrupt::virtio_mmio_line);
    OK_MODULE_EXPORT(interrupt::post_event);
    OK_MODULE_EXPORT(interrupt::bind_input_irq);
    OK_MODULE_EXPORT(interrupt::unbind_input_irq);
#if defined(__x86_64__) || defined(__i386__)
    OK_MODULE_EXPORT(interrupt::bind_ps2_irqs);
    OK_MODULE_EXPORT(interrupt::unbind_ps2_irqs);
    OK_MODULE_EXPORT(interrupt::isa_irq_line);
#endif
    OK_MODULE_EXPORT(interrupt::drive_events);

    // PCI drivers: the one serialized way to the configuration registers.
    OK_MODULE_EXPORT(arch::pci_config_read);
    OK_MODULE_EXPORT(arch::pci_config_write);
    OK_MODULE_EXPORT(arch::pci_config_update);
    OK_MODULE_EXPORT(native_module_pci_device);
    OK_MODULE_EXPORT(native_module_pci_capability);
    OK_MODULE_EXPORT(native_module_pci_intx);
    OK_MODULE_EXPORT(native_module_pci_claim);
    OK_MODULE_EXPORT(native_module_pci_release);
    OK_MODULE_EXPORT(native_module_pci_bar);
    OK_MODULE_EXPORT(native_module_pci_map);
    OK_MODULE_EXPORT(native_module_pci_unmap);
    OK_MODULE_EXPORT(native_module_pci_allocate_coherent);
    OK_MODULE_EXPORT(native_module_pci_free_coherent);
    OK_MODULE_EXPORT(native_module_pci_master);
    OK_MODULE_EXPORT(native_module_pci_reset);
    OK_MODULE_EXPORT(native_module_pci_irq);
    OK_MODULE_EXPORT(native_module_pci_mask);
    OK_MODULE_EXPORT(native_module_pci_route);
    OK_MODULE_EXPORT(native_module_pci_free_irq);

    // Kernel state that header-inline code shares with modules
    // (ok/core/kernel_state.hpp): a module build declares it extern and
    // imports these definitions.
    OK_MODULE_EXPORT(smp::lock_violation_handler);
    OK_MODULE_EXPORT(smp::cpu_modes);
    OK_MODULE_EXPORT(smp::spin_service);
    OK_MODULE_EXPORT(fs::name_gate);
    OK_MODULE_EXPORT(path_pages);
    OK_MODULE_EXPORT(fs::provider_reads);
    OK_MODULE_EXPORT(smp::lock_stat_cpus);
    OK_MODULE_EXPORT(smp::check_cpus);
#if defined(OK_LOCK_DEBUG)
    OK_MODULE_EXPORT(smp::lock_debug_cpus);
#endif

    // Display and input drivers: borrowing the rescue console's keyboard controller.
    OK_MODULE_EXPORT(display::lend_rescue_input);
    OK_MODULE_EXPORT(display::settle_rescue_console);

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
