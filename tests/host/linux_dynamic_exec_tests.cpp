// scope=model: admission of Linux dynamic images (PT_INTERP main programs and
// their ET_DYN interpreters) for all ten profiles. The images are synthesized
// here; optional real files (a musl PIE and its libc.so) are checked as well.
// Admission is metadata parsing, not code loading or guest execution.
#include "ok/abi/linux_dynamic_exec.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace ok;
namespace lu = ok::abi::linux_user;
using lu::DynamicRole;
using lu::Profile;

int failures = 0;

void require(bool condition, std::string_view profile, std::string_view message)
{
    if (!condition)
    {
        std::cerr << "FAIL model dynamic ELF " << profile << ": " << message << '\n';
        ++failures;
    }
}

constexpr std::string_view interpreter = "/lib/ld-musl-test.so.1";

struct Shape
{
    u16 type{3};
    bool interp{true};
    bool phdr{true};
    bool stack{true};
    bool dynamic{true};
    u32 stack_flags{6};
    u32 text_flags{5};
    u32 extra_type{0}; // an additional informational program header, 0 for none
    u8 osabi{3};
    std::string path{interpreter};
};

template <Profile Selected>
struct Builder
{
    using Exec = lu::DynamicExec<Selected>;
    static constexpr bool is64 = Exec::profile.word_bytes == 8;
    static constexpr bool big = Exec::profile.big_endian;
    static constexpr usize ehdr = Exec::elf_header_bytes;
    static constexpr usize phent = Exec::program_header_bytes;
    static constexpr u16 machine = []
    {
        switch (Exec::architecture)
        {
            case arch::Architecture::i386:
                return u16{3};
            case arch::Architecture::x86_64:
                return u16{62};
            case arch::Architecture::aarch64:
                return u16{183};
            case arch::Architecture::arm32:
                return u16{40};
            case arch::Architecture::rv64:
            case arch::Architecture::rv32:
                return u16{243};
            case arch::Architecture::loongarch64:
                return u16{258};
            case arch::Architecture::mips:
            case arch::Architecture::mips64:
                return u16{8};
            default:
                return u16{20};
        }
    }();

    std::vector<std::byte> bytes;

    void put(usize at, u64 value, usize width)
    {
        for (usize i = 0; i < width; ++i)
        {
            bytes[at + i] = static_cast<std::byte>(value >> ((big ? width - 1 - i : i) * 8));
        }
    }

    void word(usize at, u64 value)
    {
        put(at, value, is64 ? 8 : 4);
    }

    // One program header: type, flags, offset, address, file and memory size, alignment.
    void program(usize index, u32 type, u32 flags, u64 offset, u64 address, u64 files, u64 memory, u64 align)
    {
        const usize at = ehdr + index * phent;
        put(at, type, 4);
        put(at + (is64 ? 4 : 24), flags, 4);
        word(at + (is64 ? 8 : 4), offset);
        word(at + (is64 ? 16 : 8), address);
        word(at + (is64 ? 24 : 12), address);
        word(at + (is64 ? 32 : 16), files);
        word(at + (is64 ? 40 : 20), memory);
        word(at + (is64 ? 48 : 28), align);
    }

    // Layout: page 0 R (headers, interpreter path, dynamic table), page 1 RX
    // (entry), page 2 RW (data with a zero-filled tail, RELRO and TLS).
    explicit Builder(const Shape& shape)
    {
        const u64 base = shape.type == 2 ? 0x400000 : 0;
        bytes.assign(0x2100, std::byte{});
        const u8 ident[] =
            {0x7f, 'E', 'L', 'F', static_cast<u8>(is64 ? 2 : 1), static_cast<u8>(big ? 2 : 1), 1, shape.osabi};
        for (usize i = 0; i < sizeof ident; ++i)
        {
            bytes[i] = static_cast<std::byte>(ident[i]);
        }
        usize count = 0;
        const usize path_at = 0x400, dynamic_at = 0x600;
        put(16, shape.type, 2);
        put(18, machine, 2);
        put(20, 1, 4);
        word(24, base + 0x1010);
        word(is64 ? 32 : 28, ehdr);
        put(is64 ? 52 : 40, ehdr, 2);
        put(is64 ? 54 : 42, phent, 2);
        for (usize i = 0; i < shape.path.size(); ++i)
        {
            bytes[path_at + i] = static_cast<std::byte>(shape.path[i]);
        }
        const usize path_bytes = shape.path.size() + 1;
        usize headers = 4 + (shape.phdr ? 1 : 0) + (shape.interp ? 1 : 0) + (shape.dynamic ? 1 : 0)
                        + (shape.stack ? 1 : 0) + (shape.extra_type ? 1 : 0);
        if (shape.phdr)
        {
            program(count++, 6, 4, ehdr, base + ehdr, headers * phent, headers * phent, is64 ? 8 : 4);
        }
        if (shape.interp)
        {
            program(count++, 3, 4, path_at, base + path_at, path_bytes, path_bytes, 1);
        }
        program(count++, 1, 4, 0, base, 0x1000, 0x1000, 0x1000);
        program(count++, 1, shape.text_flags, 0x1000, base + 0x1000, 0x1000, 0x1000, 0x1000);
        program(count++, 1, 6, 0x2000, base + 0x2000, 0x100, 0x400, 0x1000);
        if (shape.dynamic)
        {
            program(
                count++,
                2,
                4,
                dynamic_at,
                base + dynamic_at,
                2 * (is64 ? 16 : 8),
                2 * (is64 ? 16 : 8),
                is64 ? 8 : 4
            );
        }
        if (shape.stack)
        {
            program(count++, 0x6474e551, shape.stack_flags, 0, 0, 0, 0, 16);
        }
        program(count++, 0x6474e552, 4, 0x2000, base + 0x2000, 0x40, 0x40, 1);
        if (shape.extra_type)
        {
            program(count++, shape.extra_type, 4, 0x80, 0x80, 0x10, 0x10, 4);
        }
        put(is64 ? 56 : 44, count, 2);
        if (count != headers)
        {
            std::abort();
        }
    }

    void program_field(u32 type, usize field64, usize field32, u64 value, bool is_word = true)
    {
        const usize count = static_cast<usize>(get(is64 ? 56 : 44, 2));
        for (usize i = 0; i < count; ++i)
        {
            const usize at = ehdr + i * phent;
            if (get(at, 4) == type)
            {
                if (is_word)
                {
                    word(at + (is64 ? field64 : field32), value);
                }
                else
                {
                    put(at + (is64 ? field64 : field32), value, 4);
                }
                return;
            }
        }
        std::abort();
    }

    u64 get(usize at, usize width) const
    {
        u64 value = 0;
        for (usize i = 0; i < width; ++i)
        {
            value |= static_cast<u64>(std::to_integer<u8>(bytes[at + i])) << ((big ? width - 1 - i : i) * 8);
        }
        return value;
    }

    Result<lu::DynamicImage> inspect(DynamicRole role) const
    {
        return Exec::inspect(bytes, bytes.size(), role);
    }
};

template <Profile Selected>
void check_profile(std::string_view name)
{
    using B = Builder<Selected>;
    using Exec = typename B::Exec;
    auto accepts = [](const B& image, DynamicRole role) { return image.inspect(role).ok(); };

    const B main{Shape{}};
    const auto parsed = main.inspect(DynamicRole::main);
    require(parsed.ok(), name, "synthesized PIE with PT_INTERP is admitted");
    if (parsed.ok())
    {
        const auto& image = parsed.value();
        require(image.position_independent, name, "ET_DYN main is position independent");
        require(
            image.metadata.program_headers == B::ehdr && image.metadata.entry == 0x1010
                && image.metadata.program_header_size == B::phent,
            name,
            "main metadata matches the synthesized layout"
        );
        require(
            Exec::interpreter_path(main.bytes, image) == interpreter,
            name,
            "interpreter path is returned without its terminator"
        );
        require(image.metadata.tls == std::nullopt, name, "no TLS template without PT_TLS");
    }
    require(!accepts(main, DynamicRole::interpreter), name, "a PT_INTERP image is not an interpreter");

    const B loader{Shape{.interp = false, .phdr = false, .osabi = 0}};
    require(accepts(loader, DynamicRole::interpreter), name, "ET_DYN interpreter without PT_INTERP is admitted");
    const auto standalone = loader.inspect(DynamicRole::main);
    require(
        standalone && !standalone.value().interpreter_size && standalone.value().metadata.program_headers == B::ehdr,
        name,
        "standalone ET_DYN uses its mapped table"
    );
    require(accepts(B{Shape{.interp = false}}, DynamicRole::main), name, "static PIE with PT_PHDR");
    require(accepts(B{Shape{.osabi = 0}}, DynamicRole::main), name, "System V PIE with PT_INTERP");
    require(accepts(B{Shape{.type = 2, .osabi = 0}}, DynamicRole::main), name, "System V dynamic ET_EXEC");
    require(!accepts(B{Shape{.type = 2, .interp = false}}, DynamicRole::main), name, "no loader for ET_EXEC");
    require(!accepts(B{Shape{.interp = false, .dynamic = false}}, DynamicRole::main), name, "bare ET_DYN");

    const B fixed{Shape{.type = 2}};
    const auto fixed_parsed = fixed.inspect(DynamicRole::main);
    require(
        fixed_parsed.ok() && !fixed_parsed.value().position_independent
            && fixed_parsed.value().metadata.entry == 0x401010,
        name,
        "ET_EXEC main with PT_INTERP is admitted at its link address"
    );
    require(
        !accepts(B{Shape{.type = 2, .interp = false, .phdr = false}}, DynamicRole::interpreter),
        name,
        "an ET_EXEC interpreter is rejected"
    );
    const auto no_table = B{Shape{.type = 2, .phdr = false}}.inspect(DynamicRole::main);
    require(
        no_table.ok() && no_table.value().metadata.program_headers == 0x400000 + B::ehdr,
        name,
        "ET_EXEC main without PT_PHDR is admitted; AT_PHDR comes from its load mapping"
    );

    auto reject = [&](const Shape& shape, const char* message, DynamicRole role = DynamicRole::main)
    { require(!accepts(B{shape}, role), name, message); };
    reject(Shape{.text_flags = 7}, "writable executable LOAD is rejected");
    reject(Shape{.dynamic = false}, "missing PT_DYNAMIC is rejected");
    reject(Shape{.stack = false}, "missing PT_GNU_STACK is rejected");
    reject(Shape{.stack_flags = 7}, "executable stack is rejected");
    reject(Shape{.phdr = false}, "main without PT_PHDR is rejected");
    reject(Shape{.osabi = 9}, "unknown OSABI is rejected");
    {
        B image{Shape{}};
        // Give the path a whole mapped page of its own.
        image.program_field(3, 8, 4, 0x1000);
        image.program_field(3, 16, 8, 0x1000);
        image.program_field(3, 32, 16, 4096);
        image.program_field(3, 40, 20, 4096);
        const std::string path(4095, '/');
        for (usize i = 0; i < path.size(); ++i)
        {
            image.bytes[0x1000 + i] = std::byte{'/'};
        }
        auto result = image.inspect(DynamicRole::main);
        require(result && Exec::interpreter_path(image.bytes, result.value()) == path, name, "4095-byte PT_INTERP");
        image.program_field(3, 32, 16, 4097);
        require(image.inspect(DynamicRole::main).status().code() == StatusCode::name_too_long, name, "PT_INTERP limit");
    }
    reject(Shape{.path = "lib/ld-musl-test.so.1"}, "relative interpreter path is rejected");
    reject(Shape{.path = std::string("/lib/a\0b", 8)}, "interpreter path with an embedded NUL is rejected");
    reject(Shape{.extra_type = 0x6fffffff}, "unknown OS-specific program type is rejected");

    // Processor records are admitted only where the profile's linker emits them.
    constexpr bool arm = Exec::architecture == arch::Architecture::arm32;
    constexpr bool riscv =
        Exec::architecture == arch::Architecture::rv32 || Exec::architecture == arch::Architecture::rv64;
    constexpr bool mips =
        Exec::architecture == arch::Architecture::mips || Exec::architecture == arch::Architecture::mips64;
    require(
        accepts(B{Shape{.extra_type = 0x70000001}}, DynamicRole::main) == arm,
        name,
        "PT_ARM_EXIDX is admitted on arm32 only"
    );
    require(
        accepts(B{Shape{.extra_type = 0x70000003}}, DynamicRole::main) == (riscv || mips),
        name,
        "PT_RISCV_ATTRIBUTES / PT_MIPS_ABIFLAGS are admitted on their profiles only"
    );
    require(accepts(B{Shape{.extra_type = 4}}, DynamicRole::main), name, "PT_NOTE is admitted");
    require(accepts(B{Shape{.extra_type = 0x6474e550}}, DynamicRole::main), name, "PT_GNU_EH_FRAME is admitted");

    auto mutate = [&](auto change, const char* message, DynamicRole role = DynamicRole::main)
    {
        B image{role == DynamicRole::main ? Shape{} : Shape{.interp = false, .phdr = false}};
        change(image);
        require(!image.inspect(role).ok(), name, message);
    };
    mutate([](B& image) { image.bytes[4] = static_cast<std::byte>(B::is64 ? 1 : 2); }, "wrong ELF class is rejected");
    mutate([](B& image) { image.bytes[5] = static_cast<std::byte>(B::big ? 1 : 2); }, "wrong byte order is rejected");
    mutate([](B& image) { image.put(18, B::machine == 62 ? 3 : 62, 2); }, "wrong machine is rejected");
    mutate([](B& image) { image.bytes[8] = std::byte{2}; }, "unsupported ABI version is rejected");
    mutate(
        [](B& image) { image.bytes[0x400 + interpreter.size()] = std::byte{'x'}; },
        "unterminated interpreter path is rejected"
    );
    mutate([](B& image) { image.program_field(6, 16, 8, 0x80); }, "inconsistent PT_PHDR is rejected");
    mutate([](B& image) { image.program_field(3, 32, 16, 1); }, "one-byte interpreter path is rejected");
    mutate(
        [](B& image)
        {
            image.program_field(3, 32, 16, B::Exec::max_interpreter_bytes + 1);
            image.program_field(3, 40, 20, B::Exec::max_interpreter_bytes + 1);
        },
        "oversized interpreter path is rejected"
    );
    mutate([](B& image) { image.program_field(0x6474e552, 40, 20, 0x3000); }, "RELRO outside the loads is rejected");
    mutate(
        [](B& image)
        {
            // Move the data LOAD into the text LOAD's last page.
            const usize count = static_cast<usize>(image.get(B::is64 ? 56 : 44, 2));
            for (usize i = 0, loads = 0; i < count; ++i)
            {
                const usize at = B::ehdr + i * B::phent;
                if (image.get(at, 4) == 1 && ++loads == 3)
                {
                    image.word(at + (B::is64 ? 16 : 8), 0x1800), image.word(at + (B::is64 ? 8 : 4), 0x800);
                }
            }
        },
        "LOADs sharing a page are rejected"
    );
    mutate([](B& image) { image.put(B::is64 ? 56 : 44, 0xffff, 2); }, "extended program numbering is rejected");

    // PT_TLS: a contained template is admitted, zero fill may not escape the loads.
    {
        B tls{Shape{.extra_type = 0x6474e550}};
        tls.program_field(0x6474e550, 0, 0, 7, false);
        tls.program_field(7, 8, 4, 0x2000);
        tls.program_field(7, 16, 8, 0x2000);
        tls.program_field(7, 32, 16, 0x40);
        tls.program_field(7, 40, 20, 0x80);
        const auto with_tls = tls.inspect(DynamicRole::main);
        require(
            with_tls.ok() && with_tls.value().metadata.tls && with_tls.value().metadata.tls->memory_size == 0x80,
            name,
            "contained PT_TLS template is admitted"
        );
        tls.program_field(7, 40, 20, 0x3000);
        require(!tls.inspect(DynamicRole::main).ok(), name, "PT_TLS zero fill cannot escape every load");
        // A zero-fill-only PT_TLS (.tbss) may carry an offset that is not
        // congruent with its address; one with file bytes may not.
        tls.program_field(7, 40, 20, 0x80);
        tls.program_field(7, 32, 16, 0);
        tls.program_field(7, 8, 4, 0x2004);
        tls.program_field(0x7, 48, 28, 8);
        require(tls.inspect(DynamicRole::main).ok(), name, "zero-fill-only PT_TLS ignores offset congruence");
        tls.program_field(7, 32, 16, 0x10);
        require(!tls.inspect(DynamicRole::main).ok(), name, "PT_TLS with file bytes keeps offset congruence");
    }
    std::cout << "PASS model dynamic ELF admission " << name << '\n';
}

std::vector<std::byte> read_file(const char* path, usize& size)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input.good())
    {
        std::cerr << "FAIL fixture unreadable: " << path << '\n';
        std::exit(1);
    }
    size = static_cast<usize>(input.tellg());
    const usize prefix = size < 64 * 1024 ? size : 64 * 1024;
    std::vector<std::byte> bytes(prefix);
    input.seekg(0);
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(prefix));
    return bytes;
}

template <Profile Selected>
int check_files(const char* main_path, const char* loader_path)
{
    using Exec = lu::DynamicExec<Selected>;
    usize main_size = 0, loader_size = 0;
    const auto main = read_file(main_path, main_size);
    const auto loader = read_file(loader_path, loader_size);
    const auto parsed = Exec::inspect(main, main_size, DynamicRole::main);
    require(parsed.ok(), "fixture", "actual main is admitted");
    require(
        Exec::inspect(loader, loader_size, DynamicRole::interpreter).ok(),
        "fixture",
        "actual loader is admitted as interpreter"
    );
    require(
        Exec::inspect(loader, loader_size, DynamicRole::main).ok(),
        "fixture",
        "loader is admitted as a standalone main program"
    );
    if (parsed.ok())
    {
        std::cout << "PASS model dynamic ELF fixture interpreter=" << Exec::interpreter_path(main, parsed.value())
                  << '\n';
    }
    return failures ? 1 : 0;
}
} // namespace

int main(int argc, char** argv)
{
    check_profile<Profile::i386>("i386");
    check_profile<Profile::x86_64>("x86_64");
    check_profile<Profile::aarch64>("aarch64");
    check_profile<Profile::arm32>("arm32");
    check_profile<Profile::rv64>("rv64");
    check_profile<Profile::rv32>("rv32");
    check_profile<Profile::loongarch64>("loongarch64");
    check_profile<Profile::mips>("mips");
    check_profile<Profile::mips64>("mips64");
    check_profile<Profile::ppc>("ppc");
    if (argc == 4)
    {
        const std::string_view profile = argv[1];
        if (profile == "i386")
        {
            return check_files<Profile::i386>(argv[2], argv[3]);
        }
        if (profile == "x86_64")
        {
            return check_files<Profile::x86_64>(argv[2], argv[3]);
        }
        if (profile == "aarch64")
        {
            return check_files<Profile::aarch64>(argv[2], argv[3]);
        }
        if (profile == "arm32")
        {
            return check_files<Profile::arm32>(argv[2], argv[3]);
        }
        if (profile == "rv64")
        {
            return check_files<Profile::rv64>(argv[2], argv[3]);
        }
        if (profile == "rv32")
        {
            return check_files<Profile::rv32>(argv[2], argv[3]);
        }
        if (profile == "loongarch64")
        {
            return check_files<Profile::loongarch64>(argv[2], argv[3]);
        }
        if (profile == "mips")
        {
            return check_files<Profile::mips>(argv[2], argv[3]);
        }
        if (profile == "mips64")
        {
            return check_files<Profile::mips64>(argv[2], argv[3]);
        }
        if (profile == "ppc")
        {
            return check_files<Profile::ppc>(argv[2], argv[3]);
        }
        std::cerr << "FAIL unknown profile " << profile << '\n';
        return 1;
    }
    if (argc != 1)
    {
        std::cerr << "usage: test [PROFILE MAIN_ELF LIBC_SO]\n";
        return 2;
    }
    if (!failures)
    {
        std::cout << "PASS model dynamic ELF admission on ten profiles\n";
    }
    return failures ? 1 : 0;
}
