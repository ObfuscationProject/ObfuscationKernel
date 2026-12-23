// Host model of the native module ELF engine (src/core/module_elf.hpp) for all
// ten profiles. Nothing here executes module code; QEMU guests do that
// (tests/kernel/points/module_loader_checks.hpp). This checks:
//   constants   relocation numbers against the host <elf.h>, field encoders,
//               stub encodings and refusal of malformed objects;
//   relocate    one real cross-compiled object relocated at a chosen address
//               with chosen import addresses, written out for comparison with
//               GNU ld's output of the same placement (scripts/test_module_loader.py).

#include "../../src/core/module_elf.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <elf.h>

namespace
{
using namespace ok;
using namespace ok::module_elf;
using arch::Architecture;

int failures = 0;

void expect(bool condition, const char* what)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

// Every relocation number the engine uses, against the host <elf.h>.
void check_constants()
{
    expect(r386::abs32 == R_386_32 && r386::pc32 == R_386_PC32 && r386::plt32 == R_386_PLT32, "i386 numbers");
    expect(
        rx86_64::abs64 == R_X86_64_64 && rx86_64::pc32 == R_X86_64_PC32 && rx86_64::plt32 == R_X86_64_PLT32
            && rx86_64::gotpcrel == R_X86_64_GOTPCREL && rx86_64::abs32 == R_X86_64_32
            && rx86_64::abs32s == R_X86_64_32S && rx86_64::pc64 == R_X86_64_PC64
            && rx86_64::gotpcrelx == R_X86_64_GOTPCRELX && rx86_64::rex_gotpcrelx == R_X86_64_REX_GOTPCRELX,
        "x86_64 numbers"
    );
    expect(
        raarch64::abs64 == R_AARCH64_ABS64 && raarch64::abs32 == R_AARCH64_ABS32 && raarch64::abs16 == R_AARCH64_ABS16
            && raarch64::prel64 == R_AARCH64_PREL64 && raarch64::prel32 == R_AARCH64_PREL32
            && raarch64::prel16 == R_AARCH64_PREL16 && raarch64::movw_uabs_g0 == R_AARCH64_MOVW_UABS_G0
            && raarch64::movw_uabs_g0_nc == R_AARCH64_MOVW_UABS_G0_NC
            && raarch64::movw_uabs_g1 == R_AARCH64_MOVW_UABS_G1
            && raarch64::movw_uabs_g1_nc == R_AARCH64_MOVW_UABS_G1_NC
            && raarch64::movw_uabs_g2 == R_AARCH64_MOVW_UABS_G2
            && raarch64::movw_uabs_g2_nc == R_AARCH64_MOVW_UABS_G2_NC
            && raarch64::movw_uabs_g3 == R_AARCH64_MOVW_UABS_G3 && raarch64::ld_prel_lo19 == R_AARCH64_LD_PREL_LO19
            && raarch64::adr_prel_lo21 == R_AARCH64_ADR_PREL_LO21
            && raarch64::adr_prel_pg_hi21 == R_AARCH64_ADR_PREL_PG_HI21
            && raarch64::adr_prel_pg_hi21_nc == R_AARCH64_ADR_PREL_PG_HI21_NC
            && raarch64::add_abs_lo12_nc == R_AARCH64_ADD_ABS_LO12_NC
            && raarch64::ldst8_abs_lo12_nc == R_AARCH64_LDST8_ABS_LO12_NC && raarch64::tstbr14 == R_AARCH64_TSTBR14
            && raarch64::condbr19 == R_AARCH64_CONDBR19 && raarch64::jump26 == R_AARCH64_JUMP26
            && raarch64::call26 == R_AARCH64_CALL26 && raarch64::ldst16_abs_lo12_nc == R_AARCH64_LDST16_ABS_LO12_NC
            && raarch64::ldst32_abs_lo12_nc == R_AARCH64_LDST32_ABS_LO12_NC
            && raarch64::ldst64_abs_lo12_nc == R_AARCH64_LDST64_ABS_LO12_NC
            && raarch64::ldst128_abs_lo12_nc == R_AARCH64_LDST128_ABS_LO12_NC
            && raarch64::adr_got_page == R_AARCH64_ADR_GOT_PAGE
            && raarch64::ld64_got_lo12_nc == R_AARCH64_LD64_GOT_LO12_NC,
        "aarch64 numbers"
    );
    expect(
        rarm::pc24 == R_ARM_PC24 && rarm::abs32 == R_ARM_ABS32 && rarm::rel32 == R_ARM_REL32 && rarm::call == R_ARM_CALL
            && rarm::jump24 == R_ARM_JUMP24 && rarm::target1 == R_ARM_TARGET1 && rarm::v4bx == R_ARM_V4BX
            && rarm::prel31 == R_ARM_PREL31 && rarm::movw_abs_nc == R_ARM_MOVW_ABS_NC
            && rarm::movt_abs == R_ARM_MOVT_ABS && rarm::movw_prel_nc == R_ARM_MOVW_PREL_NC
            && rarm::movt_prel == R_ARM_MOVT_PREL,
        "arm numbers"
    );
    expect(
        rriscv::abs32 == R_RISCV_32 && rriscv::abs64 == R_RISCV_64 && rriscv::branch == R_RISCV_BRANCH
            && rriscv::jal == R_RISCV_JAL && rriscv::call == R_RISCV_CALL && rriscv::call_plt == R_RISCV_CALL_PLT
            && rriscv::got_hi20 == R_RISCV_GOT_HI20 && rriscv::pcrel_hi20 == R_RISCV_PCREL_HI20
            && rriscv::pcrel_lo12_i == R_RISCV_PCREL_LO12_I && rriscv::pcrel_lo12_s == R_RISCV_PCREL_LO12_S
            && rriscv::hi20 == R_RISCV_HI20 && rriscv::lo12_i == R_RISCV_LO12_I && rriscv::lo12_s == R_RISCV_LO12_S
            && rriscv::add8 == R_RISCV_ADD8 && rriscv::add16 == R_RISCV_ADD16 && rriscv::add32 == R_RISCV_ADD32
            && rriscv::add64 == R_RISCV_ADD64 && rriscv::sub8 == R_RISCV_SUB8 && rriscv::sub16 == R_RISCV_SUB16
            && rriscv::sub32 == R_RISCV_SUB32 && rriscv::sub64 == R_RISCV_SUB64 && rriscv::align == R_RISCV_ALIGN
            && rriscv::rvc_branch == R_RISCV_RVC_BRANCH && rriscv::rvc_jump == R_RISCV_RVC_JUMP
            && rriscv::relax == R_RISCV_RELAX && rriscv::sub6 == R_RISCV_SUB6 && rriscv::set6 == R_RISCV_SET6
            && rriscv::set8 == R_RISCV_SET8 && rriscv::set16 == R_RISCV_SET16 && rriscv::set32 == R_RISCV_SET32
            && rriscv::pcrel32 == R_RISCV_32_PCREL,
        "riscv numbers"
    );
    expect(
        rloongarch::abs32 == R_LARCH_32 && rloongarch::abs64 == R_LARCH_64 && rloongarch::mark_la == R_LARCH_MARK_LA
            && rloongarch::mark_pcrel == R_LARCH_MARK_PCREL && rloongarch::add8 == R_LARCH_ADD8
            && rloongarch::add16 == R_LARCH_ADD16 && rloongarch::add24 == R_LARCH_ADD24
            && rloongarch::add32 == R_LARCH_ADD32 && rloongarch::add64 == R_LARCH_ADD64
            && rloongarch::sub8 == R_LARCH_SUB8 && rloongarch::sub16 == R_LARCH_SUB16
            && rloongarch::sub24 == R_LARCH_SUB24 && rloongarch::sub32 == R_LARCH_SUB32
            && rloongarch::sub64 == R_LARCH_SUB64 && rloongarch::b16 == R_LARCH_B16 && rloongarch::b21 == R_LARCH_B21
            && rloongarch::b26 == R_LARCH_B26 && rloongarch::abs_hi20 == R_LARCH_ABS_HI20
            && rloongarch::abs_lo12 == R_LARCH_ABS_LO12 && rloongarch::abs64_lo20 == R_LARCH_ABS64_LO20
            && rloongarch::abs64_hi12 == R_LARCH_ABS64_HI12 && rloongarch::pcala_hi20 == R_LARCH_PCALA_HI20
            && rloongarch::pcala_lo12 == R_LARCH_PCALA_LO12 && rloongarch::got_pc_hi20 == R_LARCH_GOT_PC_HI20
            && rloongarch::got_pc_lo12 == R_LARCH_GOT_PC_LO12 && rloongarch::got_hi20 == R_LARCH_GOT_HI20
            && rloongarch::got_lo12 == R_LARCH_GOT_LO12 && rloongarch::pcrel32 == R_LARCH_32_PCREL
            && rloongarch::relax == R_LARCH_RELAX && rloongarch::align == R_LARCH_ALIGN
            && rloongarch::pcrel20_s2 == R_LARCH_PCREL20_S2 && rloongarch::add6 == R_LARCH_ADD6
            && rloongarch::sub6 == R_LARCH_SUB6 && rloongarch::pcrel64 == R_LARCH_64_PCREL &&
#ifdef R_LARCH_CALL36
            rloongarch::call36 == R_LARCH_CALL36 &&
#endif
            rloongarch::call36 == 110,
        "loongarch numbers"
    );
    expect(
        rmips::abs32 == R_MIPS_32 && rmips::abs26 == R_MIPS_26 && rmips::hi16 == R_MIPS_HI16
            && rmips::lo16 == R_MIPS_LO16 && rmips::pc16 == R_MIPS_PC16 && rmips::abs64 == R_MIPS_64
            && rmips::higher == R_MIPS_HIGHER && rmips::highest == R_MIPS_HIGHEST && rmips::jalr == R_MIPS_JALR,
        "mips numbers"
    );
    expect(
        rppc::addr32 == R_PPC_ADDR32 && rppc::addr16 == R_PPC_ADDR16 && rppc::addr16_lo == R_PPC_ADDR16_LO
            && rppc::addr16_hi == R_PPC_ADDR16_HI && rppc::addr16_ha == R_PPC_ADDR16_HA && rppc::rel24 == R_PPC_REL24
            && rppc::rel14 == R_PPC_REL14 && rppc::pltrel24 == R_PPC_PLTREL24 && rppc::rel32 == R_PPC_REL32
            && rppc::rel16_lo == R_PPC_REL16_LO && rppc::rel16_hi == R_PPC_REL16_HI && rppc::rel16_ha == R_PPC_REL16_HA,
        "ppc numbers"
    );
    expect(
        Profile<Architecture::aarch64>::machine == EM_AARCH64 && Profile<Architecture::arm32>::machine == EM_ARM
            && Profile<Architecture::loongarch64>::machine == EM_LOONGARCH
            && Profile<Architecture::rv64>::machine == EM_RISCV && Profile<Architecture::mips>::machine == EM_MIPS
            && Profile<Architecture::ppc>::machine == EM_PPC && Profile<Architecture::i386>::machine == EM_386
            && Profile<Architecture::x86_64>::machine == EM_X86_64,
        "machine numbers"
    );
    expect(
        sht_rela == SHT_RELA && sht_rel == SHT_REL && sht_nobits == SHT_NOBITS && sht_symtab == SHT_SYMTAB
            && sht_init_array == SHT_INIT_ARRAY && sht_fini_array == SHT_FINI_ARRAY && sht_group == SHT_GROUP
            && shf_alloc == SHF_ALLOC && shf_execinstr == SHF_EXECINSTR && shf_tls == SHF_TLS && shn_abs == SHN_ABS
            && shn_common == SHN_COMMON,
        "section numbers"
    );

    // Helpers and byte order.
    std::byte buffer[8]{};
    store(buffer, 4, 0x11223344u, false);
    expect(std::to_integer<u8>(buffer[0]) == 0x11 && load(buffer, 4, false) == 0x11223344u, "big-endian store");
    store(buffer, 4, 0x11223344u, true);
    expect(std::to_integer<u8>(buffer[0]) == 0x44 && load(buffer, 4, true) == 0x11223344u, "little-endian store");
    expect(
        sign_extend(0x3fffffc, 26) == -4 && fits_signed(-(1 << 25), 26) && !fits_signed(1 << 25, 26),
        "sign helpers"
    );

    // Stub encodings decode back to their targets.
    std::byte stub[24]{};
    Rules<Architecture::aarch64>::write_stub(stub, 0x1122334455667788ull);
    expect(
        load(stub, 4, true) == 0x58000050u && load(stub + 4, 4, true) == 0xd61f0200u
            && load(stub + 8, 8, true) == 0x1122334455667788ull,
        "aarch64 stub"
    );
    Rules<Architecture::arm32>::write_stub(stub, 0x40010203u);
    expect(load(stub, 4, true) == 0xe51ff004u && load(stub + 4, 4, true) == 0x40010203u, "arm stub");
    Rules<Architecture::ppc>::write_stub(stub, 0x0100f000u);
    expect(
        load(stub, 4, false) == (0x3d800000u | 0x0101u) && load(stub + 4, 4, false) == (0x398c0000u | 0xf000u),
        "ppc stub uses %ha"
    );
    Rules<Architecture::mips>::write_stub(stub, 0x80018000u);
    expect(
        load(stub, 4, false) == (0x3c190000u | 0x8002u) && load(stub + 4, 4, false) == (0x27390000u | 0x8000u)
            && load(stub + 8, 4, false) == 0x03200008u,
        "mips stub"
    );
    Rules<Architecture::loongarch64>::write_stub(stub, 0x90012345ull);
    const u64 lu12i = load(stub, 4, true), ori = load(stub + 4, 4, true);
    expect(
        ((lu12i >> 5) & 0xfffff) == 0x90012 && ((ori >> 10) & 0xfff) == 0x345 && (lu12i & 0x1f) == 20,
        "loongarch stub"
    );
    Rules<Architecture::x86_64>::write_stub(stub, 0x123456789ull);
    expect(
        std::to_integer<u8>(stub[0]) == 0xff && std::to_integer<u8>(stub[1]) == 0x25
            && load(stub + 6, 8, true) == 0x123456789ull,
        "x86_64 stub"
    );

    // Malformed images are refused before any placement.
    Object<Architecture::x86_64> object;
    std::byte junk[64]{};
    expect(object.parse({junk, sizeof junk}).code() == StatusCode::exec_format, "non-ELF refused");
    junk[0] = std::byte{0x7f};
    junk[1] = std::byte{'E'};
    junk[2] = std::byte{'L'};
    junk[3] = std::byte{'F'};
    junk[4] = std::byte{1};
    expect(object.parse({junk, sizeof junk}).code() == StatusCode::exec_format, "class mismatch refused");
    junk[4] = std::byte{2};
    junk[5] = std::byte{1};
    junk[6] = std::byte{1};
    store(junk + 16, 2, 2, true); // ET_EXEC
    store(junk + 18, 2, EM_X86_64, true);
    expect(object.parse({junk, sizeof junk}).code() == StatusCode::exec_format, "executable refused");
    store(junk + 16, 2, 1, true);
    store(junk + 18, 2, EM_AARCH64, true);
    expect(object.parse({junk, sizeof junk}).code() == StatusCode::exec_format, "machine mismatch refused");
    store(junk + 18, 2, EM_X86_64, true);
    store(junk + 40, 8, 0x1000, true); // section table past the end
    store(junk + 58, 2, 64, true);
    store(junk + 60, 2, 4, true);
    expect(object.parse({junk, sizeof junk}).code() == StatusCode::exec_format, "truncated section table refused");
}

std::vector<std::byte> read_file(const char* path)
{
    std::vector<std::byte> bytes;
    if (FILE* file = std::fopen(path, "rb"))
    {
        std::byte chunk[4096];
        usize got = 0;
        while ((got = std::fread(chunk, 1, sizeof chunk, file)) != 0)
        {
            bytes.insert(bytes.end(), chunk, chunk + got);
        }
        std::fclose(file);
    }
    return bytes;
}

struct MapResolver
{
    std::map<std::string, Address> symbols;
    std::vector<std::string> missing;

    Result<Address> resolve(std::string_view name, bool weak)
    {
        auto found = symbols.find(std::string(name));
        if (found != symbols.end())
        {
            return found->second;
        }
        if (weak)
        {
            return Address{0};
        }
        missing.emplace_back(name);
        return Status::not_found("unresolved");
    }
};

template <Architecture A>
int relocate(
    const char* input,
    Address base,
    const char* image_out,
    const char* layout_out,
    std::map<std::string, Address> symbols
)
{
    static Object<A> object;
    static Layout layout;
    static Relocator<A> relocator;
    const auto file = read_file(input);
    if (auto status = object.parse(file); !status)
    {
        std::fprintf(stderr, "parse: %.*s\n", static_cast<int>(status.message().size()), status.message().data());
        return 2;
    }
    if (auto status = plan(object, layout); !status)
    {
        std::fprintf(stderr, "plan: %.*s\n", static_cast<int>(status.message().size()), status.message().data());
        return 2;
    }
    std::vector<std::byte> image(layout.image_bytes);
    relocator.reset(object, layout, image, base);
    relocator.populate();
    MapResolver resolver{std::move(symbols), {}};
    RelocationStats stats{};
    if (auto status = relocator.relocate(resolver, stats); !status)
    {
        std::fprintf(stderr, "relocate: %.*s\n", static_cast<int>(status.message().size()), status.message().data());
        for (const auto& name : resolver.missing)
        {
            std::fprintf(stderr, "  missing %s\n", name.c_str());
        }
        return 3;
    }
    if (FILE* file = std::fopen(image_out, "wb"))
    {
        std::fwrite(image.data(), 1, image.size(), file);
        std::fclose(file);
    }
    if (FILE* file = std::fopen(layout_out, "w"))
    {
        std::fprintf(
            file,
            "image %zu applied %zu stubs %zu got %zu imports %zu stub_offset %zu stub_capacity %zu\n",
            layout.image_bytes,
            stats.applied,
            stats.stubs,
            stats.got,
            stats.imports,
            layout.stub_offset,
            layout.stub_capacity
        );
        for (usize i = 1; i < object.section_count(); ++i)
        {
            if (layout.loaded(i))
            {
                const auto name = object.section_name(i);
                std::fprintf(
                    file,
                    "section %zu %u %llu %.*s\n",
                    i,
                    layout.offsets[i],
                    static_cast<unsigned long long>(object.section(i).size),
                    static_cast<int>(name.size()),
                    name.data()
                );
            }
        }
        std::fclose(file);
    }
    return 0;
}

int relocate_for(const std::string& arch, int argc, char** argv)
{
    // argv: input base image layout [name=address ...]
    const Address base = std::strtoull(argv[1], nullptr, 0);
    std::map<std::string, Address> symbols;
    for (int i = 4; i < argc; ++i)
    {
        const std::string pair = argv[i];
        const auto split = pair.rfind('=');
        symbols[pair.substr(0, split)] = std::strtoull(pair.c_str() + split + 1, nullptr, 0);
    }
    if (arch == "i386")
    {
        return relocate<Architecture::i386>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "x86_64")
    {
        return relocate<Architecture::x86_64>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "aarch64")
    {
        return relocate<Architecture::aarch64>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "arm32")
    {
        return relocate<Architecture::arm32>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "rv64")
    {
        return relocate<Architecture::rv64>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "rv32")
    {
        return relocate<Architecture::rv32>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "loongarch64")
    {
        return relocate<Architecture::loongarch64>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "mips")
    {
        return relocate<Architecture::mips>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "mips64")
    {
        return relocate<Architecture::mips64>(argv[0], base, argv[2], argv[3], symbols);
    }
    if (arch == "ppc")
    {
        return relocate<Architecture::ppc>(argv[0], base, argv[2], argv[3], symbols);
    }
    std::fprintf(stderr, "unknown profile %s\n", arch.c_str());
    return 2;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "constants") == 0)
    {
        check_constants();
        std::printf("module_loader constants: %s\n", failures == 0 ? "pass" : "FAIL");
        return failures == 0 ? 0 : 1;
    }
    if (argc >= 7 && std::strcmp(argv[1], "relocate") == 0)
    {
        return relocate_for(argv[2], argc - 3, argv + 3);
    }
    std::fprintf(stderr, "usage: %s constants | relocate ARCH OBJECT BASE IMAGE LAYOUT [NAME=ADDRESS...]\n", argv[0]);
    return 2;
}
