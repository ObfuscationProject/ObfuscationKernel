#pragma once

#include "ok/abi/linux_exec.hpp"
#include "ok/core/path.hpp"

namespace ok::abi::linux_user
{

// Bounded admission of a Linux dynamic image (a PT_INTERP main program or the
// ET_DYN interpreter it names) for one architecture profile, selected at
// compile time. It owns metadata only: the runtime resolves the interpreter,
// retains both file identities and maps their segments before it publishes an
// address space. Symbol relocation, TLS and dlopen stay in user space.
struct DynamicImage
{
    sched::LoadedElf loaded{};
    ExecMetadata metadata{};
    // The interpreter path's offset and size (including its NUL) in the main
    // image's admission prefix; zero for an interpreter.
    u64 interpreter_offset{0};
    u64 interpreter_size{0};
    // ET_DYN: every address is relative to a load bias the runtime chooses.
    bool position_independent{false};
};

enum class DynamicRole : u8
{
    main,        // ET_EXEC or ET_DYN with exactly one PT_INTERP; ET_DYN also needs a PT_PHDR
    interpreter, // ET_DYN without PT_INTERP
};

template <Profile Selected>
requires SupportedProfile<Selected>
class DynamicExec final
{
public:
    static constexpr const ProfileData& profile = Codec<Selected>::profile;
    static constexpr arch::Architecture architecture = ExecBootstrap<Selected>::architecture;
    static constexpr usize max_prefix_bytes = 64 * 1024;
    // PATH_MAX-bounded paths are legal; the musl loaders are 20-40 bytes.
    static constexpr usize max_interpreter_bytes = path_capacity;
    static constexpr usize elf_header_bytes = profile.word_bytes == 8 ? 64 : 52;
    static constexpr usize program_header_bytes = profile.word_bytes == 8 ? 56 : 32;
    static constexpr u64 page_bytes = 4096;

    [[nodiscard]] static Result<DynamicImage> inspect(
        std::span<const std::byte> prefix,
        usize file_bytes,
        DynamicRole role
    )
    {
        if (prefix.size() < elf_header_bytes || prefix.size() > max_prefix_bytes || prefix.size() > file_bytes)
        {
            return Status::invalid_argument("dynamic ELF prefix size");
        }
        const u64 osabi = read(prefix, 7, 1), abi_version = read(prefix, 8, 1);
        const u64 type = read(prefix, 16, 2);
        if (read(prefix, 0, 4, false) != 0x464c457f || read(prefix, 4, 1) != (is64 ? 2u : 1u)
            || read(prefix, 5, 1) != (profile.big_endian ? 2u : 1u) || read(prefix, 6, 1) != 1
            || (osabi != 0 && osabi != 3) || abi_version > (mips ? 1u : 0u)
            || (type != 3 && (type != 2 || role != DynamicRole::main)) || read(prefix, 20, 4) != 1
            || read(prefix, is64 ? 52 : 40, 2) != elf_header_bytes)
        {
            return Status::unsupported("unsupported dynamic ELF identity for the configured profile");
        }
        const u64 phoff = read(prefix, is64 ? 32 : 28, profile.word_bytes);
        const u64 phent = read(prefix, is64 ? 54 : 42, 2);
        const u64 phnum = read(prefix, is64 ? 56 : 44, 2);
        if (phent != program_header_bytes || !phnum || phnum == 0xffff || phoff < elf_header_bytes
            || phoff > prefix.size() || phnum > (prefix.size() - phoff) / phent)
        {
            return Status::invalid_argument("dynamic ELF program table is incomplete");
        }
        auto loaded = sched::ElfLoader{}.load_prefix(prefix, file_bytes, architecture);
        if (!loaded)
        {
            return loaded.status();
        }
        const u64 table_size = phnum * phent;
        u64 table_address = 0;
        if (exact_readable_mapping(loaded.value(), phoff, table_size, 0, false, table_address) != 1)
        {
            return Status::invalid_argument("dynamic ELF table has no unique readable load");
        }
        if (!table_address || table_address % profile.word_bytes)
        {
            return Status::invalid_argument("dynamic ELF table address is unaligned");
        }
        for (const auto& segment : loaded.value().segments)
        {
            if (!(segment.permissions & memory::page_read)
                || ((segment.permissions & memory::page_write) && (segment.permissions & memory::page_execute)))
            {
                return Status::denied("dynamic ELF load permissions violate W^X");
            }
            if (!target_range(segment.virtual_address, segment.memory_size + page_bytes))
            {
                return Status::overflow("dynamic ELF rounded load wraps");
            }
            const u64 begin = segment.virtual_address & ~(page_bytes - 1);
            const u64 end = (segment.virtual_address + segment.memory_size + page_bytes - 1) & ~(page_bytes - 1);
            for (const auto& other : loaded.value().segments)
            {
                if (&segment == &other)
                {
                    continue;
                }
                if (!target_range(other.virtual_address, other.memory_size + page_bytes))
                {
                    return Status::overflow("dynamic ELF rounded load wraps");
                }
                const u64 other_begin = other.virtual_address & ~(page_bytes - 1);
                const u64 other_end = (other.virtual_address + other.memory_size + page_bytes - 1) & ~(page_bytes - 1);
                if (begin < other_end && other_begin < end)
                {
                    return Status::invalid_argument("dynamic ELF load pages overlap");
                }
            }
        }
        DynamicImage image{
            .loaded = std::move(loaded.value()),
            .metadata =
                {.program_headers = table_address,
                 .program_header_size = phent,
                 .program_header_count = phnum,
                 .entry = read(prefix, 24, profile.word_bytes)},
            .position_independent = type == 3
        };
        bool saw_phdr = false, saw_dynamic = false, saw_stack = false, saw_interp = false, saw_relro = false;
        for (usize i = 0; i < phnum; ++i)
        {
            const usize at = static_cast<usize>(phoff) + i * program_header_bytes;
            const u64 kind = read(prefix, at, 4);
            const u64 flags = read(prefix, at + (is64 ? 4 : 24), 4);
            const u64 offset = read(prefix, at + (is64 ? 8 : 4), profile.word_bytes);
            const u64 address = read(prefix, at + (is64 ? 16 : 8), profile.word_bytes);
            const u64 files = read(prefix, at + (is64 ? 32 : 16), profile.word_bytes);
            const u64 memory = read(prefix, at + (is64 ? 40 : 20), profile.word_bytes);
            const u64 alignment = read(prefix, at + (is64 ? 48 : 28), profile.word_bytes);
            if (kind == pt_interp && files > max_interpreter_bytes)
            {
                return Status::name_too_long("ELF interpreter path exceeds capacity");
            }
            if (flags & ~u64{7})
            {
                return Status::invalid_argument("dynamic ELF program flags are invalid");
            }
            if (kind == pt_load || kind == pt_null)
            {
                continue;
            }
            if (!admitted_type(kind))
            {
                return Status::unsupported("unsupported dynamic ELF program type for the configured profile");
            }
            if (offset > file_bytes || files > file_bytes - offset)
            {
                return Status::invalid_argument("dynamic ELF program range or alignment");
            }
            // Notes and processor records describe file bytes, not memory.
            if (informational(kind))
            {
                continue;
            }
            // Address/offset congruence binds only file bytes: a PT_TLS with
            // nothing but zero fill (.tbss) has no meaningful offset.
            if (files > memory || !target_range(address, memory)
                || (alignment > 1
                    && ((alignment & (alignment - 1))
                        || (files && (address & (alignment - 1)) != (offset & (alignment - 1))))))
            {
                return Status::invalid_argument("dynamic ELF program range or alignment");
            }
            if (kind == pt_gnu_stack)
            {
                if (saw_stack || (flags & 1))
                {
                    return Status::denied("dynamic ELF executable or duplicate stack");
                }
                saw_stack = true;
                continue;
            }
            if (kind == pt_gnu_relro)
            {
                if (saw_relro || !contained_memory(image.loaded, address, memory))
                {
                    return Status::invalid_argument("dynamic ELF RELRO is duplicate or unmapped");
                }
                saw_relro = true;
                continue;
            }
            if (kind == pt_tls && memory != 0 && !contained_memory(image.loaded, address, memory))
            {
                return Status::invalid_argument("dynamic ELF TLS memory is not fully mapped");
            }
            if (kind == pt_tls && files == 0)
            {
                if (image.metadata.tls)
                {
                    return Status::invalid_argument("duplicate dynamic ELF TLS");
                }
                image.metadata.tls = TlsTemplate{offset, address, files, memory, alignment ? alignment : 1};
                continue;
            }
            u64 mapped = 0;
            if (!(flags & 4) || exact_readable_mapping(image.loaded, offset, files, address, true, mapped) != 1)
            {
                return Status::invalid_argument("dynamic ELF program bytes have no exact readable load");
            }
            if (kind == pt_phdr)
            {
                if (saw_phdr || offset != phoff || address != table_address || files != table_size
                    || memory != table_size)
                {
                    return Status::invalid_argument("dynamic ELF PT_PHDR is inconsistent");
                }
                saw_phdr = true;
            }
            else if (kind == pt_dynamic)
            {
                if (saw_dynamic || !files || memory != files)
                {
                    return Status::invalid_argument("dynamic ELF PT_DYNAMIC is inconsistent");
                }
                saw_dynamic = true;
            }
            else if (kind == pt_interp)
            {
                if (role != DynamicRole::main || saw_interp || files < 2 || memory != files)
                {
                    return Status::unsupported("dynamic ELF interpreter is absent or nested");
                }
                if (offset > prefix.size() || files > prefix.size() - offset)
                {
                    return Status::invalid_argument("dynamic ELF interpreter path exceeds admission prefix");
                }
                // An absolute path, NUL-terminated, without an embedded NUL.
                if (read(prefix, static_cast<usize>(offset), 1) != '/'
                    || read(prefix, static_cast<usize>(offset + files - 1), 1) != 0)
                {
                    return Status::invalid_argument("dynamic ELF interpreter path is not absolute and terminated");
                }
                for (u64 byte = 0; byte + 1 < files; ++byte)
                {
                    if (read(prefix, static_cast<usize>(offset + byte), 1) == 0)
                    {
                        return Status::invalid_argument("dynamic ELF interpreter path has an embedded NUL");
                    }
                }
                saw_interp = true;
                image.interpreter_offset = offset;
                image.interpreter_size = files;
            }
            else if (kind == pt_tls)
            {
                if (image.metadata.tls)
                {
                    return Status::invalid_argument("duplicate dynamic ELF TLS");
                }
                image.metadata.tls = TlsTemplate{offset, address, files, memory, alignment ? alignment : 1};
            }
        }
        // musl derives an ET_DYN main program's load bias from PT_PHDR; an
        // ET_EXEC needs none (linkers omit it for non-PIE images).
        if (!saw_dynamic || !saw_stack
            || (role == DynamicRole::main && (!saw_interp || (image.position_independent && !saw_phdr))))
        {
            return Status::unsupported("dynamic ELF lacks required musl program metadata");
        }
        return image;
    }

    // The interpreter path of an admitted main image, without its NUL.
    [[nodiscard]] static std::string_view interpreter_path(std::span<const std::byte> prefix, const DynamicImage& image)
    {
        if (!image.interpreter_size || image.interpreter_offset > prefix.size()
            || image.interpreter_size > prefix.size() - image.interpreter_offset)
        {
            return {};
        }
        return {
            reinterpret_cast<const char*>(prefix.data() + image.interpreter_offset),
            static_cast<usize>(image.interpreter_size - 1)
        };
    }

private:
    static constexpr bool is64 = profile.word_bytes == 8;
    static constexpr bool mips = architecture == arch::Architecture::mips || architecture == arch::Architecture::mips64;
    static constexpr u64 pt_null = 0, pt_load = 1, pt_dynamic = 2, pt_interp = 3, pt_note = 4, pt_phdr = 6, pt_tls = 7,
                         pt_gnu_eh_frame = 0x6474e550, pt_gnu_stack = 0x6474e551, pt_gnu_relro = 0x6474e552,
                         pt_gnu_property = 0x6474e553;

    // Processor-specific records each profile's linker emits.
    [[nodiscard]] static constexpr bool processor_type(u64 kind)
    {
        if constexpr (architecture == arch::Architecture::arm32)
        {
            return kind == 0x70000001; // PT_ARM_EXIDX
        }
        else if constexpr (architecture == arch::Architecture::rv32 || architecture == arch::Architecture::rv64)
        {
            return kind == 0x70000003; // PT_RISCV_ATTRIBUTES
        }
        else if constexpr (mips)
        {
            return kind == 0x70000000 || kind == 0x70000002 || kind == 0x70000003; // REGINFO, OPTIONS, ABIFLAGS
        }
        else
        {
            return false;
        }
    }

    [[nodiscard]] static constexpr bool informational(u64 kind)
    {
        return kind == pt_note || kind == pt_gnu_eh_frame || kind == pt_gnu_property || processor_type(kind);
    }

    [[nodiscard]] static constexpr bool admitted_type(u64 kind)
    {
        return kind == pt_dynamic || kind == pt_interp || kind == pt_phdr || kind == pt_tls || kind == pt_gnu_stack
               || kind == pt_gnu_relro || informational(kind);
    }

    [[nodiscard]] static u64 read(std::span<const std::byte> bytes, usize offset, usize width, bool target_order = true)
    {
        u64 value = 0;
        for (usize index = 0; index < width; ++index)
        {
            const usize shift = (target_order && profile.big_endian ? width - 1 - index : index) * 8;
            value |= static_cast<u64>(std::to_integer<u8>(bytes[offset + index])) << shift;
        }
        return value;
    }

    [[nodiscard]] static bool target_range(u64 address, u64 length)
    {
        constexpr u64 mask = Codec<Selected>::word_mask;
        return address <= mask && length <= mask - address;
    }

    [[nodiscard]] static usize exact_readable_mapping(
        const sched::LoadedElf& loaded,
        u64 offset,
        u64 size,
        u64 address,
        bool check_address,
        u64& mapped
    )
    {
        usize matches = 0;
        for (const auto& segment : loaded.segments)
        {
            if (!(segment.permissions & memory::page_read) || offset < segment.file_offset
                || offset - segment.file_offset > segment.file_size
                || size > segment.file_size - (offset - segment.file_offset))
            {
                continue;
            }
            const u64 candidate = segment.virtual_address + (offset - segment.file_offset);
            if (check_address && address != candidate)
            {
                continue;
            }
            mapped = candidate;
            ++matches;
        }
        return matches;
    }

    [[nodiscard]] static bool contained_memory(const sched::LoadedElf& loaded, u64 address, u64 size)
    {
        for (const auto& segment : loaded.segments)
        {
            if (address >= segment.virtual_address && address - segment.virtual_address <= segment.memory_size
                && size <= segment.memory_size - (address - segment.virtual_address))
            {
                return true;
            }
        }
        return false;
    }
};

} // namespace ok::abi::linux_user
