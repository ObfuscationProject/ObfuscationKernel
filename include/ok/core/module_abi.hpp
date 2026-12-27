#pragma once

// What a native module includes: the descriptor the kernel loader reads, the
// export macro shared with the kernel's own export table, and the calls a
// module makes into the kernel while it is loaded.
//
// A native module is one ELF relocatable object (ET_REL) built with the module
// flags of the exact SDK it targets (manifest "module_profile"). The loader
// allocates kernel memory for its SHF_ALLOC sections, resolves undefined
// symbols against the kernel export table and the exports of modules already
// loaded, applies the architecture's REL/RELA relocations, runs .init_array and
// then the descriptor's init. Building against another ABI generation is
// refused before any relocation is applied.

#include "ok/core/module.hpp"
#include "ok/core/types.hpp"

#include <string_view>

namespace ok
{

inline constexpr u32 native_module_magic = 0x4f4b4d44; // "OKMD"
inline constexpr usize native_module_name_capacity = 48;
inline constexpr usize native_module_version_capacity = 16;
inline constexpr std::string_view native_module_descriptor_section{".ok_module"};
inline constexpr std::string_view native_module_export_section{".rodata.ok_module_exports"};
// The NUL-terminated linkage names of a module's exports, one per record.
inline constexpr std::string_view native_module_export_name_section{".rodata.ok_module_export_names"};
// NUL-terminated names of the modules a module requires; not loaded (no
// SHF_ALLOC), read from the file bytes before anything is allocated.
inline constexpr std::string_view native_module_requires_section{".ok_module_requires"};

// Device classes a module can publish. The kernel and the consumer agree on the
// interface type through the interface name, never through the class alone.
enum class ModuleDeviceClass : u8
{
    generic,
    entropy,
    block,
    network,
    display,
    input,
    audio,
};

// The kernel's handle for one loaded module, passed to init and exit. Objects
// published through it are accounted to the module until withdrawn.
struct NativeModuleContext
{
    u32 slot{0};
    u32 generation{0};
};

using NativeModuleEntry = Status (*)(NativeModuleContext& context);

// Read from the file bytes before relocation (magic, ABI, size, name, version)
// and from relocated memory after it (init, exit). Field order is the ABI.
struct NativeModuleDescriptor
{
    u32 magic;
    u32 abi_version;
    u32 descriptor_size;
    u32 flags;
    char name[native_module_name_capacity];
    char version[native_module_version_capacity];
    NativeModuleEntry init;
    NativeModuleEntry exit;
};

static_assert(sizeof(NativeModuleDescriptor) == 80 + 2 * sizeof(void*));

// One owner covers all of its devices, including unpublished queues.
enum class ModuleShutdownPhase : u8
{
    capability,
    preflight,
    stop
};
using ModuleShutdown = Status (*)(ModuleShutdownPhase);
Status native_module_register_shutdown(const NativeModuleContext& context, ModuleShutdown callback);

// Kernel calls a module makes while it runs. Each is exported by the kernel.
// publish_device accounts `object` to the module; the strings must outlive the
// publication (module rodata does). withdraw_device fails while a consumer
// holds a reference.
Status native_module_publish_device(
    const NativeModuleContext& context,
    ModuleDeviceClass device_class,
    std::string_view name,
    std::string_view interface,
    void* object
);
Status native_module_withdraw_device(const NativeModuleContext& context, std::string_view name);
// Console diagnostics from module code (one line per call; a newline is added).
void native_module_log(const NativeModuleContext& context, std::string_view text);

} // namespace ok

#define OK_MODULE_STRINGIFY_DETAIL(value) #value
#define OK_MODULE_STRINGIFY(value) OK_MODULE_STRINGIFY_DETAIL(value)
// The operand modifier that prints a bare symbol name on each profile.
#if defined(__riscv) || defined(__loongarch__) || defined(__mips__)
#define OK_MODULE_ASM_SYMBOL "%0"
#else
#define OK_MODULE_ASM_SYMBOL "%c0"
#endif

// One export record {address, name} in .rodata.ok_module_exports, with the
// symbol's linkage (mangled) name as the string, so that an importer's
// undefined reference matches it exactly. Use only inside an
// OK_MODULE_EXPORTS() body; the records follow statement order.
#define OK_MODULE_EXPORT(symbol) OK_MODULE_EXPORT_ADDRESS(&(symbol))
// The same for an address expression, e.g. a static_cast selecting one overload.
#define OK_MODULE_EXPORT_ADDRESS(address)                                                                              \
    asm volatile(                                                                                                      \
        ".pushsection .rodata.ok_module_exports,\"a\"\n\t"                                                             \
        ".balign " OK_MODULE_STRINGIFY(__SIZEOF_POINTER__) "\n\t"                                                      \
                                                           ".dc.a " OK_MODULE_ASM_SYMBOL "\n\t"                        \
                                                           ".dc.a .Lok_module_export_name%=\n\t"                       \
                                                           ".popsection\n\t"                                           \
                                                           ".pushsection .rodata.ok_module_export_names,\"a\"\n"       \
                                                           ".Lok_module_export_name%=:\n\t"                            \
                                                           ".asciz \"" OK_MODULE_ASM_SYMBOL "\"\n\t"                   \
                                                           ".popsection" ::"i"(address)                                \
    )

// For symbols C++ cannot name (vtables of ABI classes): the exact linkage name.
#define OK_MODULE_EXPORT_NAMED(linkage_name)                                                                           \
    asm volatile(".pushsection .rodata.ok_module_exports,\"a\"\n\t"                                                    \
                 ".balign " OK_MODULE_STRINGIFY(                                                                       \
                     __SIZEOF_POINTER__                                                                                \
                 ) "\n\t"                                                                                              \
                   ".dc.a " linkage_name "\n\t"                                                                        \
                   ".dc.a .Lok_module_export_name%=\n\t"                                                               \
                   ".popsection\n\t"                                                                                   \
                   ".pushsection .rodata.ok_module_export_names,\"a\"\n"                                               \
                   ".Lok_module_export_name%=:\n\t"                                                                    \
                   ".asciz \"" linkage_name "\"\n\t"                                                                   \
                   ".popsection" ::)

// The function whose body lists a module's exports. It is never called.
#define OK_MODULE_EXPORTS() [[gnu::used]] static void ok_module_export_list()

// Declares that this module requires the module named `module_name` (a
// string literal) to be live and may import its exports. Use once per
// required module, at namespace scope.
#define OK_MODULE_REQUIRES(module_name)                                                                                \
    asm(".pushsection .ok_module_requires,\"\",%progbits\n\t"                                                          \
        ".asciz \"" module_name "\"\n\t"                                                                               \
        ".popsection")

// The module descriptor. `init` and `exit` are `ok::Status (ok::NativeModuleContext &)`
// functions; exit may be nullptr for a module that can never be unloaded.
#define OK_NATIVE_MODULE(module_name, module_version, init_function, exit_function)                                    \
    extern "C"                                                                                                         \
    {                                                                                                                  \
        [[gnu::used, gnu::section(".ok_module")]] ok::NativeModuleDescriptor ok_native_module_descriptor = {           \
            ok::native_module_magic,                                                                                   \
            ok::kernel_module_abi_version,                                                                             \
            sizeof(ok::NativeModuleDescriptor),                                                                        \
            0,                                                                                                         \
            module_name,                                                                                               \
            module_version,                                                                                            \
            init_function,                                                                                             \
            exit_function,                                                                                             \
        };                                                                                                             \
    }                                                                                                                  \
    static_assert(true)
