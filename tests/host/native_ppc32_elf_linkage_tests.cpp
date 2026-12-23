// scope=model: the PPC e500v2 ELF admission's linkage roles. A dynamic
// executable (Linux only) may be ET_DYN and carry PT_INTERP/PT_DYNAMIC and
// SHT_DYNAMIC; an interpreter is an ET_DYN shared object (SYSV or Linux
// OSABI, EF_PPC_RELOCATABLE_LIB allowed) without PT_INTERP. Static images
// keep every earlier refusal. Also the struct-return attribute. Metadata parsing only.
#include <ok/user/native_ppc32_elf_admission.hpp>

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace ok;
namespace A = ok::user::ppc32_elf_admission;
using Bytes = std::vector<std::byte>;
static unsigned checks;

static void check(bool pass, const char* label)
{
    ++checks;
    if (!pass)
    {
        std::fprintf(stderr, "FAIL %s at check %u\n", label, checks);
        std::exit(1);
    }
}

static void put(Bytes& b, usize at, u32 value, usize width)
{
    for (usize i = 0; i < width; ++i)
    {
        b.at(at + i) = std::byte((value >> ((width - 1 - i) * 8)) & 255);
    }
}

// ELF header, two program headers (PT_LOAD and one variable record) and a
// two-entry section table (null plus one variable section), no attributes.
static Bytes image(u8 osabi, u16 type, u32 flags, u32 second, u32 section)
{
    Bytes b(512);
    put(b, 0, 0x7f454c46, 4);
    put(b, 4, 1, 1);
    put(b, 5, 2, 1);
    put(b, 6, 1, 1);
    put(b, 7, osabi, 1);
    put(b, 16, type, 2);
    put(b, 18, 20, 2);
    put(b, 20, 1, 4);
    put(b, 28, 52, 4);
    put(b, 32, 256, 4);
    put(b, 36, flags, 4);
    put(b, 40, 52, 2);
    put(b, 42, 32, 2);
    put(b, 44, 2, 2);
    put(b, 46, 40, 2);
    put(b, 48, 3, 2);
    put(b, 50, 2, 2);
    put(b, 52, 1, 4);
    put(b, 56, 0, 4);
    put(b, 68, 512, 4);
    put(b, 72, 512, 4);
    put(b, 84, second, 4);
    put(b, 88, 200, 4);
    put(b, 100, 8, 4);
    put(b, 104, 8, 4);
    put(b, 296 + 4, section, 4);
    put(b, 296 + 16, 200, 4);
    put(b, 296 + 20, 8, 4);
    put(b, 336 + 4, 3, 4);
    put(b, 336 + 16, 208, 4);
    put(b, 336 + 20, 8, 4); // SHT_STRTAB names
    return b;
}

static A::Error admit(const Bytes& b, A::Personality personality, A::Linkage linkage)
{
    return A::admit(b, b.size(), personality, A::RuntimeProfile::e500v2_scalar_soft_float, linkage).error;
}

// A .gnu.attributes payload: format 'A', one "gnu" vendor, one file record.
static Bytes attributes(std::initializer_list<u8> pairs)
{
    const u32 file = 1 + 4 + static_cast<u32>(pairs.size()), vendor = 4 + 4 + file;
    Bytes b(1 + vendor);
    b[0] = std::byte{'A'};
    put(b, 1, vendor, 4);
    b[5] = std::byte{'g'};
    b[6] = std::byte{'n'};
    b[7] = std::byte{'u'};
    b[8] = std::byte{0};
    b[9] = std::byte{1};
    put(b, 10, file, 4);
    usize at = 14;
    for (u8 value : pairs)
    {
        b[at++] = std::byte{value};
    }
    return b;
}

static void struct_return()
{
    using A::detail::attributes;
    check(attributes(::attributes({4, 10})).ok(), "soft-float FP ABI record");
    check(attributes(::attributes({4, 10, 12, 1})).ok(), "struct return in r3/r4 is admitted");
    check(attributes(::attributes({4, 10, 12, 2})).ok(), "struct return in memory is admitted");
    check(attributes(::attributes({4, 10, 12, 3})).error == A::Error::unknown_attribute, "unknown struct return value");
    check(attributes(::attributes({12, 1, 12, 1})).error == A::Error::duplicate_attribute, "duplicate struct return");
    check(attributes(::attributes({4, 1})).error == A::Error::unsupported_fp_abi, "hard-float still refused");
    check(attributes(::attributes({6, 1})).error == A::Error::unknown_attribute, "other tags still unknown");
}

int main()
{
    struct_return();
    using L = A::Linkage;
    const auto linux_user = A::Personality::linux_user, native = A::Personality::native_os;
    check(admit(image(3, 2, 0, 4, 1), linux_user, L::static_executable) == A::Error::none, "static baseline");
    check(
        admit(image(3, 3, 0, 3, 6), linux_user, L::dynamic_executable) == A::Error::none,
        "Linux PIE with PT_INTERP and SHT_DYNAMIC admitted"
    );
    check(
        admit(image(3, 2, 0, 2, 6), linux_user, L::dynamic_executable) == A::Error::none,
        "Linux ET_EXEC with PT_DYNAMIC admitted"
    );
    check(
        admit(image(0, 3, 0x8000, 2, 6), linux_user, L::interpreter) == A::Error::none,
        "SYSV relocatable-lib interpreter admitted"
    );
    check(
        admit(image(3, 3, 0, 2, 6), linux_user, L::interpreter) == A::Error::none,
        "Linux OSABI interpreter admitted"
    );
    check(
        admit(image(0, 3, 0x8000, 3, 6), linux_user, L::interpreter) == A::Error::dynamic_image,
        "nested interpreter rejected"
    );
    check(
        admit(image(0, 2, 0, 2, 6), linux_user, L::interpreter) == A::Error::unsupported_type,
        "ET_EXEC interpreter rejected"
    );
    check(
        admit(image(0, 3, 0x8000, 3, 6), linux_user, L::dynamic_executable) == A::Error::unsupported_osabi,
        "dynamic executable keeps the Linux OSABI"
    );
    check(
        admit(image(3, 3, 0x8000, 3, 6), linux_user, L::dynamic_executable) == A::Error::unsupported_flags,
        "relocatable-lib flag only on an interpreter"
    );
    check(
        admit(image(0, 3, 0, 3, 6), native, L::dynamic_executable) == A::Error::unsupported_personality,
        "native personality has no dynamic role"
    );
    check(
        admit(image(3, 3, 0, 4, 1), linux_user, L::static_executable) == A::Error::unsupported_type,
        "static role still rejects ET_DYN"
    );
    check(
        admit(image(3, 2, 0, 3, 1), linux_user, L::static_executable) == A::Error::dynamic_image,
        "static role still rejects PT_INTERP"
    );
    check(
        admit(image(3, 2, 0, 4, 6), linux_user, L::static_executable) == A::Error::dynamic_image,
        "static role still rejects SHT_DYNAMIC"
    );
    check(
        admit(image(0, 3, 0x4000, 2, 6), linux_user, L::interpreter) == A::Error::unsupported_flags,
        "other interpreter flags rejected"
    );
    std::printf("PASS model PPC ELF linkage roles checks=%u\n", checks);
}
