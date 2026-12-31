#pragma once

// The kernel side of native module loading: executable ELF relocatable
// modules (see ok/core/module_abi.hpp) placed in kernel frames, relocated
// against the kernel export table and the exports of live modules, with
// dependency reference counts and object accounting that refuse an unload
// while anything still reaches the module's memory.
//
// Serialization: every call runs on one CPU at a time under the kernel lock
// (boot glue, debug test points, the kernel's own entry points). Module code
// itself may run on any CPU once a consumer holds one of its devices.

#include "ok/core/concepts.hpp"
#include "ok/core/fixed.hpp"
#include "ok/core/module_abi.hpp"
#include "ok/memory/charges.hpp"
#include "ok/memory/frames.hpp"
#include "ok/memory/kernel_mappings.hpp"
#include "ok/memory/module_memory.hpp"

#include <array>
#include <span>
#include <string_view>

namespace ok
{
namespace fs
{
class VirtualFileSystem;
} // namespace fs

inline constexpr usize max_native_modules = 16;
inline constexpr usize max_native_module_devices = 32;
inline constexpr usize max_native_module_dependencies = 8;
static_assert(max_native_modules == memory::module_memory_slots);
// Frames all live modules may hold together (16 MiB of 4 KiB pages).
inline constexpr usize native_module_page_budget = 4096;

// One {address, linkage name} record of an export table, as OK_MODULE_EXPORT
// emits it; the kernel's own table and every module's use this layout.
struct ModuleExportRecord
{
    uptr address;
    const char* name;
};

// The kernel export table (src/core/module_exports.cpp): the symbols native
// modules may import. Anything else stays private to the kernel image.
[[nodiscard]] std::span<const ModuleExportRecord> kernel_module_exports();

enum class NativeModuleState : u8
{
    empty,
    initializing,
    live,
    exiting,
    // Exit returned but left objects behind, or the module cannot be torn
    // down safely: its memory stays allocated and it can never be reloaded.
    defunct,
};

struct NativeModuleInfo
{
    FixedString<native_module_name_capacity> name{};
    FixedString<native_module_version_capacity> version{};
    NativeModuleState state{NativeModuleState::empty};
    uptr base{0};
    usize bytes{0};
    usize relocations{0};
    usize stubs{0};
    usize got{0};
    usize imports{0};
    usize exports{0};
    usize dependencies{0};
    usize requirements{0}; // Modules named by OK_MODULE_REQUIRES.
    usize users{0};
    usize devices{0};
    usize references{0};
    memory::ModuleMemoryUsage memory{};    // Kernel memory charged to the module.
    memory::KernelMappingUsage mappings{}; // Its live kernel mappings (vmap, ioremap).
};

// A consumer's counted reference to a published device. Release it exactly once.
struct ModuleDeviceRef
{
    u32 slot{0};
    u32 generation{0};
    void* object{nullptr};

    [[nodiscard]] constexpr bool valid() const
    {
        return generation != 0;
    }
};

class NativeModuleLoader final : private NonCopyable
{
public:
    // Binds the frame allocator modules are placed in, the filesystem
    // load_file reads from, and the kernel memory modules allocate at run
    // time (the slab, and the direct-map offset of frame addresses) at
    // kernel boot.
    void bind(
        memory::FrameAllocator& frames,
        fs::VirtualFileSystem* vfs = nullptr,
        memory::SlabAllocator* objects = nullptr,
        uptr direct_offset = 0
    );

    [[nodiscard]] bool bound() const
    {
        return frames_ != nullptr;
    }

    // Validates, places, relocates and initializes one module image. The
    // image bytes are only read during the call.
    Result<NativeModuleContext> load(std::span<const std::byte> image);
    // By path in the bound filesystem (the boot archive or any mount): the
    // file is staged in frames, loaded, and the staging frames are released.
    Result<NativeModuleContext> load_file(std::string_view path);
    [[nodiscard]] Result<bool> file_is_elf(std::string_view path);
    // The first four bytes as a little-endian word, zero for a shorter file.
    [[nodiscard]] Result<u32> file_magic(std::string_view path);

    // A whole file in frames that the caller releases, for native modules and driver domains.
    struct StagedFile
    {
        memory::PhysicalFrame first{};
        usize pages{};
        std::span<const std::byte> bytes{};
    };

    Result<StagedFile> stage_file(std::string_view path, memory::ChargeAccount& charges);
    Status release_staged(const StagedFile& file, memory::ChargeAccount& charges);
    // Refused while another module imports its symbols, a consumer holds one
    // of its devices or an interrupt handler lies in its memory. Otherwise
    // runs exit, .fini_array and releases its frames.
    Status unload(std::string_view name);

    // Kernel exports first, then live modules' exports.
    [[nodiscard]] Result<uptr> resolve(std::string_view symbol) const;

    Status register_shutdown(const NativeModuleContext& context, ModuleShutdown callback);
    Status shutdown_preflight(bool final);
    Status shutdown_stop();

    Status publish_device(
        const NativeModuleContext& context,
        ModuleDeviceClass device_class,
        std::string_view name,
        std::string_view interface,
        void* object
    );
    Status withdraw_device(const NativeModuleContext& context, std::string_view name);
    // `interface` must match the published interface name exactly.
    Result<ModuleDeviceRef> acquire_device(
        ModuleDeviceClass device_class,
        std::string_view name,
        std::string_view interface
    );
    Status release_device(ModuleDeviceRef& reference);

    [[nodiscard]] usize module_count() const;
    [[nodiscard]] Result<NativeModuleInfo> info(std::string_view name) const;
    [[nodiscard]] std::string_view name_of(const NativeModuleContext& context) const;
    // True when `address` lies in the memory of a module that is not empty.
    [[nodiscard]] bool owns_address(uptr address) const;

    [[nodiscard]] usize pages_in_use() const
    {
        return charges_.used();
    }

    // Kernel memory of loaded modules (ok/core/module_services.hpp).
    [[nodiscard]] memory::ModuleMemory& module_memory()
    {
        return memory_;
    }

    // Kernel virtual mappings of loaded modules (ok/memory/kernel_mappings.hpp).
    [[nodiscard]] memory::KernelMappings& kernel_mappings()
    {
        return mappings_;
    }

    // The memory slot of a loading, live or exiting module's context.
    [[nodiscard]] Result<usize> memory_slot(const NativeModuleContext& context) const;

private:
#ifndef OK_KERNEL_FREESTANDING
    friend struct HostedModuleInventory;
#endif
    struct Record
    {
        NativeModuleState state{NativeModuleState::empty};
        u32 generation{0};
        FixedString<native_module_name_capacity> name{};
        FixedString<native_module_version_capacity> version{};
        memory::PhysicalFrame first{};
        usize pages{0};
        uptr base{0};
        usize bytes{0};
        NativeModuleEntry init{nullptr};
        NativeModuleEntry exit{nullptr};
        ModuleShutdown shutdown{};
        uptr exports{0};
        usize export_count{0};
        std::array<u32, 4> fini_offsets{};
        std::array<usize, 4> fini_counts{};
        std::array<bool, 4> fini_reverse{};
        usize fini_sections{0};
        std::array<u8, max_native_module_dependencies> dependencies{};
        usize dependency_count{0};
        usize requirement_count{0};
        usize users{0};
        usize devices{0};
        usize references{0};
        NativeModuleInfo statistics{};
    };

    struct Device
    {
        u32 generation{0};
        u32 owner{0};
        ModuleDeviceClass device_class{ModuleDeviceClass::generic};
        std::string_view name{};
        std::string_view interface{};
        void* object{nullptr};
        usize references{0};
    };
    class Resolver;
    friend class Resolver;

    [[nodiscard]] Record* record(const NativeModuleContext& context);
    [[nodiscard]] const Record* record(const NativeModuleContext& context) const;
    [[nodiscard]] Record* find(std::string_view name);
    [[nodiscard]] const Record* find(std::string_view name) const;
    [[nodiscard]] Result<uptr> module_export(std::string_view symbol, usize& provider) const;
    [[nodiscard]] Result<u32> allocate_generation();
    Status place(std::span<const std::byte> image, Record& entry, usize slot);
    Status discard(Record& entry, usize slot, bool run_fini);
    void release_memory(Record& entry);
    [[nodiscard]] Status sanitize(const Record& entry, Status status) const;

    memory::FrameAllocator* frames_{nullptr};
    fs::VirtualFileSystem* vfs_{nullptr};
    memory::ChargeAccount charges_{native_module_page_budget};
    memory::ModuleMemory memory_{};
    memory::KernelMappings mappings_{};
    std::array<Record, max_native_modules> modules_{};
    std::array<Device, max_native_module_devices> devices_{};
    u32 next_generation_{1};
    bool checking_{}, sealed_{}, stopping_{};
};

// The kernel's loader instance.
[[nodiscard]] NativeModuleLoader& native_module_loader();

[[nodiscard]] std::string_view native_module_state_name(NativeModuleState state);

} // namespace ok
