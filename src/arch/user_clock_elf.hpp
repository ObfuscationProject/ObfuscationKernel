#pragma once

#include "ok/abi/linux_auxv.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/types.hpp"
#include "user_clock.hpp"

namespace ok::arch::vclock
{
extern "C" int ok_clock64(unsigned, u64*);
extern "C" int ok_clock32(unsigned, u32*);
extern "C" void ok_clock_end();

struct Symbols
{
    u16 machine;
    const char* clock;
    const char* version;
    const char* legacy{};
    u32 flags{};
};

constexpr Symbols symbols(Architecture arch)
{
    constexpr auto normal = "__vdso_clock_gettime";
    constexpr auto wide = "__vdso_clock_gettime64";
    constexpr auto version = "LINUX_2.6";
    switch (arch)
    {
        case Architecture::i386:
            return {3, wide, version, normal};
        case Architecture::x86_64:
            return {62, normal, version};
        case Architecture::aarch64:
            return {183, "__kernel_clock_gettime", "LINUX_2.6.39"};
        case Architecture::arm32:
            return {40, wide, version, normal, 0x05000000};
        case Architecture::rv64:
        case Architecture::rv32:
            return {243, normal, "LINUX_4.15", nullptr, 5};
        case Architecture::loongarch64:
            return {258, normal, "LINUX_5.10", nullptr, 0x43};
        case Architecture::mips:
            return {8, wide, version, normal, 0x70001000};
        case Architecture::mips64:
            return {8, normal, version, nullptr, 0x80000000};
        case Architecture::ppc:
            return {20, "__kernel_clock_gettime64", "LINUX_2.6.15", "__kernel_clock_gettime"};
    }
    return {};
}

constexpr usize text_offset = 768;

constexpr u32 elf_hash(const char* s)
{
    u32 value = 0;
    while (*s)
    {
        value = (value << 4) + *s++;
        const auto upper = value & 0xf0000000;
        value = (value ^ (upper >> 24)) & ~upper;
    }
    return value;
}

// Native byte order. The SysV hash has one bucket and one chain of at
// most two symbols. All dynamic pointers are relative to the RX load.
template <usize word = sizeof(uptr), bool big = __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__>
inline bool image(u8* page, Architecture arch, const u8* code, usize length, usize legacy)
{
    const auto names = symbols(arch);
    if (!names.machine || !length || length > execution::page_size - text_offset
        || (names.legacy && (!legacy || legacy >= length)))
    {
        return false;
    }
    bulk::fill(page, 0, execution::page_size);
    static_assert(word == 4 || word == 8);
    constexpr bool wide = word == 8;
    constexpr usize header = wide ? 64 : 52, ph = wide ? 56 : 32, sym = wide ? 24 : 16;
    constexpr usize dynamic = 192, hash = 384, symbols = 416, strings = 496, versions = 624, definition = 640;
    const usize count = names.legacy ? 3 : 2;
    auto put = [&](usize offset, u64 value, usize bytes = word)
    {
        for (usize i = 0; i < bytes; ++i)
        {
            page[offset + (big ? bytes - 1 - i : i)] = static_cast<u8>(value >> (8 * i));
        }
    };
    usize cursor = 1;
    const auto string = [&](const char* text)
    {
        const auto index = cursor;
        do
        {
            page[strings + cursor++] = *text;
        } while (*text++);
        return index;
    };
    const auto soname = string("linux-vdso.so.1");
    const auto version = string(names.version);
    page[0] = 0x7f;
    page[1] = 'E';
    page[2] = 'L';
    page[3] = 'F';
    page[4] = wide ? 2 : 1;
    page[5] = big ? 2 : 1;
    page[6] = 1;
    put(16, 3, 2);
    put(18, names.machine, 2);
    put(20, 1, 4);
    if (arch == Architecture::i386)
    {
        constexpr auto entry = abi::linux_user::i386_sysinfo_offset;
        static_assert(definition + 28 <= entry && entry + 3 <= text_offset);
        put(24, entry);
        page[entry] = 0xcd; // int $0x80
        page[entry + 1] = 0x80;
        page[entry + 2] = 0xc3; // ret

        using namespace abi::linux_user;
        using I386 = Codec<Profile::i386>;
        static_assert(
            entry + 3 <= i386_sigreturn_offset && i386_sigreturn_offset + 8 <= i386_rt_sigreturn_offset
            && i386_rt_sigreturn_offset + 7 <= text_offset
        );
        // Legacy sigreturn consumes the signal argument before the trap.
        const auto restore = [&](usize at, Operation op)
        {
            page[at] = 0xb8; // mov imm32, %eax
            put(at + 1, *I386::syscall_number(op), 4);
            page[at + 5] = 0xcd;
            page[at + 6] = 0x80;
        };
        page[i386_sigreturn_offset] = 0x58; // pop %eax
        restore(i386_sigreturn_offset + 1, Operation::sigreturn);
        restore(i386_rt_sigreturn_offset, Operation::rt_sigreturn);
    }
    put(24 + word, header);
    put(header - 16, names.flags, 4);
    put(header - 12, header, 2);
    put(header - 10, ph, 2);
    put(header - 8, 2, 2);
    const auto program = [&](usize at, u32 type, usize start, usize size, u32 flags, usize alignment)
    {
        put(at, type, 4);
        put(at + (wide ? 4 : 24), flags, 4);
        put(at + word, start);
        put(at + word * 2, start);
        put(at + word * 4, size);
        put(at + word * 5, size);
        put(at + ph - word, alignment);
    };
    program(header, 1, 0, execution::page_size, 5, execution::page_size);
    program(header + ph, 2, dynamic, 20 * word, 4, word);
    put(hash, 1, 4);
    put(hash + 4, count, 4);
    put(hash + 8, 1, 4);
    if (names.legacy)
    {
        put(hash + 16, 2, 4);
    }
    const auto function = [&](usize index, const char* name, usize offset, usize size)
    {
        const auto at = symbols + sym * index;
        put(at, string(name), 4);
        page[at + (wide ? 4 : 12)] = 0x12;
        put(at + (wide ? 6 : 14), 1, 2);
        put(at + word, text_offset + offset);
        put(at + 2 * word, size);
        put(versions + index * 2, 2, 2);
    };
    function(1, names.clock, 0, names.legacy ? legacy : length);
    if (names.legacy)
    {
        function(2, names.legacy, legacy, length - legacy);
    }
    put(definition, 1, 2);
    put(definition + 4, 2, 2);
    put(definition + 6, 1, 2);
    put(definition + 8, elf_hash(names.version), 4);
    put(definition + 12, 20, 4);
    put(definition + 20, version, 4);
    usize next = dynamic;
    const auto tag = [&](u32 key, usize value)
    {
        put(next, key);
        put(next + word, value);
        next += 2 * word;
    };
    tag(4, hash);
    tag(5, strings);
    tag(6, symbols);
    tag(10, cursor);
    tag(11, sym);
    tag(14, soname);
    tag(0x6ffffff0, versions);
    tag(0x6ffffffc, definition);
    tag(0x6ffffffd, 1);
    bulk::copy(page + text_offset, code, length);
    return true;
}

inline bool build(u8* page, Architecture arch)
{
    const uptr first = reinterpret_cast<uptr>(ok_clock64);
    const uptr end = reinterpret_cast<uptr>(ok_clock_end);
    uptr legacy = 0;
#if __SIZEOF_POINTER__ == 4 && !defined(OK_ARCH_TARGET_RV32)
    legacy = reinterpret_cast<uptr>(ok_clock32) - first;
#endif
    return image(page, arch, reinterpret_cast<const u8*>(first), end - first, legacy);
}

} // namespace ok::arch::vclock
