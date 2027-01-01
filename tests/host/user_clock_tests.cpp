#include "../../src/arch/clock_counter.hpp"
#include "../../src/arch/user_clock_elf.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

#if defined(__linux__) && defined(__x86_64__) && !defined(OK_CLOCK_SANITIZER)
#include <new>

#include <sys/mman.h>

#include <elf.h>
#endif

using namespace ok;
namespace vc = arch::vclock;

static void conversion()
{
    vc::Data page{};
    u64 result[2]{};
    page.base(~u64{4}, 10);
    auto sample = [] { return 8; };
    assert(vc::read<false>(page, 1, result, sample) == 0 && result[0] == 1 && result[1] == 300000000);
    assert(vc::read<false>(page, 0, result, sample) == -38);
    page.set_wall({100, 50000000}, 1200000000);
    assert(vc::read<false>(page, 0, result, sample) == 0 && result[0] == 100 && result[1] == 150000000);
    assert(
        vc::read<false>(
            page,
            0,
            result,
            [&]
            {
                page.set_wall({50, 0}, 1000000000);
                return sample();
            }
        )
        == -38
    );
    assert(result[0] == 100 && result[1] == 150000000);
    assert(vc::read<false>(page, 0, result, sample) == 0 && result[0] == 50 && result[1] == 300000000);
    assert(vc::read<false>(page, 2, result, sample) == -38);
    page.update([&] { assert(vc::read<false>(page, 1, result, sample) == -38); });
    page.base(20, 10);
    assert(vc::read<false>(page, 1, result, sample) == -38);
    page.base(0, 1);
    assert(vc::read<false>(page, 1, result, [] { return 18446744074ULL; }) == -38);
    page.base(0xffffffffu, 3, 333333333, 1);
    assert(vc::read<true>(page, 1, result, [] { return 1; }) == 0 && result[0] == 1 && result[1] == 0);
    assert(vc::read<true>(page, 1, result, [] { return 0x7fffffff; }) == -38);
    page.set_wall({0x80000000LL, 0}, 0);
    u32 small[2]{};
    assert(vc::read<true>(page, 0, small, sample) == -38);
    for (const u64 hz : {1193182u, 62500000u, 400000000u, 4294967295u})
    {
        arch::detail::CounterClock clock;
        assert(clock.initialize(hz, 0));
        page.base(0, hz);
        for (u64 counter = 1; counter < (u64{1} << 54); counter = counter * 2 + 1)
        {
            auto expected = clock.sample(counter);
            auto now = [=] { return counter; };
            assert((vc::read<false, false>(page, 1, result, now) == 0));
            assert(
                expected && result[0] == expected.value() / 1000000000 && result[1] == expected.value() % 1000000000
            );
        }
    }
    page.disable();
    assert(vc::read<false>(page, 1, result, sample) == -38);
}

static void layout()
{
    constexpr usize size = arch::execution::page_size;
    assert(!vc::overlaps(vc::code_address - size, size));
    assert(vc::overlaps(vc::code_address - size, size + 1));
    assert(vc::overlaps(vc::data_address + size - 1, 2));
    assert(!vc::overlaps(vc::data_address + size, size));
    using A = arch::Architecture;
    alignas(16) u8 page[size]{};
    constexpr u8 code[]{1, 2, 3, 4};
    auto check = [&]<usize word, bool big>(A arch, u16 machine)
    {
        assert((vc::image<word, big>(page, arch, code, 4, 2)));
        auto get = [&](usize offset, usize bytes = word)
        {
            u64 value = 0;
            for (usize i = 0; i < bytes; ++i)
            {
                value = value * 256 + page[offset + (big ? i : bytes - 1 - i)];
            }
            return value;
        };
        assert(page[4] == word / 4 && page[5] == 1 + big && get(18, 2) == machine);
        const auto ph = get(24 + word);
        assert(ph == (word == 8 ? 64 : 52) && get(ph, 4) == 1);
        const auto second = ph + get(ph - 10, 2);
        assert(get(second, 4) == 2);
        const auto dynamic = get(second + word);
        auto table = [&](u32 key)
        {
            for (usize at = dynamic; at + 2 * word <= size && get(at); at += 2 * word)
            {
                if (get(at) == key)
                {
                    return get(at + word);
                }
            }
            assert(false);
        };
        const auto entry = table(6) + table(11);
        assert(get(entry + word) == vc::text_offset);
        assert(!std::strcmp(reinterpret_cast<const char*>(page + table(5) + get(entry, 4)), vc::symbols(arch).clock));
        if (vc::symbols(arch).legacy)
        {
            assert(get(entry + table(11) + word) == vc::text_offset + 2);
        }
        if (arch == A::i386)
        {
            const auto at = get(24);
            assert(at == abi::linux_user::i386_sysinfo_offset);
            const auto legacy = abi::linux_user::i386_sigreturn_offset;
            const auto realtime = abi::linux_user::i386_rt_sigreturn_offset;
            assert(page[legacy] == 0x58 && page[legacy + 1] == 0xb8 && get(legacy + 2, 4) == 119);
            assert(page[realtime] == 0xb8 && get(realtime + 1, 4) == 173);
            assert(page[at] == 0xcd && page[at + 1] == 0x80 && page[at + 2] == 0xc3);
        }
        assert(std::memcmp(page + vc::text_offset, code, 4) == 0);
        assert((!vc::image<word, big>(page, arch, code, size, 2)));
    };
    check.operator()<4, false>(A::i386, 3);
    check.operator()<8, false>(A::x86_64, 62);
    check.operator()<8, false>(A::aarch64, 183);
    check.operator()<4, false>(A::arm32, 40);
    check.operator()<8, false>(A::rv64, 243);
    check.operator()<4, false>(A::rv32, 243);
    check.operator()<8, false>(A::loongarch64, 258);
    check.operator()<4, true>(A::mips, 8);
    check.operator()<8, true>(A::mips64, 8);
    check.operator()<4, true>(A::ppc, 20);
    assert(!vc::image(page, A::arm32, code, 4, 0));
    assert(std::strcmp(vc::symbols(A::arm32).legacy, "__vdso_clock_gettime") == 0);
    assert(std::strcmp(vc::symbols(A::mips).clock, "__vdso_clock_gettime64") == 0);
    assert(std::strcmp(vc::symbols(A::aarch64).clock, "__kernel_clock_gettime") == 0);
    assert(std::strcmp(vc::symbols(A::loongarch64).version, "LINUX_5.10") == 0);
}

#if defined(MAP_FIXED_NOREPLACE) && !defined(OK_CLOCK_SANITIZER) && defined(__x86_64__)
static void execute_image()
{
    constexpr auto size = arch::execution::page_size;
    auto* base = static_cast<u8*>(mmap(
        reinterpret_cast<void*>(vc::code_address),
        size * 2,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
        -1,
        0
    ));
    assert(reinterpret_cast<uptr>(base) == vc::code_address);
    assert(vc::build(base, arch::Architecture::x86_64));
    auto* data = ::new (base + size) vc::Data{};
    data->base(0, 1000000000);
    assert(!mprotect(base + size, size, PROT_READ));
    assert(!mprotect(base, size, PROT_READ | PROT_EXEC));

    const auto& elf = *reinterpret_cast<const Elf64_Ehdr*>(base);
    assert(!std::memcmp(elf.e_ident, ELFMAG, SELFMAG) && elf.e_type == ET_DYN && elf.e_machine == EM_X86_64);
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(base + elf.e_phoff);
    assert(elf.e_phnum == 2 && ph[0].p_type == PT_LOAD && ph[0].p_flags == (PF_R | PF_X) && !ph[0].p_vaddr);
    assert(ph[1].p_type == PT_DYNAMIC);
    const auto* dynamic = reinterpret_cast<const Elf64_Dyn*>(base + ph[1].p_vaddr);
    auto table = [&](i64 tag)
    {
        for (const auto* d = dynamic; d->d_tag; ++d)
        {
            if (d->d_tag == tag)
            {
                return base + d->d_un.d_ptr;
            }
        }
        assert(false);
    };
    const auto* hash = reinterpret_cast<const u32*>(table(DT_HASH));
    const auto* strings = reinterpret_cast<const char*>(table(DT_STRTAB));
    const auto& definition = *reinterpret_cast<const Elf64_Verdef*>(table(DT_VERDEF));
    const auto* name = reinterpret_cast<const Elf64_Verdaux*>(table(DT_VERDEF) + definition.vd_aux);
    assert(hash[0] == 1 && hash[1] == 2 && hash[2] == 1);
    assert(reinterpret_cast<const u16*>(table(DT_VERSYM))[1] == definition.vd_ndx);
    assert(std::strcmp(strings + name->vda_name, "LINUX_2.6") == 0);
    const auto& sym = reinterpret_cast<const Elf64_Sym*>(table(DT_SYMTAB))[hash[2]];
    assert(std::strcmp(strings + sym.st_name, "__vdso_clock_gettime") == 0 && sym.st_info == 0x12 && sym.st_shndx);
    auto clock = reinterpret_cast<int (*)(unsigned, u64*)>(base + sym.st_value);
    u64 a[2]{}, b[2]{};
    // The data page has no wall offset. Execute the fallback from the
    // copied RX mapping, including negative clock IDs and raw errors.
    for (unsigned id : {0U, 2U, 3U, 4U, 7U, ~1U})
    {
        assert(clock(id, a) == 0 && a[1] < 1000000000);
    }
    assert(clock(123456U, a) == -22 && clock(2, nullptr) == -14);
    assert(clock(1, a) == 0 && clock(1, b) == 0);
    assert(a[0] < b[0] || (a[0] == b[0] && a[1] <= b[1]));
    std::printf("PASS copied x86_64 clock (%lu text bytes), RX/R mappings and symbol lookup\n", sym.st_size);
    assert(!munmap(base, size * 2));
}
#endif

int main()
{
    conversion();
    layout();
#if defined(MAP_FIXED_NOREPLACE) && !defined(OK_CLOCK_SANITIZER) && defined(__x86_64__)
    execute_image();
#endif
    std::puts("PASS user clock snapshots, carry, fallback, auxv and ten symbol profiles");
}
