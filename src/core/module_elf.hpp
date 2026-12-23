#pragma once

// ELF relocatable-object loading for native modules: parsing, layout and the
// per-architecture REL/RELA relocation rules. Header-only and free of kernel
// state so that host tests instantiate every profile against real objects
// from the ten cross compilers; the kernel instantiates only its own profile
// (static dispatch on arch::configured_architecture()).
//
// Target addresses are carried as u64 whatever the host; 32-bit profiles
// compute PC-relative values modulo 2^32. Every multi-byte access is byte-wise
// in the profile's byte order, so unaligned relocation sites never fault on
// profiles that run without an MMU (Arm) and big-endian targets load on
// little-endian hosts.

#include "ok/arch/types.hpp"
#include "ok/core/types.hpp"

#include <array>
#include <span>
#include <string_view>

namespace ok::module_elf
{

using Address = u64;

inline constexpr usize max_sections = 512;
inline constexpr usize max_symbols = 16384;
inline constexpr usize max_stub_slots = 256;
inline constexpr usize max_got_slots = 256;
inline constexpr usize max_pending_hi16 = 64;
inline constexpr usize image_page_size = 4096;
inline constexpr u64 max_image_bytes = 8ull * 1024 * 1024;
inline constexpr u32 not_loaded = 0xffffffffu;

// ELF numbers used below.
inline constexpr u16 et_rel = 1;
inline constexpr u32 sht_progbits = 1;
inline constexpr u32 sht_symtab = 2;
inline constexpr u32 sht_strtab = 3;
inline constexpr u32 sht_rela = 4;
inline constexpr u32 sht_nobits = 8;
inline constexpr u32 sht_rel = 9;
inline constexpr u32 sht_init_array = 14;
inline constexpr u32 sht_fini_array = 15;
inline constexpr u32 sht_preinit_array = 16;
inline constexpr u32 sht_group = 17;
inline constexpr u32 sht_symtab_shndx = 18;
inline constexpr u64 shf_write = 0x1;
inline constexpr u64 shf_alloc = 0x2;
inline constexpr u64 shf_execinstr = 0x4;
inline constexpr u64 shf_tls = 0x400;
inline constexpr u16 shn_undef = 0;
inline constexpr u16 shn_loreserve = 0xff00;
inline constexpr u16 shn_abs = 0xfff1;
inline constexpr u16 shn_common = 0xfff2;
inline constexpr u8 stb_local = 0;
inline constexpr u8 stb_global = 1;
inline constexpr u8 stb_weak = 2;
inline constexpr u8 stt_tls = 6;

// Relocation numbers (checked against the host <elf.h> by the host tests).
namespace r386
{
inline constexpr u32 none = 0, abs32 = 1, pc32 = 2, plt32 = 4;
} // namespace r386

namespace rx86_64
{
inline constexpr u32 none = 0, abs64 = 1, pc32 = 2, plt32 = 4, gotpcrel = 9, abs32 = 10, abs32s = 11, pc64 = 24,
                     gotpcrelx = 41, rex_gotpcrelx = 42;
} // namespace rx86_64

namespace raarch64
{
inline constexpr u32 none = 0, none_alt = 256, abs64 = 257, abs32 = 258, abs16 = 259, prel64 = 260, prel32 = 261,
                     prel16 = 262, movw_uabs_g0 = 263, movw_uabs_g0_nc = 264, movw_uabs_g1 = 265, movw_uabs_g1_nc = 266,
                     movw_uabs_g2 = 267, movw_uabs_g2_nc = 268, movw_uabs_g3 = 269, ld_prel_lo19 = 273,
                     adr_prel_lo21 = 274, adr_prel_pg_hi21 = 275, adr_prel_pg_hi21_nc = 276, add_abs_lo12_nc = 277,
                     ldst8_abs_lo12_nc = 278, tstbr14 = 279, condbr19 = 280, jump26 = 282, call26 = 283,
                     ldst16_abs_lo12_nc = 284, ldst32_abs_lo12_nc = 285, ldst64_abs_lo12_nc = 286,
                     ldst128_abs_lo12_nc = 299, adr_got_page = 311, ld64_got_lo12_nc = 312;
} // namespace raarch64

namespace rarm
{
inline constexpr u32 none = 0, pc24 = 1, abs32 = 2, rel32 = 3, call = 28, jump24 = 29, target1 = 38, v4bx = 40,
                     prel31 = 42, movw_abs_nc = 43, movt_abs = 44, movw_prel_nc = 45, movt_prel = 46;
} // namespace rarm

namespace rriscv
{
inline constexpr u32 none = 0, abs32 = 1, abs64 = 2, branch = 16, jal = 17, call = 18, call_plt = 19, got_hi20 = 20,
                     pcrel_hi20 = 23, pcrel_lo12_i = 24, pcrel_lo12_s = 25, hi20 = 26, lo12_i = 27, lo12_s = 28,
                     add8 = 33, add16 = 34, add32 = 35, add64 = 36, sub8 = 37, sub16 = 38, sub32 = 39, sub64 = 40,
                     align = 43, rvc_branch = 44, rvc_jump = 45, relax = 51, sub6 = 52, set6 = 53, set8 = 54,
                     set16 = 55, set32 = 56, pcrel32 = 57;
} // namespace rriscv

namespace rloongarch
{
inline constexpr u32 none = 0, abs32 = 1, abs64 = 2, mark_la = 20, mark_pcrel = 21, add8 = 47, add16 = 48, add24 = 49,
                     add32 = 50, add64 = 51, sub8 = 52, sub16 = 53, sub24 = 54, sub32 = 55, sub64 = 56, b16 = 64,
                     b21 = 65, b26 = 66, abs_hi20 = 67, abs_lo12 = 68, abs64_lo20 = 69, abs64_hi12 = 70,
                     pcala_hi20 = 71, pcala_lo12 = 72, got_pc_hi20 = 75, got_pc_lo12 = 76, got_hi20 = 79, got_lo12 = 80,
                     pcrel32 = 99, relax = 100, align = 102, pcrel20_s2 = 103, add6 = 105, sub6 = 106, pcrel64 = 109,
                     call36 = 110;
} // namespace rloongarch

namespace rmips
{
inline constexpr u32 none = 0, abs32 = 2, abs26 = 4, hi16 = 5, lo16 = 6, pc16 = 10, abs64 = 18, higher = 28,
                     highest = 29, jalr = 37;
} // namespace rmips

namespace rppc
{
inline constexpr u32 none = 0, addr32 = 1, addr16 = 3, addr16_lo = 4, addr16_hi = 5, addr16_ha = 6, rel24 = 10,
                     rel14 = 11, pltrel24 = 18, rel32 = 26, rel16_lo = 250, rel16_hi = 251, rel16_ha = 252;
} // namespace rppc

enum class RelocationForm : u8
{
    rel,
    rela,
};

// Fixed per profile; selected at compile time.
template <arch::Architecture A>
struct Profile;

template <>
struct Profile<arch::Architecture::i386>
{
    static constexpr bool elf64 = false, little = true;
    static constexpr u16 machine = 3;
    static constexpr RelocationForm form = RelocationForm::rel;
    static constexpr usize stub_bytes = 0;
};

template <>
struct Profile<arch::Architecture::x86_64>
{
    static constexpr bool elf64 = true, little = true;
    static constexpr u16 machine = 62;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 16;
};

template <>
struct Profile<arch::Architecture::aarch64>
{
    static constexpr bool elf64 = true, little = true;
    static constexpr u16 machine = 183;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 16;
};

template <>
struct Profile<arch::Architecture::arm32>
{
    static constexpr bool elf64 = false, little = true;
    static constexpr u16 machine = 40;
    static constexpr RelocationForm form = RelocationForm::rel;
    static constexpr usize stub_bytes = 8;
};

template <>
struct Profile<arch::Architecture::rv64>
{
    static constexpr bool elf64 = true, little = true;
    static constexpr u16 machine = 243;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 0;
};

template <>
struct Profile<arch::Architecture::rv32>
{
    static constexpr bool elf64 = false, little = true;
    static constexpr u16 machine = 243;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 0;
};

template <>
struct Profile<arch::Architecture::loongarch64>
{
    static constexpr bool elf64 = true, little = true;
    static constexpr u16 machine = 258;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 20;
};

template <>
struct Profile<arch::Architecture::mips>
{
    static constexpr bool elf64 = false, little = false;
    static constexpr u16 machine = 8;
    static constexpr RelocationForm form = RelocationForm::rel;
    static constexpr usize stub_bytes = 16;
};

template <>
struct Profile<arch::Architecture::mips64>
{
    static constexpr bool elf64 = true, little = false;
    static constexpr u16 machine = 8;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 16;
};

template <>
struct Profile<arch::Architecture::ppc>
{
    static constexpr bool elf64 = false, little = false;
    static constexpr u16 machine = 20;
    static constexpr RelocationForm form = RelocationForm::rela;
    static constexpr usize stub_bytes = 16;
};

// ---------------------------------------------------------------------------
// Byte access and bit helpers

[[nodiscard]] constexpr u64 load(const std::byte* at, usize width, bool little)
{
    u64 value = 0;
    for (usize i = 0; i < width; ++i)
    {
        const auto byte = static_cast<u64>(std::to_integer<u8>(at[little ? i : width - 1 - i]));
        value |= byte << (8 * i);
    }
    return value;
}

constexpr void store(std::byte* at, usize width, u64 value, bool little)
{
    for (usize i = 0; i < width; ++i)
    {
        at[little ? i : width - 1 - i] = static_cast<std::byte>((value >> (8 * i)) & 0xff);
    }
}

[[nodiscard]] constexpr i64 sign_extend(u64 value, unsigned bits)
{
    const u64 mask = bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1;
    value &= mask;
    const u64 sign = u64{1} << (bits - 1);
    return static_cast<i64>((value ^ sign) - sign);
}

[[nodiscard]] constexpr bool fits_signed(i64 value, unsigned bits)
{
    const i64 limit = i64{1} << (bits - 1);
    return value >= -limit && value < limit;
}

[[nodiscard]] constexpr bool fits_unsigned(u64 value, unsigned bits)
{
    return bits >= 64 || value < (u64{1} << bits);
}

[[nodiscard]] constexpr u64 align_up(u64 value, u64 alignment)
{
    return alignment <= 1 ? value : (value + alignment - 1) & ~(alignment - 1);
}

// ---------------------------------------------------------------------------
// Parsed records

struct SectionHeader
{
    u32 name{0};
    u32 type{0};
    u64 flags{0};
    u64 offset{0};
    u64 size{0};
    u32 link{0};
    u32 info{0};
    u64 alignment{0};
    u64 entry_size{0};
};

struct SymbolEntry
{
    u32 name{0};
    u8 info{0};
    u16 section{0};
    u64 value{0};

    [[nodiscard]] constexpr u8 binding() const
    {
        return static_cast<u8>(info >> 4);
    }

    [[nodiscard]] constexpr u8 type() const
    {
        return static_cast<u8>(info & 0xf);
    }
};

struct RelocationEntry
{
    u64 offset{0};
    u32 symbol{0};
    u32 type{0};
    u32 type2{0};
    u32 type3{0};
    i64 addend{0};
};

enum class SectionClass : u8
{
    text,
    rodata,
    data,
    bss,
};

template <arch::Architecture A>
class Object final
{
public:
    using P = Profile<A>;
    static constexpr usize section_header_bytes = P::elf64 ? 64 : 40;
    static constexpr usize symbol_bytes = P::elf64 ? 24 : 16;
    static constexpr usize relocation_bytes =
        P::form == RelocationForm::rela ? (P::elf64 ? 24 : 12) : (P::elf64 ? 16 : 8);

    Status parse(std::span<const std::byte> file)
    {
        *this = Object{};
        file_ = file;
        if (file.size() < (P::elf64 ? 64u : 52u))
        {
            return Status::exec_format("module image is shorter than an ELF header");
        }
        if (byte(0) != 0x7f || byte(1) != 'E' || byte(2) != 'L' || byte(3) != 'F')
        {
            return Status::exec_format("module image is not ELF");
        }
        if (byte(4) != (P::elf64 ? 2 : 1))
        {
            return Status::exec_format("module ELF class differs from the kernel profile");
        }
        if (byte(5) != (P::little ? 1 : 2))
        {
            return Status::exec_format("module ELF byte order differs from the kernel profile");
        }
        if (byte(6) != 1)
        {
            return Status::exec_format("module ELF version is not 1");
        }
        if (u16_at(16) != et_rel)
        {
            return Status::exec_format("module is not an ELF relocatable object");
        }
        if (u16_at(18) != P::machine)
        {
            return Status::exec_format("module ELF machine differs from the kernel profile");
        }
        const u64 section_offset = P::elf64 ? u64_at(40) : u32_at(32);
        const u16 entry_bytes = u16_at(P::elf64 ? 58 : 46);
        section_count_ = u16_at(P::elf64 ? 60 : 48);
        const u16 names = u16_at(P::elf64 ? 62 : 50);
        if (entry_bytes != section_header_bytes)
        {
            return Status::exec_format("module section header size is invalid");
        }
        if (section_count_ == 0 || section_count_ > max_sections)
        {
            return Status::exec_format("module section count is zero or above the loader bound");
        }
        if (section_offset > file.size() || u64{section_count_} * entry_bytes > file.size() - section_offset)
        {
            return Status::exec_format("module section table exceeds the image");
        }
        section_offset_ = section_offset;
        if (names >= section_count_)
        {
            return Status::exec_format("module section name table index is invalid");
        }
        for (usize i = 0; i < section_count_; ++i)
        {
            const auto header = section(i);
            if (header.type != sht_nobits && (header.offset > file.size() || header.size > file.size() - header.offset))
            {
                return Status::exec_format("module section exceeds the image");
            }
            if (header.alignment > image_page_size || (header.alignment & (header.alignment - 1)) != 0)
            {
                return Status::exec_format("module section alignment is invalid or above a page");
            }
            if ((header.flags & shf_alloc) != 0 && (header.flags & shf_tls) != 0)
            {
                return Status::unsupported("module thread-local storage is not supported");
            }
            if ((header.flags & shf_alloc) != 0 && header.type == sht_preinit_array)
            {
                return Status::unsupported("module .preinit_array is not supported");
            }
            if (header.type == sht_symtab_shndx)
            {
                return Status::unsupported("module extended section indices are not supported");
            }
            if (header.type == sht_symtab)
            {
                if (symtab_ != 0)
                {
                    return Status::exec_format("module has more than one symbol table");
                }
                symtab_ = static_cast<u32>(i);
            }
        }
        section_names_ = section(names);
        if (section_names_.type != sht_strtab)
        {
            return Status::exec_format("module section name table is not a string table");
        }
        if (symtab_ == 0)
        {
            return Status::exec_format("module has no symbol table");
        }
        const auto table = section(symtab_);
        if (table.entry_size != symbol_bytes || table.size % symbol_bytes != 0)
        {
            return Status::exec_format("module symbol table entry size is invalid");
        }
        symbol_count_ = static_cast<usize>(table.size / symbol_bytes);
        if (symbol_count_ > max_symbols)
        {
            return Status::exec_format("module symbol count is above the loader bound");
        }
        if (table.link >= section_count_ || section(table.link).type != sht_strtab)
        {
            return Status::exec_format("module symbol table has no string table");
        }
        strings_ = section(table.link);
        for (usize i = 0; i < section_count_; ++i)
        {
            const auto header = section(i);
            if (header.type != sht_rel && header.type != sht_rela)
            {
                continue;
            }
            if (header.type != (P::form == RelocationForm::rela ? sht_rela : sht_rel))
            {
                return Status::exec_format("module relocation form differs from the profile");
            }
            if (header.entry_size != relocation_bytes || header.size % relocation_bytes != 0)
            {
                return Status::exec_format("module relocation entry size is invalid");
            }
            if (header.link != symtab_ || header.info >= section_count_)
            {
                return Status::exec_format("module relocation section links are invalid");
            }
        }
        return Status::success();
    }

    [[nodiscard]] usize section_count() const
    {
        return section_count_;
    }

    [[nodiscard]] usize symbol_count() const
    {
        return symbol_count_;
    }

    [[nodiscard]] u32 symbol_table() const
    {
        return symtab_;
    }

    [[nodiscard]] std::span<const std::byte> file() const
    {
        return file_;
    }

    [[nodiscard]] SectionHeader section(usize index) const
    {
        const u64 at = section_offset_ + index * section_header_bytes;
        if constexpr (P::elf64)
        {
            return {
                u32_at(at),
                u32_at(at + 4),
                u64_at(at + 8),
                u64_at(at + 24),
                u64_at(at + 32),
                u32_at(at + 40),
                u32_at(at + 44),
                u64_at(at + 48),
                u64_at(at + 56)
            };
        }
        else
        {
            return {
                u32_at(at),
                u32_at(at + 4),
                u32_at(at + 8),
                u32_at(at + 16),
                u32_at(at + 20),
                u32_at(at + 24),
                u32_at(at + 28),
                u32_at(at + 32),
                u32_at(at + 36)
            };
        }
    }

    [[nodiscard]] std::string_view section_name(usize index) const
    {
        return string_in(section_names_, section(index).name);
    }

    [[nodiscard]] Result<usize> find_section(std::string_view name) const
    {
        for (usize i = 1; i < section_count_; ++i)
        {
            if (section_name(i) == name)
            {
                return i;
            }
        }
        return Status::not_found("module section is absent");
    }

    [[nodiscard]] SymbolEntry symbol(usize index) const
    {
        const u64 at = section(symtab_).offset + index * symbol_bytes;
        if constexpr (P::elf64)
        {
            return {u32_at(at), byte(at + 4), u16_at(at + 6), u64_at(at + 8)};
        }
        else
        {
            return {u32_at(at), byte(at + 12), u16_at(at + 14), u32_at(at + 4)};
        }
    }

    [[nodiscard]] std::string_view symbol_name(const SymbolEntry& entry) const
    {
        return string_in(strings_, entry.name);
    }

    [[nodiscard]] usize relocation_count(const SectionHeader& header) const
    {
        return static_cast<usize>(header.size / relocation_bytes);
    }

    [[nodiscard]] RelocationEntry relocation(const SectionHeader& header, usize index) const
    {
        const u64 at = header.offset + index * relocation_bytes;
        RelocationEntry entry{};
        if constexpr (P::elf64)
        {
            entry.offset = u64_at(at);
            const u64 info = u64_at(at + 8);
            entry.symbol = static_cast<u32>(info >> 32);
            if constexpr (A == arch::Architecture::mips64)
            {
                entry.type = static_cast<u32>(info & 0xff);
                entry.type2 = static_cast<u32>((info >> 8) & 0xff);
                entry.type3 = static_cast<u32>((info >> 16) & 0xff);
            }
            else
            {
                entry.type = static_cast<u32>(info & 0xffffffffu);
            }
            if constexpr (P::form == RelocationForm::rela)
            {
                entry.addend = static_cast<i64>(u64_at(at + 16));
            }
        }
        else
        {
            entry.offset = u32_at(at);
            const u32 info = u32_at(at + 4);
            entry.symbol = info >> 8;
            entry.type = info & 0xff;
            if constexpr (P::form == RelocationForm::rela)
            {
                entry.addend = sign_extend(u32_at(at + 8), 32);
            }
        }
        return entry;
    }

    [[nodiscard]] static SectionClass classify(const SectionHeader& header)
    {
        if ((header.flags & shf_execinstr) != 0)
        {
            return SectionClass::text;
        }
        if (header.type == sht_nobits)
        {
            return SectionClass::bss;
        }
        if ((header.flags & shf_write) != 0)
        {
            return SectionClass::data;
        }
        return SectionClass::rodata;
    }

private:
    [[nodiscard]] u8 byte(u64 at) const
    {
        return at < file_.size() ? std::to_integer<u8>(file_[at]) : 0;
    }

    [[nodiscard]] u64 value_at(u64 at, usize width) const
    {
        if (at > file_.size() || width > file_.size() - at)
        {
            return 0;
        }
        return load(file_.data() + at, width, P::little);
    }

    [[nodiscard]] u16 u16_at(u64 at) const
    {
        return static_cast<u16>(value_at(at, 2));
    }

    [[nodiscard]] u32 u32_at(u64 at) const
    {
        return static_cast<u32>(value_at(at, 4));
    }

    [[nodiscard]] u64 u64_at(u64 at) const
    {
        return value_at(at, 8);
    }

    [[nodiscard]] std::string_view string_in(const SectionHeader& table, u32 offset) const
    {
        if (offset >= table.size)
        {
            return {};
        }
        const auto* begin = reinterpret_cast<const char*>(file_.data() + table.offset + offset);
        usize length = 0;
        while (offset + length < table.size && begin[length] != '\0')
        {
            ++length;
        }
        if (offset + length == table.size)
        {
            return {};
        }
        return {begin, length};
    }

    std::span<const std::byte> file_{};
    u64 section_offset_{0};
    usize section_count_{0};
    usize symbol_count_{0};
    u32 symtab_{0};
    SectionHeader section_names_{};
    SectionHeader strings_{};
};

// ---------------------------------------------------------------------------
// Layout: SHF_ALLOC sections grouped text | rodata | data | bss, each class
// starting on a page so a later slice can map the classes with W^X. Branch
// stubs end the text class; GOT slots end the data class.

struct Layout
{
    std::array<u32, max_sections> offsets{};
    std::array<u64, max_symbols / 64> stub_symbols{};
    std::array<usize, 4> class_begin{};
    std::array<usize, 4> class_end{};
    usize image_bytes{0};
    usize stub_offset{0};
    usize stub_capacity{0};
    usize got_offset{0};
    usize got_capacity{0};
    usize relocation_count{0};
    usize allocated_sections{0};

    [[nodiscard]] bool loaded(usize section) const
    {
        return section < offsets.size() && offsets[section] != not_loaded;
    }
};

template <arch::Architecture A>
struct Rules;

template <arch::Architecture A>
Status plan(const Object<A>& object, Layout& layout)
{
    using P = Profile<A>;
    layout.offsets.fill(not_loaded);
    layout.stub_symbols.fill(0);
    layout.relocation_count = 0;
    layout.allocated_sections = 0;
    usize stubs = 0, got = 0;
    for (usize i = 1; i < object.section_count(); ++i)
    {
        const auto header = object.section(i);
        if (header.type != sht_rel && header.type != sht_rela)
        {
            continue;
        }
        const auto target = object.section(header.info);
        if ((target.flags & shf_alloc) == 0)
        {
            continue;
        }
        const auto count = object.relocation_count(header);
        layout.relocation_count += count;
        for (usize r = 0; r < count; ++r)
        {
            const auto entry = object.relocation(header, r);
            if (entry.symbol >= object.symbol_count())
            {
                return Status::exec_format("module relocation names an invalid symbol");
            }
            if (Rules<A>::uses_got(entry.type))
            {
                ++got;
            }
            if (P::stub_bytes != 0 && Rules<A>::may_use_stub(entry.type)
                && object.symbol(entry.symbol).section == shn_undef)
            {
                auto& word = layout.stub_symbols[entry.symbol / 64];
                const u64 bit = u64{1} << (entry.symbol % 64);
                if ((word & bit) == 0)
                {
                    word |= bit;
                    ++stubs;
                }
            }
        }
    }
    if (stubs > max_stub_slots)
    {
        return Status::overflow("module needs more branch stubs than the loader bound");
    }
    if (got > max_got_slots)
    {
        return Status::overflow("module needs more GOT slots than the loader bound");
    }

    u64 cursor = 0;
    for (u8 group = 0; group < 4; ++group)
    {
        cursor = align_up(cursor, image_page_size);
        layout.class_begin[group] = static_cast<usize>(cursor);
        for (usize i = 1; i < object.section_count(); ++i)
        {
            const auto header = object.section(i);
            if ((header.flags & shf_alloc) == 0 || header.type == sht_group
                || static_cast<u8>(Object<A>::classify(header)) != group)
            {
                continue;
            }
            cursor = align_up(cursor, header.alignment);
            if (cursor > max_image_bytes || header.size > max_image_bytes - cursor)
            {
                return Status::no_memory("module image exceeds the loader bound");
            }
            layout.offsets[i] = static_cast<u32>(cursor);
            cursor += header.size;
            ++layout.allocated_sections;
        }
        if (group == static_cast<u8>(SectionClass::text))
        {
            cursor = align_up(cursor, 8);
            layout.stub_offset = static_cast<usize>(cursor);
            layout.stub_capacity = stubs;
            cursor += stubs * P::stub_bytes;
        }
        if (group == static_cast<u8>(SectionClass::data))
        {
            cursor = align_up(cursor, 8);
            layout.got_offset = static_cast<usize>(cursor);
            layout.got_capacity = got;
            cursor += got * (P::elf64 ? 8 : 4);
        }
        layout.class_end[group] = static_cast<usize>(cursor);
        if (cursor > max_image_bytes)
        {
            return Status::no_memory("module image exceeds the loader bound");
        }
    }
    layout.image_bytes = static_cast<usize>(align_up(cursor, image_page_size));
    if (layout.allocated_sections == 0)
    {
        return Status::exec_format("module has no allocated sections");
    }
    return Status::success();
}

// ---------------------------------------------------------------------------
// Relocation

// One relocation site, with S and P resolved and the implicit (REL) or
// explicit (RELA) addend.
struct Site
{
    std::byte* location{nullptr};
    u64 room{0};
    Address place{0};
    Address symbol_value{0};
    i64 addend{0};
    bool undefined{false};
    u32 symbol{0};
    u32 type{0};
};

struct RelocationStats
{
    usize applied{0};
    usize stubs{0};
    usize got{0};
    usize imports{0};
};

template <typename R>
concept SymbolResolver = requires(R resolver, std::string_view name, bool weak) {
    { resolver.resolve(name, weak) } -> std::same_as<Result<Address>>;
};

// The rules call back into their relocator for branch stubs, GOT slots and
// the RISC-V PCREL pairing scan; the relocator type is a template argument.

namespace detail
{
template <bool Little>
inline u32 load32(const Site& site, u64 at = 0)
{
    return static_cast<u32>(load(site.location + at, 4, Little));
}

template <bool Little>
inline void store32(const Site& site, u32 value, u64 at = 0)
{
    store(site.location + at, 4, value, Little);
}

inline Status need(const Site& site, u64 bytes)
{
    return site.room >= bytes ? Status::success() : Status::exec_format("module relocation site exceeds its section");
}

inline Status overflow()
{
    return Status::overflow("module relocation value is out of range");
}

inline Status unsupported()
{
    return Status::unsupported("module relocation type is not supported by this profile");
}

// PC-relative arithmetic: 32-bit profiles wrap modulo 2^32.
template <bool Elf64>
inline i64 pcrel(Address target, Address place)
{
    if constexpr (Elf64)
    {
        return static_cast<i64>(target - place);
    }
    else
    {
        return sign_extend(static_cast<u32>(target - place), 32);
    }
}
} // namespace detail

// -- i386 (REL) --------------------------------------------------------------
template <>
struct Rules<arch::Architecture::i386>
{
    static constexpr bool may_use_stub(u32)
    {
        return false;
    }

    static constexpr bool uses_got(u32)
    {
        return false;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == r386::none;
    }

    static i64 implicit_addend(u32, const std::byte* location, u64 room)
    {
        return room >= 4 ? sign_extend(load(location, 4, true), 32) : 0;
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        if (auto status = need(site, 4); !status)
        {
            return status;
        }
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        switch (site.type)
        {
            case r386::abs32:
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case r386::pc32:
            case r386::plt32:
                store32<true>(site, static_cast<u32>(target - site.place));
                return Status::success();
            default:
                return unsupported();
        }
    }
};

// -- x86_64 (RELA) -------------------------------------------------------------
template <>
struct Rules<arch::Architecture::x86_64>
{
    static constexpr bool may_use_stub(u32 type)
    {
        return type == rx86_64::plt32;
    }

    static constexpr bool uses_got(u32 type)
    {
        return type == rx86_64::gotpcrel || type == rx86_64::gotpcrelx || type == rx86_64::rex_gotpcrelx;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == rx86_64::none;
    }

    static i64 implicit_addend(u32, const std::byte*, u64)
    {
        return 0;
    }

    static void write_stub(std::byte* at, Address target)
    {
        // jmp *0(%rip); .quad target
        const u8 code[6] = {0xff, 0x25, 0, 0, 0, 0};
        for (usize i = 0; i < 6; ++i)
        {
            at[i] = static_cast<std::byte>(code[i]);
        }
        store(at + 6, 8, target, true);
        at[14] = static_cast<std::byte>(0xcc);
        at[15] = static_cast<std::byte>(0xcc);
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        switch (site.type)
        {
            case rx86_64::abs64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, target, true);
                return Status::success();
            case rx86_64::pc64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, target - site.place, true);
                return Status::success();
            case rx86_64::abs32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_unsigned(target, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case rx86_64::abs32s:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_signed(static_cast<i64>(target), 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case rx86_64::pc32:
            case rx86_64::plt32:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                i64 value = static_cast<i64>(target - site.place);
                if (!fits_signed(value, 32) && site.type == rx86_64::plt32 && site.undefined)
                {
                    auto stub = services.stub(site.symbol_value);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    value = static_cast<i64>(stub.value() + static_cast<u64>(site.addend) - site.place);
                }
                if (!fits_signed(value, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(value));
                return Status::success();
            }
            case rx86_64::gotpcrel:
            case rx86_64::gotpcrelx:
            case rx86_64::rex_gotpcrelx:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                auto slot = services.got(site.symbol_value);
                if (!slot)
                {
                    return slot.status();
                }
                const i64 value = static_cast<i64>(slot.value() + static_cast<u64>(site.addend) - site.place);
                if (!fits_signed(value, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(value));
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

// -- AArch64 (RELA) ------------------------------------------------------------
template <>
struct Rules<arch::Architecture::aarch64>
{
    static constexpr bool may_use_stub(u32 type)
    {
        return type == raarch64::call26 || type == raarch64::jump26;
    }

    static constexpr bool uses_got(u32 type)
    {
        return type == raarch64::adr_got_page || type == raarch64::ld64_got_lo12_nc;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == raarch64::none || type == raarch64::none_alt;
    }

    static i64 implicit_addend(u32, const std::byte*, u64)
    {
        return 0;
    }

    static void write_stub(std::byte* at, Address target)
    {
        store(at, 4, 0x58000050u, true);     // ldr x16, #8
        store(at + 4, 4, 0xd61f0200u, true); // br x16
        store(at + 8, 8, target, true);
    }

    static u32 adr(u32 insn, i64 immediate)
    {
        const u32 value = static_cast<u32>(immediate);
        return (insn & ~((3u << 29) | (0x7ffffu << 5))) | ((value & 3u) << 29) | (((value >> 2) & 0x7ffffu) << 5);
    }

    static u32 imm12(u32 insn, u64 value)
    {
        return (insn & ~(0xfffu << 10)) | (static_cast<u32>(value & 0xfffu) << 10);
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        const u64 width = site.type == raarch64::abs64 || site.type == raarch64::prel64   ? 8
                          : site.type == raarch64::abs16 || site.type == raarch64::prel16 ? 2
                                                                                          : 4;
        if (auto status = need(site, width); !status)
        {
            return status;
        }
        const u32 insn = width == 4 ? load32<true>(site) : 0;
        const i64 relative = static_cast<i64>(target - site.place);
        switch (site.type)
        {
            case raarch64::abs64:
                store(site.location, 8, target, true);
                return Status::success();
            case raarch64::prel64:
                store(site.location, 8, static_cast<u64>(relative), true);
                return Status::success();
            case raarch64::abs32:
                if (!fits_signed(static_cast<i64>(target), 32) && !fits_unsigned(target, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case raarch64::abs16:
                if (!fits_signed(static_cast<i64>(target), 16) && !fits_unsigned(target, 16))
                {
                    return overflow();
                }
                store(site.location, 2, target, true);
                return Status::success();
            case raarch64::prel32:
                if (!fits_signed(relative, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(relative));
                return Status::success();
            case raarch64::prel16:
                if (!fits_signed(relative, 16))
                {
                    return overflow();
                }
                store(site.location, 2, static_cast<u64>(relative), true);
                return Status::success();
            case raarch64::movw_uabs_g0:
            case raarch64::movw_uabs_g0_nc:
            case raarch64::movw_uabs_g1:
            case raarch64::movw_uabs_g1_nc:
            case raarch64::movw_uabs_g2:
            case raarch64::movw_uabs_g2_nc:
            case raarch64::movw_uabs_g3:
            {
                const unsigned group = site.type == raarch64::movw_uabs_g3   ? 3
                                       : site.type >= raarch64::movw_uabs_g2 ? 2
                                       : site.type >= raarch64::movw_uabs_g1 ? 1
                                                                             : 0;
                const bool checked = site.type == raarch64::movw_uabs_g0 || site.type == raarch64::movw_uabs_g1
                                     || site.type == raarch64::movw_uabs_g2;
                if (checked && !fits_unsigned(target, 16 * (group + 1)))
                {
                    return overflow();
                }
                const u32 field = static_cast<u32>((target >> (16 * group)) & 0xffffu);
                store32<true>(site, (insn & ~(0xffffu << 5)) | (field << 5));
                return Status::success();
            }
            case raarch64::ld_prel_lo19:
            case raarch64::condbr19:
                if (!fits_signed(relative, 21) || (relative & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, (insn & ~(0x7ffffu << 5)) | ((static_cast<u32>(relative >> 2) & 0x7ffffu) << 5));
                return Status::success();
            case raarch64::tstbr14:
                if (!fits_signed(relative, 16) || (relative & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, (insn & ~(0x3fffu << 5)) | ((static_cast<u32>(relative >> 2) & 0x3fffu) << 5));
                return Status::success();
            case raarch64::adr_prel_lo21:
                if (!fits_signed(relative, 21))
                {
                    return overflow();
                }
                store32<true>(site, adr(insn, relative));
                return Status::success();
            case raarch64::adr_prel_pg_hi21:
            case raarch64::adr_prel_pg_hi21_nc:
            {
                const i64 pages = static_cast<i64>((target & ~u64{0xfff}) - (site.place & ~u64{0xfff})) >> 12;
                if (site.type == raarch64::adr_prel_pg_hi21 && !fits_signed(pages, 21))
                {
                    return overflow();
                }
                store32<true>(site, adr(insn, pages));
                return Status::success();
            }
            case raarch64::add_abs_lo12_nc:
            case raarch64::ldst8_abs_lo12_nc:
                store32<true>(site, imm12(insn, target & 0xfff));
                return Status::success();
            case raarch64::ldst16_abs_lo12_nc:
                store32<true>(site, imm12(insn, (target & 0xfff) >> 1));
                return Status::success();
            case raarch64::ldst32_abs_lo12_nc:
                store32<true>(site, imm12(insn, (target & 0xfff) >> 2));
                return Status::success();
            case raarch64::ldst64_abs_lo12_nc:
                store32<true>(site, imm12(insn, (target & 0xfff) >> 3));
                return Status::success();
            case raarch64::ldst128_abs_lo12_nc:
                store32<true>(site, imm12(insn, (target & 0xfff) >> 4));
                return Status::success();
            case raarch64::jump26:
            case raarch64::call26:
            {
                i64 value = relative;
                if (!fits_signed(value, 28) && site.undefined)
                {
                    auto stub = services.stub(site.symbol_value);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    value = static_cast<i64>(stub.value() + static_cast<u64>(site.addend) - site.place);
                }
                if (!fits_signed(value, 28) || (value & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, (insn & 0xfc000000u) | (static_cast<u32>(value >> 2) & 0x03ffffffu));
                return Status::success();
            }
            case raarch64::adr_got_page:
            case raarch64::ld64_got_lo12_nc:
            {
                auto slot = services.got(target);
                if (!slot)
                {
                    return slot.status();
                }
                if (site.type == raarch64::ld64_got_lo12_nc)
                {
                    store32<true>(site, imm12(insn, (slot.value() & 0xfff) >> 3));
                    return Status::success();
                }
                const i64 pages = static_cast<i64>((slot.value() & ~u64{0xfff}) - (site.place & ~u64{0xfff})) >> 12;
                if (!fits_signed(pages, 21))
                {
                    return overflow();
                }
                store32<true>(site, adr(insn, pages));
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

// -- Arm (REL, A32) ------------------------------------------------------------
template <>
struct Rules<arch::Architecture::arm32>
{
    static constexpr bool may_use_stub(u32 type)
    {
        return type == rarm::call || type == rarm::jump24 || type == rarm::pc24;
    }

    static constexpr bool uses_got(u32)
    {
        return false;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == rarm::none || type == rarm::v4bx;
    }

    static i64 implicit_addend(u32 type, const std::byte* location, u64 room)
    {
        if (room < 4)
        {
            return 0;
        }
        const u32 insn = static_cast<u32>(load(location, 4, true));
        switch (type)
        {
            case rarm::call:
            case rarm::jump24:
            case rarm::pc24:
                return sign_extend(u64{insn & 0x00ffffffu} << 2, 26);
            case rarm::movw_abs_nc:
            case rarm::movt_abs:
            case rarm::movw_prel_nc:
            case rarm::movt_prel:
                return sign_extend(((insn >> 4) & 0xf000u) | (insn & 0x0fffu), 16);
            case rarm::prel31:
                return sign_extend(insn & 0x7fffffffu, 31);
            default:
                return sign_extend(insn, 32);
        }
    }

    static void write_stub(std::byte* at, Address target)
    {
        store(at, 4, 0xe51ff004u, true); // ldr pc, [pc, #-4]
        store(at + 4, 4, target, true);
    }

    static u32 movw(u32 insn, u32 value)
    {
        return (insn & 0xfff0f000u) | ((value & 0xf000u) << 4) | (value & 0x0fffu);
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        if (auto status = need(site, 4); !status)
        {
            return status;
        }
        const u32 insn = load32<true>(site);
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        const i64 relative = pcrel<false>(target, site.place);
        switch (site.type)
        {
            case rarm::abs32:
            case rarm::target1:
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case rarm::rel32:
                store32<true>(site, static_cast<u32>(relative));
                return Status::success();
            case rarm::call:
            case rarm::jump24:
            case rarm::pc24:
            {
                i64 value = relative;
                // Thumb targets and far targets go through an interworking stub.
                if ((!fits_signed(value, 26) || (site.symbol_value & 1) != 0) && site.undefined)
                {
                    auto stub = services.stub(site.symbol_value);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    value = pcrel<false>(stub.value() + static_cast<u64>(site.addend), site.place);
                }
                if (!fits_signed(value, 26) || (value & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, (insn & 0xff000000u) | (static_cast<u32>(value >> 2) & 0x00ffffffu));
                return Status::success();
            }
            case rarm::movw_abs_nc:
                store32<true>(site, movw(insn, static_cast<u32>(target & 0xffffu)));
                return Status::success();
            case rarm::movt_abs:
                store32<true>(site, movw(insn, static_cast<u32>((target >> 16) & 0xffffu)));
                return Status::success();
            case rarm::movw_prel_nc:
                store32<true>(site, movw(insn, static_cast<u32>(relative) & 0xffffu));
                return Status::success();
            case rarm::movt_prel:
                store32<true>(site, movw(insn, (static_cast<u32>(relative) >> 16) & 0xffffu));
                return Status::success();
            case rarm::prel31:
                if (!fits_signed(relative, 31))
                {
                    return overflow();
                }
                store32<true>(site, (insn & 0x80000000u) | (static_cast<u32>(relative) & 0x7fffffffu));
                return Status::success();
            default:
                return unsupported();
        }
    }
};

// -- RISC-V (RELA, RV32 and RV64) ----------------------------------------------
template <bool Elf64>
struct RiscvRules
{
    static constexpr arch::Architecture architecture = Elf64 ? arch::Architecture::rv64 : arch::Architecture::rv32;

    static constexpr bool may_use_stub(u32)
    {
        return false;
    }

    static constexpr bool uses_got(u32 type)
    {
        return type == rriscv::got_hi20;
    }

    static constexpr bool ignored(u32 type)
    {
        // No relaxation is performed: the assembler's alignment padding stays.
        return type == rriscv::none || type == rriscv::relax || type == rriscv::align;
    }

    static i64 implicit_addend(u32, const std::byte*, u64)
    {
        return 0;
    }

    static u32 u_type(u32 insn, i64 hi20)
    {
        return (insn & 0xfffu) | (static_cast<u32>(hi20) << 12);
    }

    static u32 i_type(u32 insn, i64 lo12)
    {
        return (insn & 0x000fffffu) | ((static_cast<u32>(lo12) & 0xfffu) << 20);
    }

    static u32 s_type(u32 insn, i64 lo12)
    {
        const u32 value = static_cast<u32>(lo12);
        return (insn & 0x01fff07fu) | (((value >> 5) & 0x7fu) << 25) | ((value & 0x1fu) << 7);
    }

    static i64 hi20(i64 value)
    {
        return ((value + 0x800) >> 12) & 0xfffff;
    }

    static i64 lo12(i64 value)
    {
        return value - (((value + 0x800) >> 12) << 12);
    }

    static bool reachable(i64 value)
    {
        // RV32 auipc arithmetic wraps; RV64 reaches +-2 GiB around the site.
        return !Elf64 || (value >= -(i64{1} << 31) - 0x800 && value < (i64{1} << 31) - 0x800);
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        const i64 relative = pcrel<Elf64>(target, site.place);
        switch (site.type)
        {
            case rriscv::abs32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case rriscv::abs64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, target, true);
                return Status::success();
            case rriscv::pcrel32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<true>(site, static_cast<u32>(relative));
                return Status::success();
            case rriscv::add8:
            case rriscv::add16:
            case rriscv::add32:
            case rriscv::add64:
            case rriscv::sub8:
            case rriscv::sub16:
            case rriscv::sub32:
            case rriscv::sub64:
            {
                const bool add = site.type <= rriscv::add64;
                const unsigned index = add ? site.type - rriscv::add8 : site.type - rriscv::sub8;
                const usize width = usize{1} << index;
                if (auto status = need(site, width); !status)
                {
                    return status;
                }
                const u64 old = load(site.location, width, true);
                store(site.location, width, add ? old + target : old - target, true);
                return Status::success();
            }
            case rriscv::set6:
            case rriscv::sub6:
            {
                if (auto status = need(site, 1); !status)
                {
                    return status;
                }
                const u8 old = std::to_integer<u8>(site.location[0]);
                const u8 value = site.type == rriscv::set6 ? static_cast<u8>(target)
                                                           : static_cast<u8>(old - static_cast<u8>(target));
                site.location[0] = static_cast<std::byte>((old & 0xc0u) | (value & 0x3fu));
                return Status::success();
            }
            case rriscv::set8:
            case rriscv::set16:
            case rriscv::set32:
            {
                const usize width = site.type == rriscv::set8 ? 1 : site.type == rriscv::set16 ? 2 : 4;
                if (auto status = need(site, width); !status)
                {
                    return status;
                }
                store(site.location, width, target, true);
                return Status::success();
            }
            case rriscv::branch:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 13) || (relative & 1) != 0)
                {
                    return overflow();
                }
                const u32 v = static_cast<u32>(relative);
                const u32 insn = load32<true>(site) & 0x01fff07fu;
                store32<true>(
                    site,
                    insn | (((v >> 12) & 1u) << 31) | (((v >> 5) & 0x3fu) << 25) | (((v >> 1) & 0xfu) << 8)
                        | (((v >> 11) & 1u) << 7)
                );
                return Status::success();
            }
            case rriscv::jal:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 21) || (relative & 1) != 0)
                {
                    return overflow();
                }
                const u32 v = static_cast<u32>(relative);
                const u32 insn = load32<true>(site) & 0x00000fffu;
                store32<true>(
                    site,
                    insn | (((v >> 20) & 1u) << 31) | (((v >> 1) & 0x3ffu) << 21) | (((v >> 11) & 1u) << 20)
                        | (((v >> 12) & 0xffu) << 12)
                );
                return Status::success();
            }
            case rriscv::rvc_branch:
            {
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 9) || (relative & 1) != 0)
                {
                    return overflow();
                }
                const u32 v = static_cast<u32>(relative);
                const u32 insn = static_cast<u32>(load(site.location, 2, true)) & 0xe383u;
                const u32 bits = (((v >> 8) & 1u) << 12) | (((v >> 3) & 3u) << 10) | (((v >> 6) & 3u) << 5)
                                 | (((v >> 1) & 3u) << 3) | (((v >> 5) & 1u) << 2);
                store(site.location, 2, insn | bits, true);
                return Status::success();
            }
            case rriscv::rvc_jump:
            {
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 12) || (relative & 1) != 0)
                {
                    return overflow();
                }
                const u32 v = static_cast<u32>(relative);
                const u32 insn = static_cast<u32>(load(site.location, 2, true)) & 0xe003u;
                const u32 bits = (((v >> 11) & 1u) << 12) | (((v >> 4) & 1u) << 11) | (((v >> 8) & 3u) << 9)
                                 | (((v >> 10) & 1u) << 8) | (((v >> 6) & 1u) << 7) | (((v >> 7) & 1u) << 6)
                                 | (((v >> 1) & 7u) << 3) | (((v >> 5) & 1u) << 2);
                store(site.location, 2, insn | bits, true);
                return Status::success();
            }
            case rriscv::call:
            case rriscv::call_plt:
            {
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                if (!reachable(relative))
                {
                    return overflow();
                }
                store32<true>(site, u_type(load32<true>(site), hi20(relative)));
                store32<true>(site, i_type(load32<true>(site, 4), lo12(relative)), 4);
                return Status::success();
            }
            case rriscv::pcrel_hi20:
            case rriscv::got_hi20:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                i64 value = relative;
                if (site.type == rriscv::got_hi20)
                {
                    auto slot = services.got(site.symbol_value);
                    if (!slot)
                    {
                        return slot.status();
                    }
                    value = pcrel<Elf64>(slot.value() + static_cast<u64>(site.addend), site.place);
                }
                if (!reachable(value))
                {
                    return overflow();
                }
                store32<true>(site, u_type(load32<true>(site), hi20(value)));
                return Status::success();
            }
            case rriscv::pcrel_lo12_i:
            case rriscv::pcrel_lo12_s:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                // The symbol labels the auipc; its HI20 site supplies the value.
                auto value = services.pcrel_hi(target);
                if (!value)
                {
                    return value.status();
                }
                const u32 insn = load32<true>(site);
                store32<true>(
                    site,
                    site.type == rriscv::pcrel_lo12_i ? i_type(insn, lo12(value.value()))
                                                      : s_type(insn, lo12(value.value()))
                );
                return Status::success();
            }
            case rriscv::hi20:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (Elf64 && !fits_signed(static_cast<i64>(target) + 0x800, 32))
                {
                    return overflow();
                }
                store32<true>(site, u_type(load32<true>(site), hi20(static_cast<i64>(target))));
                return Status::success();
            }
            case rriscv::lo12_i:
            case rriscv::lo12_s:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                const u32 insn = load32<true>(site);
                const i64 low = lo12(static_cast<i64>(target));
                store32<true>(site, site.type == rriscv::lo12_i ? i_type(insn, low) : s_type(insn, low));
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

template <>
struct Rules<arch::Architecture::rv64> : RiscvRules<true>
{
};

template <>
struct Rules<arch::Architecture::rv32> : RiscvRules<false>
{
};

// -- LoongArch64 (RELA) ----------------------------------------------------------
template <>
struct Rules<arch::Architecture::loongarch64>
{
    static constexpr bool may_use_stub(u32 type)
    {
        return type == rloongarch::b26;
    }

    static constexpr bool uses_got(u32 type)
    {
        return type == rloongarch::got_pc_hi20 || type == rloongarch::got_pc_lo12 || type == rloongarch::got_hi20
               || type == rloongarch::got_lo12;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == rloongarch::none || type == rloongarch::relax || type == rloongarch::align
               || type == rloongarch::mark_la || type == rloongarch::mark_pcrel;
    }

    static i64 implicit_addend(u32, const std::byte*, u64)
    {
        return 0;
    }

    static void write_stub(std::byte* at, Address target)
    {
        // $t8 (r20): lu12i.w, ori, lu32i.d, lu52i.d, jirl $zero, $t8, 0
        constexpr u32 t8 = 20;
        store(at, 4, 0x14000000u | (static_cast<u32>((target >> 12) & 0xfffff) << 5) | t8, true);
        store(at + 4, 4, 0x03800000u | (static_cast<u32>(target & 0xfff) << 10) | (t8 << 5) | t8, true);
        store(at + 8, 4, 0x16000000u | (static_cast<u32>((target >> 32) & 0xfffff) << 5) | t8, true);
        store(at + 12, 4, 0x03000000u | (static_cast<u32>((target >> 52) & 0xfff) << 10) | (t8 << 5) | t8, true);
        store(at + 16, 4, 0x4c000000u | (t8 << 5), true);
    }

    static u32 si20(u32 insn, i64 value)
    {
        return (insn & ~(0xfffffu << 5)) | ((static_cast<u32>(value) & 0xfffffu) << 5);
    }

    static u32 si12(u32 insn, u64 value)
    {
        return (insn & ~(0xfffu << 10)) | ((static_cast<u32>(value) & 0xfffu) << 10);
    }

    static i64 page_hi20(Address value, Address place)
    {
        return static_cast<i64>(((value + 0x800) & ~u64{0xfff}) - (place & ~u64{0xfff})) >> 12;
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        const i64 relative = static_cast<i64>(target - site.place);
        switch (site.type)
        {
            case rloongarch::abs32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<true>(site, static_cast<u32>(target));
                return Status::success();
            case rloongarch::abs64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, target, true);
                return Status::success();
            case rloongarch::pcrel32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 32))
                {
                    return overflow();
                }
                store32<true>(site, static_cast<u32>(relative));
                return Status::success();
            case rloongarch::pcrel64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, static_cast<u64>(relative), true);
                return Status::success();
            case rloongarch::add8:
            case rloongarch::add16:
            case rloongarch::add24:
            case rloongarch::add32:
            case rloongarch::add64:
            case rloongarch::sub8:
            case rloongarch::sub16:
            case rloongarch::sub24:
            case rloongarch::sub32:
            case rloongarch::sub64:
            {
                const bool add = site.type <= rloongarch::add64;
                const u32 index = add ? site.type - rloongarch::add8 : site.type - rloongarch::sub8;
                constexpr usize widths[5] = {1, 2, 3, 4, 8};
                const usize width = widths[index];
                if (auto status = need(site, width); !status)
                {
                    return status;
                }
                const u64 old = load(site.location, width, true);
                store(site.location, width, add ? old + target : old - target, true);
                return Status::success();
            }
            case rloongarch::add6:
            case rloongarch::sub6:
            {
                if (auto status = need(site, 1); !status)
                {
                    return status;
                }
                const u8 old = std::to_integer<u8>(site.location[0]);
                const u8 value = site.type == rloongarch::add6 ? static_cast<u8>(old + static_cast<u8>(target))
                                                               : static_cast<u8>(old - static_cast<u8>(target));
                site.location[0] = static_cast<std::byte>((old & 0xc0u) | (value & 0x3fu));
                return Status::success();
            }
            default:
                break;
        }
        if (auto status = need(site, site.type == rloongarch::call36 ? 8 : 4); !status)
        {
            return status;
        }
        const u32 insn = load32<true>(site);
        switch (site.type)
        {
            case rloongarch::b16:
                if (!fits_signed(relative, 18) || (relative & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, (insn & ~(0xffffu << 10)) | ((static_cast<u32>(relative >> 2) & 0xffffu) << 10));
                return Status::success();
            case rloongarch::b21:
            {
                if (!fits_signed(relative, 23) || (relative & 3) != 0)
                {
                    return overflow();
                }
                const u32 offs = static_cast<u32>(relative >> 2);
                store32<true>(
                    site,
                    (insn & ~((0xffffu << 10) | 0x1fu)) | ((offs & 0xffffu) << 10) | ((offs >> 16) & 0x1fu)
                );
                return Status::success();
            }
            case rloongarch::b26:
            {
                i64 value = relative;
                if (!fits_signed(value, 28) && site.undefined)
                {
                    auto stub = services.stub(site.symbol_value);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    value = static_cast<i64>(stub.value() + static_cast<u64>(site.addend) - site.place);
                }
                if (!fits_signed(value, 28) || (value & 3) != 0)
                {
                    return overflow();
                }
                const u32 offs = static_cast<u32>(value >> 2);
                store32<true>(site, (insn & 0xfc000000u) | ((offs & 0xffffu) << 10) | ((offs >> 16) & 0x3ffu));
                return Status::success();
            }
            case rloongarch::call36:
            {
                if (!fits_signed(relative, 38) || (relative & 3) != 0)
                {
                    return overflow();
                }
                const i64 high = (relative + 0x20000) >> 18;
                const i64 low = (relative - (high << 18)) >> 2;
                store32<true>(site, si20(insn, high));
                const u32 jirl = load32<true>(site, 4);
                store32<true>(site, (jirl & ~(0xffffu << 10)) | ((static_cast<u32>(low) & 0xffffu) << 10), 4);
                return Status::success();
            }
            case rloongarch::pcrel20_s2:
                if (!fits_signed(relative, 22) || (relative & 3) != 0)
                {
                    return overflow();
                }
                store32<true>(site, si20(insn, relative >> 2));
                return Status::success();
            case rloongarch::abs_hi20:
                store32<true>(site, si20(insn, static_cast<i64>(target >> 12)));
                return Status::success();
            case rloongarch::abs_lo12:
                store32<true>(site, si12(insn, target));
                return Status::success();
            case rloongarch::abs64_lo20:
                store32<true>(site, si20(insn, static_cast<i64>(target >> 32)));
                return Status::success();
            case rloongarch::abs64_hi12:
                store32<true>(site, si12(insn, target >> 52));
                return Status::success();
            case rloongarch::pcala_hi20:
            {
                const i64 pages = page_hi20(target, site.place);
                if (!fits_signed(pages, 20))
                {
                    return overflow();
                }
                store32<true>(site, si20(insn, pages));
                return Status::success();
            }
            case rloongarch::pcala_lo12:
                store32<true>(site, si12(insn, target));
                return Status::success();
            case rloongarch::got_pc_hi20:
            case rloongarch::got_pc_lo12:
            case rloongarch::got_hi20:
            case rloongarch::got_lo12:
            {
                auto slot = services.got(target);
                if (!slot)
                {
                    return slot.status();
                }
                if (site.type == rloongarch::got_pc_hi20)
                {
                    const i64 pages = page_hi20(slot.value(), site.place);
                    if (!fits_signed(pages, 20))
                    {
                        return overflow();
                    }
                    store32<true>(site, si20(insn, pages));
                }
                else if (site.type == rloongarch::got_hi20)
                {
                    store32<true>(site, si20(insn, static_cast<i64>(slot.value() >> 12)));
                }
                else
                {
                    store32<true>(site, si12(insn, slot.value()));
                }
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

// -- MIPS (o32 REL, n64 RELA; big-endian) ------------------------------------------
template <bool Elf64>
struct MipsRules
{
    static constexpr arch::Architecture architecture = Elf64 ? arch::Architecture::mips64 : arch::Architecture::mips;

    static constexpr bool may_use_stub(u32 type)
    {
        return type == rmips::abs26;
    }

    static constexpr bool uses_got(u32)
    {
        return false;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == rmips::none || type == rmips::jalr;
    }

    static i64 implicit_addend(u32 type, const std::byte* location, u64 room)
    {
        if (room < 4)
        {
            return 0;
        }
        const u32 insn = static_cast<u32>(load(location, 4, false));
        switch (type)
        {
            case rmips::abs26:
                return static_cast<i64>(u64{insn & 0x03ffffffu} << 2);
            case rmips::hi16:
                return static_cast<i64>(u64{insn & 0xffffu} << 16);
            case rmips::lo16:
                return sign_extend(insn & 0xffffu, 16);
            case rmips::pc16:
                return sign_extend(u64{insn & 0xffffu} << 2, 18);
            default:
                return sign_extend(insn, 32);
        }
    }

    static void write_stub(std::byte* at, Address target)
    {
        const u32 high = static_cast<u32>(((target + 0x8000) >> 16) & 0xffff);
        const u32 low = static_cast<u32>(target & 0xffff);
        store(at, 4, 0x3c190000u | high, false);                            // lui $t9, %hi
        store(at + 4, 4, (Elf64 ? 0x67390000u : 0x27390000u) | low, false); // (d)addiu $t9, $t9, %lo
        store(at + 8, 4, 0x03200008u, false);                               // jr $t9
        store(at + 12, 4, 0, false);                                        // nop
    }

    static bool same_region(Address target, Address place)
    {
        return (target & ~Address{0x0fffffff}) == ((place + 4) & ~Address{0x0fffffff});
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        switch (site.type)
        {
            case rmips::abs32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<false>(site, static_cast<u32>(target));
                return Status::success();
            case rmips::abs64:
                if (auto status = need(site, 8); !status)
                {
                    return status;
                }
                store(site.location, 8, target, false);
                return Status::success();
            default:
                break;
        }
        if (auto status = need(site, 4); !status)
        {
            return status;
        }
        const u32 insn = load32<false>(site);
        switch (site.type)
        {
            case rmips::abs26:
            {
                Address destination = target;
                if (!same_region(destination, site.place) && site.undefined)
                {
                    auto stub = services.stub(target);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    destination = stub.value();
                }
                if (!same_region(destination, site.place) || (destination & 3) != 0)
                {
                    return overflow();
                }
                store32<false>(site, (insn & 0xfc000000u) | (static_cast<u32>(destination >> 2) & 0x03ffffffu));
                return Status::success();
            }
            case rmips::hi16:
                store32<false>(site, (insn & 0xffff0000u) | static_cast<u32>(((target + 0x8000) >> 16) & 0xffff));
                return Status::success();
            case rmips::lo16:
                store32<false>(site, (insn & 0xffff0000u) | static_cast<u32>(target & 0xffff));
                return Status::success();
            case rmips::higher:
                store32<false>(
                    site,
                    (insn & 0xffff0000u) | static_cast<u32>(((target + 0x80008000ull) >> 32) & 0xffff)
                );
                return Status::success();
            case rmips::highest:
                store32<false>(
                    site,
                    (insn & 0xffff0000u) | static_cast<u32>(((target + 0x800080008000ull) >> 48) & 0xffff)
                );
                return Status::success();
            case rmips::pc16:
            {
                const i64 relative = detail::pcrel<Elf64>(target, site.place + 4);
                if (!fits_signed(relative, 18) || (relative & 3) != 0)
                {
                    return overflow();
                }
                store32<false>(site, (insn & 0xffff0000u) | (static_cast<u32>(relative >> 2) & 0xffffu));
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

template <>
struct Rules<arch::Architecture::mips> : MipsRules<false>
{
};

template <>
struct Rules<arch::Architecture::mips64> : MipsRules<true>
{
};

// -- PowerPC (RELA, 32-bit big-endian) ---------------------------------------------
template <>
struct Rules<arch::Architecture::ppc>
{
    static constexpr bool may_use_stub(u32 type)
    {
        return type == rppc::rel24 || type == rppc::pltrel24;
    }

    static constexpr bool uses_got(u32)
    {
        return false;
    }

    static constexpr bool ignored(u32 type)
    {
        return type == rppc::none;
    }

    static i64 implicit_addend(u32, const std::byte*, u64)
    {
        return 0;
    }

    static void write_stub(std::byte* at, Address target)
    {
        const u32 high = static_cast<u32>(((target + 0x8000) >> 16) & 0xffff);
        store(at, 4, 0x3d800000u | high, false);                                  // lis r12, %ha
        store(at + 4, 4, 0x398c0000u | static_cast<u32>(target & 0xffff), false); // addi r12, r12, %lo
        store(at + 8, 4, 0x7d8903a6u, false);                                     // mtctr r12
        store(at + 12, 4, 0x4e800420u, false);                                    // bctr
    }

    template <typename Services>
    static Status apply(Site& site, [[maybe_unused]] Services& services)
    {
        using namespace detail;
        const Address target = site.symbol_value + static_cast<u64>(site.addend);
        const i64 relative = pcrel<false>(target, site.place);
        switch (site.type)
        {
            case rppc::addr32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<false>(site, static_cast<u32>(target));
                return Status::success();
            case rppc::rel32:
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                store32<false>(site, static_cast<u32>(relative));
                return Status::success();
            case rppc::addr16:
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                if (!fits_signed(sign_extend(target, 32), 16))
                {
                    return overflow();
                }
                store(site.location, 2, target, false);
                return Status::success();
            case rppc::addr16_lo:
            case rppc::rel16_lo:
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                store(site.location, 2, site.type == rppc::addr16_lo ? target : static_cast<u64>(relative), false);
                return Status::success();
            case rppc::addr16_hi:
            case rppc::rel16_hi:
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                store(
                    site.location,
                    2,
                    (site.type == rppc::addr16_hi ? target : static_cast<u64>(relative)) >> 16,
                    false
                );
                return Status::success();
            case rppc::addr16_ha:
            case rppc::rel16_ha:
                if (auto status = need(site, 2); !status)
                {
                    return status;
                }
                store(
                    site.location,
                    2,
                    ((site.type == rppc::addr16_ha ? target : static_cast<u64>(relative)) + 0x8000) >> 16,
                    false
                );
                return Status::success();
            case rppc::rel24:
            case rppc::pltrel24:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (site.type == rppc::pltrel24 && site.addend != 0)
                {
                    return unsupported();
                }
                const u32 insn = load32<false>(site);
                i64 value = relative;
                if (!fits_signed(value, 26) && site.undefined)
                {
                    auto stub = services.stub(site.symbol_value);
                    if (!stub)
                    {
                        return stub.status();
                    }
                    value = pcrel<false>(stub.value() + static_cast<u64>(site.addend), site.place);
                }
                if (!fits_signed(value, 26) || (value & 3) != 0)
                {
                    return overflow();
                }
                store32<false>(site, (insn & ~0x03fffffcu) | (static_cast<u32>(value) & 0x03fffffcu));
                return Status::success();
            }
            case rppc::rel14:
            {
                if (auto status = need(site, 4); !status)
                {
                    return status;
                }
                if (!fits_signed(relative, 16) || (relative & 3) != 0)
                {
                    return overflow();
                }
                const u32 insn = load32<false>(site);
                store32<false>(site, (insn & ~0xfffcu) | (static_cast<u32>(relative) & 0xfffcu));
                return Status::success();
            }
            default:
                return unsupported();
        }
    }
};

// ---------------------------------------------------------------------------
// The generic pass over every relocation section that targets a loaded section.

template <arch::Architecture A>
class Relocator final
{
public:
    using P = Profile<A>;

    // Kernel instances live in static storage (the scratch tables are a few
    // KiB); reset() binds one load before populate() and relocate().
    void reset(const Object<A>& object, const Layout& layout, std::span<std::byte> image, Address base)
    {
        object_ = &object;
        layout_ = &layout;
        image_ = image;
        base_ = base;
        stubs_used_ = 0;
        got_used_ = 0;
        imports_used_ = 0;
        pending_count_ = 0;
    }

    // Copy the PROGBITS bytes and zero everything else (NOBITS, padding).
    void populate()
    {
        for (auto& byte : image_)
        {
            byte = std::byte{0};
        }
        for (usize i = 1; i < object_->section_count(); ++i)
        {
            if (!layout_->loaded(i))
            {
                continue;
            }
            const auto header = object_->section(i);
            if (header.type == sht_nobits)
            {
                continue;
            }
            const auto* source = object_->file().data() + header.offset;
            auto* destination = image_.data() + layout_->offsets[i];
            for (u64 b = 0; b < header.size; ++b)
            {
                destination[b] = source[b];
            }
        }
    }

    template <SymbolResolver R>
    Status relocate(R& resolver, RelocationStats& stats)
    {
        stats = {};
        stubs_used_ = 0;
        got_used_ = 0;
        imports_used_ = 0;
        for (usize i = 1; i < object_->section_count(); ++i)
        {
            const auto header = object_->section(i);
            if (header.type != sht_rel && header.type != sht_rela)
            {
                continue;
            }
            if (!layout_->loaded(header.info))
            {
                continue;
            }
            section_ = header;
            target_index_ = header.info;
            target_ = object_->section(header.info);
            pending_count_ = 0;
            const auto count = object_->relocation_count(header);
            for (usize r = 0; r < count; ++r)
            {
                if (auto status = apply_one(object_->relocation(header, r), resolver, stats); !status)
                {
                    return status;
                }
            }
            if (pending_count_ != 0)
            {
                return Status::exec_format("module MIPS HI16 relocation has no matching LO16");
            }
        }
        stats.stubs = stubs_used_;
        stats.got = got_used_;
        return Status::success();
    }

    Result<Address> stub(Address target)
    {
        if constexpr (P::stub_bytes == 0)
        {
            static_cast<void>(target);
            return Status::unsupported("profile has no branch stubs");
        }
        else
        {
            for (usize i = 0; i < stubs_used_; ++i)
            {
                if (stub_targets_[i] == target)
                {
                    return base_ + layout_->stub_offset + i * P::stub_bytes;
                }
            }
            if (stubs_used_ >= layout_->stub_capacity)
            {
                return Status::overflow("module branch stub area is exhausted");
            }
            const usize offset = layout_->stub_offset + stubs_used_ * P::stub_bytes;
            Rules<A>::write_stub(image_.data() + offset, target);
            stub_targets_[stubs_used_++] = target;
            return base_ + offset;
        }
    }

    Result<Address> got(Address value)
    {
        constexpr usize slot_bytes = P::elf64 ? 8 : 4;
        for (usize i = 0; i < got_used_; ++i)
        {
            if (got_values_[i] == value)
            {
                return base_ + layout_->got_offset + i * slot_bytes;
            }
        }
        if (got_used_ >= layout_->got_capacity)
        {
            return Status::overflow("module GOT area is exhausted");
        }
        const usize offset = layout_->got_offset + got_used_ * slot_bytes;
        store(image_.data() + offset, slot_bytes, value, P::little);
        got_values_[got_used_++] = value;
        return base_ + offset;
    }

    Result<i64> pcrel_hi(Address place)
    {
        // Scan the current section for the HI20 site the LO12 label names.
        const auto count = object_->relocation_count(section_);
        for (usize r = 0; r < count; ++r)
        {
            const auto entry = object_->relocation(section_, r);
            if (base_ + layout_->offsets[target_index_] + entry.offset != place)
            {
                continue;
            }
            if (entry.type != rriscv::pcrel_hi20 && entry.type != rriscv::got_hi20)
            {
                continue;
            }
            NullResolver none{};
            auto value = symbol_value(entry.symbol, none, false);
            if (!value)
            {
                return value.status();
            }
            if (entry.type == rriscv::got_hi20)
            {
                auto slot = got(value.value());
                if (!slot)
                {
                    return slot.status();
                }
                return detail::pcrel<P::elf64>(slot.value() + static_cast<u64>(entry.addend), place);
            }
            return detail::pcrel<P::elf64>(value.value() + static_cast<u64>(entry.addend), place);
        }
        return Status::exec_format("module PCREL_LO12 relocation has no HI20 site");
    }

private:
    // Imports a LO12 pairing scan needs were resolved when the HI20 site was
    // applied (sites precede their LO12 users); this resolver re-resolves them.
    struct NullResolver
    {
        Result<Address> resolve(std::string_view, bool)
        {
            return Status::not_found("unresolved import in PCREL pairing");
        }
    };

    // `resolving` is false for the pairing scan: it only reads imports the
    // relocation pass already resolved.
    template <typename R>
    Result<Address> symbol_value(u32 index, R& resolver, bool resolving = true)
    {
        if (index >= object_->symbol_count())
        {
            return Status::exec_format("module relocation names an invalid symbol");
        }
        const auto symbol = object_->symbol(index);
        if (symbol.type() == stt_tls)
        {
            return Status::unsupported("module thread-local symbol");
        }
        if (symbol.section == shn_undef)
        {
            if (index == 0)
            {
                return Address{0};
            }
            for (usize i = 0; i < imports_used_; ++i)
            {
                if (import_symbols_[i] == index)
                {
                    return import_values_[i];
                }
            }
            if (!resolving)
            {
                return Status::not_found("module import was not resolved before its PCREL pairing");
            }
            {
                const auto name = object_->symbol_name(symbol);
                if (name.empty())
                {
                    return Status::exec_format("module undefined symbol has no name");
                }
                auto resolved = resolver.resolve(name, symbol.binding() == stb_weak);
                if (!resolved)
                {
                    return resolved.status();
                }
                if (imports_used_ >= import_symbols_.size())
                {
                    return Status::overflow("module imports more symbols than the loader bound");
                }
                import_symbols_[imports_used_] = index;
                import_values_[imports_used_++] = resolved.value();
                return resolved.value();
            }
        }
        if (symbol.section == shn_abs)
        {
            return symbol.value;
        }
        if (symbol.section == shn_common)
        {
            return Status::unsupported("module common symbols are not supported; build with -fno-common");
        }
        if (symbol.section >= shn_loreserve)
        {
            return Status::exec_format("module symbol section index is reserved");
        }
        if (!layout_->loaded(symbol.section))
        {
            return Status::exec_format("module relocation refers to a section that is not loaded");
        }
        return base_ + layout_->offsets[symbol.section] + symbol.value;
    }

    template <SymbolResolver R>
    Status apply_one(const RelocationEntry& entry, R& resolver, RelocationStats& stats)
    {
        if (Rules<A>::ignored(entry.type))
        {
            return Status::success();
        }
        if constexpr (A == arch::Architecture::mips64)
        {
            if (entry.type2 != rmips::none || entry.type3 != rmips::none)
            {
                return Status::unsupported("module MIPS64 composite relocation is not supported");
            }
        }
        if (entry.offset >= target_.size)
        {
            return Status::exec_format("module relocation offset exceeds its section");
        }
        const usize imports_before = imports_used_;
        auto value = symbol_value(entry.symbol, resolver);
        if (!value)
        {
            return value.status();
        }
        if (imports_used_ != imports_before)
        {
            ++stats.imports;
        }
        Site site{};
        site.location = image_.data() + layout_->offsets[target_index_] + entry.offset;
        site.room = target_.size - entry.offset;
        site.place = base_ + layout_->offsets[target_index_] + entry.offset;
        site.symbol_value = value.value();
        site.undefined = object_->symbol(entry.symbol).section == shn_undef;
        site.symbol = entry.symbol;
        site.type = entry.type;
        if constexpr (P::form == RelocationForm::rela)
        {
            site.addend = entry.addend;
        }
        else
        {
            site.addend = Rules<A>::implicit_addend(entry.type, site.location, site.room);
        }
        if (target_.type == sht_nobits)
        {
            return Status::exec_format("module relocation targets a NOBITS section");
        }
        if constexpr (A == arch::Architecture::mips)
        {
            // o32 REL: a HI16's addend combines with the next LO16 of the same symbol.
            if (entry.type == rmips::hi16)
            {
                if (pending_count_ >= max_pending_hi16)
                {
                    return Status::overflow("module has too many unpaired MIPS HI16 relocations");
                }
                pending_[pending_count_++] = site;
                ++stats.applied;
                return Status::success();
            }
            if (entry.type == rmips::lo16)
            {
                usize kept = 0;
                for (usize i = 0; i < pending_count_; ++i)
                {
                    auto pending = pending_[i];
                    if (pending.symbol != site.symbol)
                    {
                        pending_[kept++] = pending;
                        continue;
                    }
                    pending.addend = pending.addend + site.addend;
                    if (auto status = Rules<A>::apply(pending, *this); !status)
                    {
                        return status;
                    }
                }
                pending_count_ = kept;
            }
        }
        if (auto status = Rules<A>::apply(site, *this); !status)
        {
            return status;
        }
        ++stats.applied;
        return Status::success();
    }

    const Object<A>* object_{nullptr};
    const Layout* layout_{nullptr};
    std::span<std::byte> image_{};
    Address base_{0};
    SectionHeader section_{};
    SectionHeader target_{};
    usize target_index_{0};
    std::array<Address, max_stub_slots> stub_targets_{};
    usize stubs_used_{0};
    std::array<Address, max_got_slots> got_values_{};
    usize got_used_{0};
    std::array<u32, 512> import_symbols_{};
    std::array<Address, 512> import_values_{};
    usize imports_used_{0};
    std::array<Site, max_pending_hi16> pending_{};
    usize pending_count_{0};
};

// Reads one target-sized address from relocated image bytes.
template <arch::Architecture A>
[[nodiscard]] Address read_address(std::span<const std::byte> image, usize offset)
{
    constexpr usize width = Profile<A>::elf64 ? 8 : 4;
    if (offset > image.size() || width > image.size() - offset)
    {
        return 0;
    }
    return load(image.data() + offset, width, Profile<A>::little);
}

} // namespace ok::module_elf
