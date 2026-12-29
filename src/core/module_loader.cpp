#include "ok/core/module_loader.hpp"

#include "../driver/pci_internal.hpp"
#include "module_elf.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/code_publication.hpp"
#include "ok/fs/module_file_table.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/kernel_work.hpp"

extern "C" void ok_platform_console_write_char(char) __attribute__((weak));

namespace ok
{
namespace
{

// Hosted model builds of the kernel sources (scripts/test_*.py link src/core)
// never execute module code: they have no platform interrupt router and no
// instruction fetch to publish to.
[[nodiscard]] usize interrupt_handlers_within(
    [[maybe_unused]] uptr begin,
    [[maybe_unused]] usize size,
    [[maybe_unused]] u32 exiting = 0
)
{
#if defined(OK_KERNEL_FREESTANDING)
    return interrupt::platform_irq_handlers_within(begin, size, exiting);
#else
    return 0;
#endif
}

void publish_code([[maybe_unused]] uptr begin, [[maybe_unused]] usize size)
{
#if defined(OK_KERNEL_FREESTANDING)
    arch::publish_kernel_code(begin, size);
#endif
}

// The kernel loads modules of its own profile. Hosted model builds compile
// every profile's kernel sources for a 64-bit host and never load a module;
// they instantiate the host's profile instead.
#if defined(OK_KERNEL_FREESTANDING)
constexpr auto profile = arch::configured_architecture();
#else
constexpr auto profile = sizeof(uptr) == 8 ? arch::Architecture::x86_64 : arch::Architecture::i386;
#endif
using Object = module_elf::Object<profile>;
using Relocator = module_elf::Relocator<profile>;
static_assert(
    module_elf::Profile<profile>::elf64 == (sizeof(uptr) == 8),
    "the kernel's own profile must match its pointer width"
);

// Load scratch: the parsed object, the layout and the relocator's tables
// stay out of kernel stacks. Loads are serialized (kernel lock).
Object scratch_object;
module_elf::Layout scratch_layout;
Relocator scratch_relocator;

[[nodiscard]] std::string_view bounded_string(const char* text, usize capacity)
{
    usize length = 0;
    while (length < capacity && text[length] != '\0')
    {
        ++length;
    }
    return length == capacity ? std::string_view{} : std::string_view{text, length};
}

void console(std::string_view text)
{
    if (ok_platform_console_write_char == nullptr)
    {
        return;
    }
    for (const char c : text)
    {
        ok_platform_console_write_char(c);
    }
}

Status invoke_shutdown(std::string_view name, ModuleShutdown callback, ModuleShutdownPhase phase)
{
    // Native code cannot be safely cancelled if it never returns.
    console("OK_MODULE_SHUTDOWN phase=");
    console(
        phase == ModuleShutdownPhase::capability  ? "capability"
        : phase == ModuleShutdownPhase::preflight ? "preflight"
                                                  : "stop"
    );
    console(" module=");
    console(name);
    console("\n");
    return callback(phase);
}

// Constructor and destructor tables: .init_array/.fini_array, or the legacy
// .ctors/.dtors some bare-metal toolchains emit. Arrays run forward
// (.fini_array backward); .ctors runs backward and .dtors forward, as crtstuff
// would.
enum class TableKind : u8
{
    none,
    constructors,
    destructors,
};

[[nodiscard]] bool named(std::string_view name, std::string_view base)
{
    return name == base
           || (name.size() > base.size() && name.substr(0, base.size()) == base && name[base.size()] == '.');
}

struct Table
{
    TableKind kind{TableKind::none};
    bool reverse{false};
};

[[nodiscard]] Table table_of(const Object& object, usize index)
{
    const auto header = object.section(index);
    const auto name = object.section_name(index);
    if (header.type == module_elf::sht_init_array)
    {
        return {TableKind::constructors, false};
    }
    if (header.type == module_elf::sht_fini_array)
    {
        return {TableKind::destructors, true};
    }
    if (named(name, ".ctors"))
    {
        return {TableKind::constructors, true};
    }
    if (named(name, ".dtors"))
    {
        return {TableKind::destructors, false};
    }
    return {};
}

void run_table(uptr address, usize count, bool reverse)
{
    const auto* functions = reinterpret_cast<void (*const*)()>(address);
    for (usize i = 0; i < count; ++i)
    {
        const auto function = functions[reverse ? count - 1 - i : i];
        if (function != nullptr && reinterpret_cast<uptr>(function) != ~uptr{0})
        {
            function();
        }
    }
}

struct DescriptorFields
{
    std::string_view name{};
    std::string_view version{};
    usize section{0};
};

// Fields read from the file bytes before relocation: magic, ABI, size, name
// and version carry no relocations. The ABI check therefore precedes any
// allocation or relocation.
Result<DescriptorFields> read_descriptor(const Object& object)
{
    auto section = object.find_section(native_module_descriptor_section);
    if (!section)
    {
        return Status::exec_format("native module has no .ok_module descriptor");
    }
    const auto header = object.section(section.value());
    if (header.type == module_elf::sht_nobits || header.size < sizeof(NativeModuleDescriptor)
        || (header.flags & module_elf::shf_alloc) == 0)
    {
        return Status::exec_format("native module descriptor section is invalid");
    }
    const auto* bytes = object.file().data() + header.offset;
    constexpr bool little = module_elf::Profile<profile>::little;
    if (module_elf::load(bytes, 4, little) != native_module_magic)
    {
        return Status::exec_format("native module descriptor magic is invalid");
    }
    if (module_elf::load(bytes + 4, 4, little) != kernel_module_abi_version)
    {
        return Status::unsupported("native module ABI version differs from the kernel");
    }
    if (module_elf::load(bytes + 8, 4, little) != sizeof(NativeModuleDescriptor))
    {
        return Status::exec_format("native module descriptor size differs from the kernel");
    }
    if (module_elf::load(bytes + 12, 4, little) != 0)
    {
        return Status::unsupported("native module descriptor flags are not supported");
    }
    DescriptorFields fields{};
    fields.name = bounded_string(reinterpret_cast<const char*>(bytes + 16), native_module_name_capacity);
    fields.version = bounded_string(
        reinterpret_cast<const char*>(bytes + 16 + native_module_name_capacity),
        native_module_version_capacity
    );
    if (fields.name.empty())
    {
        return Status::exec_format("native module name is empty or unterminated");
    }
    fields.section = section.value();
    return fields;
}

struct Requirements
{
    std::array<std::string_view, max_native_module_dependencies> names{};
    usize count{0};
};

// The module names in .ok_module_requires (OK_MODULE_REQUIRES), read from the
// file bytes: a non-loaded section of NUL-terminated, distinct, non-empty
// names that fit the descriptor's name field.
Result<Requirements> read_requirements(const Object& object, std::string_view self)
{
    Requirements requirements{};
    auto section = object.find_section(native_module_requires_section);
    if (!section)
    {
        return requirements;
    }
    const auto header = object.section(section.value());
    if (header.type != module_elf::sht_progbits || (header.flags & module_elf::shf_alloc) != 0 || header.size == 0)
    {
        return Status::exec_format("native module requirement section is invalid");
    }
    const auto* bytes = reinterpret_cast<const char*>(object.file().data() + header.offset);
    if (bytes[header.size - 1] != '\0')
    {
        return Status::exec_format("native module requirement list is unterminated");
    }
    for (usize at = 0; at < header.size;)
    {
        const auto name = bounded_string(bytes + at, static_cast<usize>(header.size - at));
        if (name.empty() || name.size() >= native_module_name_capacity)
        {
            return Status::exec_format("native module requirement name is empty or too long");
        }
        if (name == self)
        {
            return Status::exec_format("native module requires itself");
        }
        for (usize i = 0; i < requirements.count; ++i)
        {
            if (requirements.names[i] == name)
            {
                return Status::exec_format("native module names a requirement twice");
            }
        }
        if (requirements.count == requirements.names.size())
        {
            return Status::overflow("native module requires more modules than the loader bound");
        }
        requirements.names[requirements.count++] = name;
        at += name.size() + 1;
    }
    return requirements;
}

} // namespace

// Resolves a module's undefined symbols and records the live modules it binds to.
class NativeModuleLoader::Resolver
{
public:
    // The required modules are dependencies whether or not a symbol binds to them.
    Resolver(const NativeModuleLoader& loader, usize self, std::span<const u8> required)
        : loader_(loader)
        , self_(self)
    {
        for (const auto provider : required)
        {
            required_[required_count_++] = provider;
            static_cast<void>(depend(provider));
        }
    }

    Result<module_elf::Address> resolve(std::string_view name, bool weak)
    {
        for (const auto& record : kernel_module_exports())
        {
            if (name == record.name)
            {
                return static_cast<module_elf::Address>(record.address);
            }
        }
        usize provider = max_native_modules;
        auto address = loader_.module_export(name, provider);
        if (address)
        {
            if (provider == self_)
            {
                return Status::exec_format("native module imports its own export");
            }
            if (!required(provider))
            {
                missing_ = name;
                undeclared_ = true;
                return Status::denied("native module imports from a module it does not require");
            }
            if (auto status = depend(provider); !status)
            {
                return status;
            }
            return static_cast<module_elf::Address>(address.value());
        }
        if (weak)
        {
            return module_elf::Address{0};
        }
        missing_ = name;
        return Status::not_found("native module imports a symbol no kernel or module exports");
    }

    [[nodiscard]] std::span<const u8> dependencies() const
    {
        return {dependencies_.data(), count_};
    }

    [[nodiscard]] std::string_view missing() const
    {
        return missing_;
    }

    [[nodiscard]] bool undeclared() const
    {
        return undeclared_;
    }

private:
    [[nodiscard]] bool required(usize provider) const
    {
        for (usize i = 0; i < required_count_; ++i)
        {
            if (required_[i] == provider)
            {
                return true;
            }
        }
        return false;
    }

    Status depend(usize provider)
    {
        for (usize i = 0; i < count_; ++i)
        {
            if (dependencies_[i] == provider)
            {
                return Status::success();
            }
        }
        if (count_ == dependencies_.size())
        {
            return Status::overflow("native module depends on more modules than the loader bound");
        }
        dependencies_[count_++] = static_cast<u8>(provider);
        return Status::success();
    }

    const NativeModuleLoader& loader_;
    usize self_;
    std::array<u8, max_native_module_dependencies> dependencies_{};
    usize count_{0};
    std::array<u8, max_native_module_dependencies> required_{};
    usize required_count_{0};
    std::string_view missing_{};
    bool undeclared_{false};
};

void NativeModuleLoader::bind(
    memory::FrameAllocator& frames,
    fs::VirtualFileSystem* vfs,
    memory::SlabAllocator* objects,
    uptr direct_offset
)
{
    frames_ = &frames;
    vfs_ = vfs;
    // Without initialized frames (hosted kernel models) the module services
    // stay unbound and report not_initialized.
    static_cast<void>(memory_.bind(frames, objects, direct_offset));
    if (memory_.bound())
    {
        static_cast<void>(mappings_.bind(memory_));
    }
}

Result<usize> NativeModuleLoader::memory_slot(const NativeModuleContext& context) const
{
    const auto* entry = record(context);
    if (entry == nullptr
        || (entry->state != NativeModuleState::initializing && entry->state != NativeModuleState::live
            && entry->state != NativeModuleState::exiting))
    {
        return Status::denied("module context is not a loading, live or exiting module");
    }
    return static_cast<usize>(context.slot);
}

NativeModuleLoader::Record* NativeModuleLoader::record(const NativeModuleContext& context)
{
    if (context.slot >= modules_.size())
    {
        return nullptr;
    }
    auto& entry = modules_[context.slot];
    return entry.state != NativeModuleState::empty && entry.generation == context.generation ? &entry : nullptr;
}

const NativeModuleLoader::Record* NativeModuleLoader::record(const NativeModuleContext& context) const
{
    return const_cast<NativeModuleLoader*>(this)->record(context);
}

NativeModuleLoader::Record* NativeModuleLoader::find(std::string_view name)
{
    for (auto& entry : modules_)
    {
        if (entry.state != NativeModuleState::empty && entry.name.view() == name)
        {
            return &entry;
        }
    }
    return nullptr;
}

const NativeModuleLoader::Record* NativeModuleLoader::find(std::string_view name) const
{
    return const_cast<NativeModuleLoader*>(this)->find(name);
}

Result<uptr> NativeModuleLoader::module_export(std::string_view symbol, usize& provider) const
{
    for (usize slot = 0; slot < modules_.size(); ++slot)
    {
        const auto& entry = modules_[slot];
        if (entry.state != NativeModuleState::live)
        {
            continue;
        }
        const auto* records = reinterpret_cast<const ModuleExportRecord*>(entry.exports);
        for (usize i = 0; i < entry.export_count; ++i)
        {
            if (symbol == records[i].name)
            {
                provider = slot;
                return records[i].address;
            }
        }
    }
    return Status::not_found("symbol is not exported by a live module");
}

Result<uptr> NativeModuleLoader::resolve(std::string_view symbol) const
{
    for (const auto& record : kernel_module_exports())
    {
        if (symbol == record.name)
        {
            return record.address;
        }
    }
    usize provider = 0;
    return module_export(symbol, provider);
}

// A status from module code may name a message in module rodata; once the
// module's memory is released only the code survives.
Status NativeModuleLoader::sanitize(const Record& entry, Status status) const
{
    const auto message = reinterpret_cast<uptr>(status.message().data());
    if (status.message().empty() || message < entry.base || message - entry.base >= entry.bytes)
    {
        return status;
    }
    return Status{status.code(), "native module entry failed"};
}

void NativeModuleLoader::release_memory(Record& entry)
{
    if (entry.pages != 0 && frames_ != nullptr)
    {
        static_cast<void>(frames_->release_contiguous(entry.first, entry.pages, charges_));
    }
    entry.pages = 0;
    entry.base = 0;
    entry.bytes = 0;
}

Status NativeModuleLoader::place(std::span<const std::byte> image, Record& entry, usize slot)
{
    auto& object = scratch_object;
    auto& layout = scratch_layout;
    if (auto status = object.parse(image); !status)
    {
        return status;
    }
    auto descriptor = read_descriptor(object);
    if (!descriptor)
    {
        return descriptor.status();
    }
    if (find(descriptor.value().name) != nullptr)
    {
        return Status::already_exists("a native module with this name is loaded");
    }
    // Every required module is live before anything is allocated.
    auto requirements = read_requirements(object, descriptor.value().name);
    if (!requirements)
    {
        return requirements.status();
    }
    std::array<u8, max_native_module_dependencies> required{};
    for (usize i = 0; i < requirements.value().count; ++i)
    {
        const auto* provider = find(requirements.value().names[i]);
        if (provider == nullptr || provider->state != NativeModuleState::live)
        {
            console("OK_MODULE_REFUSED reason=requires module=");
            console(requirements.value().names[i]);
            console("\n");
            return Status::not_found("native module requires a module that is not live");
        }
        required[i] = static_cast<u8>(provider - modules_.data());
    }
    entry.requirement_count = requirements.value().count;
    if (auto status = entry.name.assign(descriptor.value().name); !status)
    {
        return status;
    }
    if (auto status = entry.version.assign(descriptor.value().version); !status)
    {
        return status;
    }
    if (auto status = module_elf::plan(object, layout); !status)
    {
        return status;
    }
    const usize pages = layout.image_bytes / module_elf::image_page_size;
    auto first = frames_->allocate_contiguous(pages, charges_, module_elf::image_page_size);
    if (!first)
    {
        return first.status();
    }
    entry.first = first.value();
    entry.pages = pages;
    entry.base = first.value().address;
    entry.bytes = layout.image_bytes;

    std::span<std::byte> memory{reinterpret_cast<std::byte*>(entry.base), entry.bytes};
    auto& relocator = scratch_relocator;
    relocator.reset(object, layout, memory, entry.base);
    relocator.populate();
    Resolver resolver(*this, slot, {required.data(), entry.requirement_count});
    module_elf::RelocationStats stats{};
    if (auto status = relocator.relocate(resolver, stats); !status)
    {
        if (!resolver.missing().empty())
        {
            console(
                resolver.undeclared() ? "OK_MODULE_REFUSED reason=undeclared symbol="
                                      : "OK_MODULE_REFUSED reason=unresolved symbol="
            );
            console(resolver.missing());
            console("\n");
        }
        release_memory(entry);
        return status;
    }
    // Instruction fetch sees the relocated text (and the stubs that end it).
    publish_code(entry.base, layout.class_end[static_cast<usize>(module_elf::SectionClass::text)]);

    // Export table: relocated {address, name} records inside the image.
    entry.exports = 0;
    entry.export_count = 0;
    if (auto exports = object.find_section(native_module_export_section); exports)
    {
        const auto header = object.section(exports.value());
        if (!layout.loaded(exports.value()) || header.size % sizeof(ModuleExportRecord) != 0)
        {
            release_memory(entry);
            return Status::exec_format("native module export table is invalid");
        }
        entry.exports = entry.base + layout.offsets[exports.value()];
        entry.export_count = static_cast<usize>(header.size / sizeof(ModuleExportRecord));
        const auto* records = reinterpret_cast<const ModuleExportRecord*>(entry.exports);
        for (usize i = 0; i < entry.export_count; ++i)
        {
            const auto name = reinterpret_cast<uptr>(records[i].name);
            if (name < entry.base || name - entry.base >= entry.bytes)
            {
                release_memory(entry);
                return Status::exec_format("native module export name lies outside the module");
            }
            const auto text = bounded_string(records[i].name, entry.base + entry.bytes - name);
            if (text.empty() || resolve(text))
            {
                release_memory(entry);
                return Status::already_exists("native module export is empty or already exported");
            }
        }
    }

    // Destructor tables are kept for unload; constructors run below.
    entry.fini_sections = 0;
    for (usize i = 1; i < object.section_count(); ++i)
    {
        const auto table = table_of(object, i);
        if (!layout.loaded(i) || table.kind == TableKind::none)
        {
            continue;
        }
        const auto header = object.section(i);
        if (header.size % sizeof(uptr) != 0)
        {
            release_memory(entry);
            return Status::exec_format("native module constructor table size is invalid");
        }
        if (table.kind == TableKind::destructors)
        {
            if (entry.fini_sections == entry.fini_offsets.size())
            {
                release_memory(entry);
                return Status::overflow("native module has too many destructor tables");
            }
            entry.fini_offsets[entry.fini_sections] = layout.offsets[i];
            entry.fini_reverse[entry.fini_sections] = table.reverse;
            entry.fini_counts[entry.fini_sections++] = static_cast<usize>(header.size / sizeof(uptr));
        }
    }

    entry.dependency_count = 0;
    for (const auto provider : resolver.dependencies())
    {
        entry.dependencies[entry.dependency_count++] = provider;
        ++modules_[provider].users;
    }
    entry.statistics = {};
    entry.statistics.relocations = stats.applied;
    entry.statistics.stubs = stats.stubs;
    entry.statistics.got = stats.got;
    entry.statistics.imports = stats.imports;
    entry.statistics.exports = entry.export_count;

    const auto descriptor_offset = layout.offsets[descriptor.value().section];
    const auto* loaded = reinterpret_cast<const NativeModuleDescriptor*>(entry.base + descriptor_offset);
    entry.init = loaded->init;
    entry.exit = loaded->exit;
    if (entry.init == nullptr)
    {
        for (usize i = 0; i < entry.dependency_count; ++i)
        {
            --modules_[entry.dependencies[i]].users;
        }
        entry.dependency_count = 0;
        release_memory(entry);
        return Status::exec_format("native module has no init entry");
    }

    // Constructors run only after every check that could still refuse the load.
    for (usize i = 1; i < object.section_count(); ++i)
    {
        const auto table = table_of(object, i);
        if (layout.loaded(i) && table.kind == TableKind::constructors)
        {
            run_table(
                entry.base + layout.offsets[i],
                static_cast<usize>(object.section(i).size / sizeof(uptr)),
                table.reverse
            );
        }
    }
    return Status::success();
}

// Unwinds a module that is (partly) placed. Devices it published with no
// consumer are withdrawn; anything still reaching its memory makes it defunct.
Status NativeModuleLoader::discard(Record& entry, usize slot, bool run_fini)
{
    const bool left_devices = entry.state == NativeModuleState::exiting && entry.devices != 0;
    sched::set_task_owner_generation(slot, 0);
    for (auto& device : devices_)
    {
        if (device.generation != 0 && device.owner == slot && !device.references)
        {
            device = {};
            --entry.devices;
        }
    }
    if (entry.devices || left_devices)
    {
        entry.state = NativeModuleState::defunct;
        return Status::busy(
            entry.devices ? "native module device is still referenced" : "native module exit left published devices"
        );
    }
    if (!sched::kernel_tasks_clean(slot))
    {
        entry.state = NativeModuleState::defunct;
        console("OK_MODULE_REFUSED reason=callbacks module=");
        console(entry.name.view());
        console("\n");
        return Status::busy("native module tasks or callbacks still own live objects");
    }
#if defined(OK_KERNEL_FREESTANDING)
    if (auto status = pci::cleanup({static_cast<u32>(slot), entry.generation}); !status)
    {
        entry.state = NativeModuleState::defunct;
        return status;
    }
#endif
    if (entry.base != 0 && interrupt_handlers_within(entry.base, entry.bytes) != 0)
    {
        entry.state = NativeModuleState::defunct;
        return Status::busy("native module memory is still bound to an interrupt line");
    }
    // Written only now: until the checks above, a callback on another CPU may
    // still read this state through the module's memory services.
    entry.state = NativeModuleState::exiting;
    if (run_fini)
    {
        for (usize table = entry.fini_sections; table != 0; --table)
        {
            run_table(
                entry.base + entry.fini_offsets[table - 1],
                entry.fini_counts[table - 1],
                entry.fini_reverse[table - 1]
            );
        }
    }
    // Kernel memory the module still holds may be reached through its code
    // (a page run's last reference, a DMA buffer a device still writes).
    if (!memory_.clean(slot) && memory_.bound())
    {
        entry.state = NativeModuleState::defunct;
        console("OK_MODULE_REFUSED reason=memory module=");
        console(entry.name.view());
        console("\n");
        return Status::busy("native module left kernel memory allocated");
    }
    // A live kernel mapping may still be reached through its code.
    if (mappings_.bound() && !mappings_.clean(slot))
    {
        entry.state = NativeModuleState::defunct;
        console("OK_MODULE_REFUSED reason=mappings module=");
        console(entry.name.view());
        console("\n");
        return Status::busy("native module left kernel mappings in place");
    }
    // A registered character region or a live module file reaches its code
    // through the operations (module-files.md).
    if (fs::kernel_module_files.regions_of(static_cast<u16>(slot))
        || fs::kernel_module_files.files_of(static_cast<u16>(slot)))
    {
        entry.state = NativeModuleState::defunct;
        console("OK_MODULE_REFUSED reason=files module=");
        console(entry.name.view());
        console("\n");
        return Status::busy("native module left a character region or a module file");
    }
    for (usize i = 0; i < entry.dependency_count; ++i)
    {
        --modules_[entry.dependencies[i]].users;
    }
    release_memory(entry);
    entry = {};
    fs::kernel_module_files.end_unload(static_cast<u16>(slot));
    return Status::success();
}

Result<u32> NativeModuleLoader::allocate_generation()
{
    // Zero stays exhausted so a stale context can never match again.
    if (!next_generation_)
    {
        return Status::overflow("native module generations exhausted");
    }
    return next_generation_++;
}

Result<NativeModuleContext> NativeModuleLoader::load(std::span<const std::byte> image)
{
    smp::check_bkl("module.load");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    if (frames_ == nullptr)
    {
        return Status::not_initialized("native module loader has no frame allocator");
    }
    usize slot = modules_.size();
    for (usize i = 0; i < modules_.size(); ++i)
    {
        if (modules_[i].state == NativeModuleState::empty)
        {
            slot = i;
            break;
        }
    }
    if (slot == modules_.size())
    {
        return Status::overflow("native module table is full");
    }
    const auto generation = allocate_generation();
    if (!generation)
    {
        return generation.status();
    }
    auto& entry = modules_[slot];
    entry = {};
    if (memory_.bound())
    {
        if (auto status = memory_.open(slot); !status)
        {
            return status;
        }
    }
    if (mappings_.bound())
    {
        if (auto status = mappings_.open(slot); !status)
        {
            return status;
        }
    }
    entry.state = NativeModuleState::initializing;
    entry.generation = generation.value();
    if (auto status = place(image, entry, slot); !status)
    {
        if (entry.base != 0)
        {
            static_cast<void>(discard(entry, slot, false));
        }
        else
        {
            entry = {};
        }
        return status;
    }
    NativeModuleContext context{static_cast<u32>(slot), entry.generation};
    sched::set_task_owner_generation(slot, entry.generation);
    auto status = entry.init(context);
    if (!status)
    {
        status = sanitize(entry, status);
        if (auto discarded = discard(entry, slot, true); !discarded)
        {
            return discarded;
        }
        return status;
    }
    entry.state = NativeModuleState::live;
    return context;
}

Status NativeModuleLoader::unload(std::string_view name)
{
    smp::check_bkl("module.unload");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    auto* entry = find(name);
    if (entry == nullptr)
    {
        return Status::not_found("native module is not loaded");
    }
    const auto slot = static_cast<usize>(entry - modules_.data());
    if (entry->state != NativeModuleState::live)
    {
        return Status::busy("native module is not live");
    }
    if (entry->users != 0)
    {
        return Status::busy("native module is used by another module");
    }
    if (entry->references != 0)
    {
        return Status::busy("native module objects are referenced");
    }
    if (interrupt_handlers_within(entry->base, entry->bytes, entry->generation) != 0)
    {
        return Status::busy("native module memory is bound to an interrupt line");
    }
    if (entry->exit == nullptr)
    {
        return Status::denied("native module has no exit entry");
    }
    // No open of the module's devices starts from here (module-files.md);
    // refused while one of its files is open.
    if (auto status = fs::kernel_module_files.begin_unload(static_cast<u16>(slot)); !status)
    {
        return status;
    }
    entry->state = NativeModuleState::exiting;
    NativeModuleContext context{static_cast<u32>(slot), entry->generation};
    if (auto status = entry->exit(context); !status)
    {
        entry->state = NativeModuleState::live;
        fs::kernel_module_files.end_unload(static_cast<u16>(slot));
        return status;
    }
    return discard(*entry, slot, true);
}

Status NativeModuleLoader::register_shutdown(const NativeModuleContext& context, ModuleShutdown callback)
{
    auto* entry = record(context);
    if (!entry || entry->state != NativeModuleState::initializing || !callback || entry->shutdown)
    {
        return Status::denied("shutdown registration requires a fresh module init");
    }
    entry->shutdown = callback;
    return {};
}

Status NativeModuleLoader::shutdown_preflight(bool final)
{
    if (checking_ || sealed_)
    {
        return Status::busy("native module inventory is closed");
    }
    checking_ = true;
    arch::synchronize_published_code();
    Status result{};
    for (const auto& entry : modules_)
    {
        if (entry.state == NativeModuleState::empty)
        {
            continue;
        }
        if (entry.state != NativeModuleState::live || !entry.shutdown)
        {
            result = Status::unsupported("unqualified native module owner");
            break;
        }
        result = invoke_shutdown(
            entry.name.view(),
            entry.shutdown,
            final ? ModuleShutdownPhase::preflight : ModuleShutdownPhase::capability
        );
        if (!result)
        {
            break;
        }
    }
    checking_ = false;
    sealed_ = final && result.ok();
    return result;
}

Status NativeModuleLoader::shutdown_stop()
{
    if (!sealed_ || stopping_)
    {
        return Status::denied("native module stop is not admitted");
    }
    stopping_ = true;
    arch::synchronize_published_code();
    Status first{};
    for (usize index = modules_.size(); index; --index)
    {
        const auto& entry = modules_[index - 1];
        if (entry.state == NativeModuleState::live)
        {
            auto status = invoke_shutdown(entry.name.view(), entry.shutdown, ModuleShutdownPhase::stop);
#if defined(OK_KERNEL_FREESTANDING)
            if (status)
            {
                status = pci::cleanup({static_cast<u32>(index - 1), entry.generation});
            }
#endif
            if (!status && first)
            {
                first = status;
            }
        }
    }
#if defined(OK_KERNEL_FREESTANDING)
    if (first)
    {
        first = pci::shutdown();
    }
#endif
    return first;
}

Status NativeModuleLoader::publish_device(
    const NativeModuleContext& context,
    ModuleDeviceClass device_class,
    std::string_view name,
    std::string_view interface,
    void* object
)
{
    smp::check_bkl("module.publish_device");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    auto* owner = record(context);
    if (owner == nullptr
        || (owner->state != NativeModuleState::initializing && owner->state != NativeModuleState::live))
    {
        return Status::denied("device publisher is not a loading or live module");
    }
    if (name.empty() || interface.empty() || object == nullptr)
    {
        return Status::invalid_argument("device publication needs a name, an interface and an object");
    }
    Device* free = nullptr;
    for (auto& device : devices_)
    {
        if (device.generation != 0 && device.name == name)
        {
            return Status::already_exists("a device with this name is published");
        }
        if (device.generation == 0 && free == nullptr)
        {
            free = &device;
        }
    }
    if (free == nullptr)
    {
        return Status::overflow("module device table is full");
    }
    const auto generation = allocate_generation();
    if (!generation)
    {
        return generation.status();
    }
    *free = Device{generation.value(), context.slot, device_class, name, interface, object, 0};
    ++owner->devices;
    return Status::success();
}

Status NativeModuleLoader::withdraw_device(const NativeModuleContext& context, std::string_view name)
{
    smp::check_bkl("module.withdraw_device");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    auto* owner = record(context);
    if (owner == nullptr)
    {
        return Status::denied("device owner is not a loaded module");
    }
    for (auto& device : devices_)
    {
        if (device.generation == 0 || device.owner != context.slot || device.name != name)
        {
            continue;
        }
        if (device.references != 0)
        {
            return Status::busy("device is referenced by a consumer");
        }
        device = {};
        --owner->devices;
        return Status::success();
    }
    return Status::not_found("module has not published this device");
}

Result<ModuleDeviceRef> NativeModuleLoader::acquire_device(
    ModuleDeviceClass device_class,
    std::string_view name,
    std::string_view interface
)
{
    smp::check_bkl("module.acquire_device");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    for (usize i = 0; i < devices_.size(); ++i)
    {
        auto& device = devices_[i];
        if (device.generation == 0 || device.device_class != device_class || device.name != name)
        {
            continue;
        }
        if (device.interface != interface)
        {
            return Status::invalid_argument("device publishes another interface");
        }
        auto& owner = modules_[device.owner];
        if (owner.state != NativeModuleState::live)
        {
            return Status::busy("device owner is not live");
        }
        ++device.references;
        ++owner.references;
        // The caller may call into the device next.
        arch::synchronize_published_code();
        return ModuleDeviceRef{static_cast<u32>(i), device.generation, device.object};
    }
    return Status::not_found("no module publishes this device");
}

Status NativeModuleLoader::release_device(ModuleDeviceRef& reference)
{
    smp::check_bkl("module.release_device");
    if (checking_ || sealed_)
    {
        return Status::denied("native module inventory is closed");
    }
    if (!reference.valid() || reference.slot >= devices_.size())
    {
        return Status::invalid_argument("device reference is invalid");
    }
    auto& device = devices_[reference.slot];
    if (device.generation != reference.generation || device.references == 0)
    {
        return Status::invalid_argument("device reference is stale");
    }
    --device.references;
    auto& owner = modules_[device.owner];
    --owner.references;
    if (!device.references && owner.state == NativeModuleState::defunct)
    {
        device = {};
        --owner.devices;
    }
    reference = {};
    return Status::success();
}

usize NativeModuleLoader::module_count() const
{
    usize count = 0;
    for (const auto& entry : modules_)
    {
        if (entry.state != NativeModuleState::empty)
        {
            ++count;
        }
    }
    return count;
}

Result<NativeModuleInfo> NativeModuleLoader::info(std::string_view name) const
{
    const auto* entry = find(name);
    if (entry == nullptr)
    {
        return Status::not_found("native module is not loaded");
    }
    auto out = entry->statistics;
    out.name = entry->name;
    out.version = entry->version;
    out.state = entry->state;
    out.base = entry->base;
    out.bytes = entry->bytes;
    out.dependencies = entry->dependency_count;
    out.requirements = entry->requirement_count;
    out.memory = memory_.usage(static_cast<usize>(entry - modules_.data()));
    out.mappings = mappings_.usage(static_cast<usize>(entry - modules_.data()));
    out.users = entry->users;
    out.devices = entry->devices;
    out.references = entry->references;
    return out;
}

std::string_view NativeModuleLoader::name_of(const NativeModuleContext& context) const
{
    const auto* entry = record(context);
    return entry == nullptr ? std::string_view{} : entry->name.view();
}

bool NativeModuleLoader::owns_address(uptr address) const
{
    for (const auto& entry : modules_)
    {
        if (entry.state != NativeModuleState::empty && address >= entry.base && address - entry.base < entry.bytes)
        {
            return true;
        }
    }
    return false;
}

NativeModuleLoader& native_module_loader()
{
    static NativeModuleLoader loader;
    return loader;
}

std::string_view native_module_state_name(NativeModuleState state)
{
    switch (state)
    {
        case NativeModuleState::empty:
            return "empty";
        case NativeModuleState::initializing:
            return "initializing";
        case NativeModuleState::live:
            return "live";
        case NativeModuleState::exiting:
            return "exiting";
        case NativeModuleState::defunct:
            return "defunct";
    }
    return "unknown";
}

// Calls modules make (exported by src/core/module_exports.cpp).
Status native_module_register_shutdown(const NativeModuleContext& context, ModuleShutdown callback)
{
    return native_module_loader().register_shutdown(context, callback);
}

Status native_module_publish_device(
    const NativeModuleContext& context,
    ModuleDeviceClass device_class,
    std::string_view name,
    std::string_view interface,
    void* object
)
{
    return native_module_loader().publish_device(context, device_class, name, interface, object);
}

Status native_module_withdraw_device(const NativeModuleContext& context, std::string_view name)
{
    return native_module_loader().withdraw_device(context, name);
}

void native_module_log(const NativeModuleContext& context, std::string_view text)
{
    console("OK_MODULE_LOG module=");
    console(native_module_loader().name_of(context));
    console(" ");
    console(text);
    console("\n");
}

} // namespace ok
