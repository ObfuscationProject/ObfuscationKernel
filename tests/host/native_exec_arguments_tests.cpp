#include "unavailable_realtime.hpp"
// Exec argument arena, #! interpreter resolution and ENOEXEC with the actual
// runtime loader units and a hosted execution backend; no guest execution.
#define OK_HOSTED_REMAP
#include "native_runtime_units.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace ok::arch
{
Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    return u64{3000000042};
}

u64 clock_resolution_ns()
{
    return 1;
}
} // namespace ok::arch

namespace ok::arch::execution
{
bool supported() noexcept
{
    return false;
}

OwnershipReport ownership_report() noexcept
{
    return {};
}

Status release_idle_tables() noexcept
{
    return {};
}

Status initialize()
{
    return Status::unsupported();
}

Result<AddressSpace> create_space(MappingView)
{
    return AddressSpace{.root = 1};
}

Status update_space(const AddressSpace&, MappingView, MappingView)
{
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
    space = {};
    return Status::success();
}

Status remap(const AddressSpace&, const PageMapping&)
{
    return Status::success();
}

Status protect(const AddressSpace&, MappingView)
{
    return Status::success();
}

Status insert_device_page(const AddressSpace&, const PageMapping&)
{
    return Status::unsupported();
}

Result<usize> clear_device_pages(const AddressSpace&, uptr, usize)
{
    return usize{0};
}

Result<Trap> enter(AddressSpace&, UserFrame&)
{
    return Status::unsupported();
}

Result<Trap> enter_owned(AddressSpace&, UserFrame&, const KernelEntryStackView&)
{
    return Status::unsupported();
}

UserFrame initial_frame(uptr pc, uptr sp)
{
    UserFrame f{};
    f.pc = pc;
    f.sp = sp;
    return f;
}

Syscall syscall(const UserFrame&)
{
    return {};
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[0] = static_cast<uptr>(value);
}

bool user_range(const AddressSpace&, uptr, usize, bool)
{
    return false;
}

Status copy_from_user(const AddressSpace&, void*, uptr, usize)
{
    return Status::fault();
}

Status copy_to_user(const AddressSpace&, uptr, const void*, usize)
{
    return Status::fault();
}

Result<u32*> user_word(const AddressSpace&, uptr, bool)
{
    return Status::fault();
}
} // namespace ok::arch::execution

namespace
{
std::span<const std::byte> bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

void arena()
{
    {
        // A small set stays inline: an ordinary exec takes no pool pages, and a
        // move copies the inline strings.
        native::Arguments small;
        for (usize i = 0; i < 16; ++i)
        {
            CHECK(small.push_argv("argument") && small.push_envp("NAME=value"));
        }
        CHECK(native::page_pool.object_count() == 0);
        native::Arguments moved{std::move(small)};
        CHECK(moved.argc() == 16 && moved.envc() == 16 && moved.argv(15) == "argument");
        CHECK(moved.envp(0) == "NAME=value" && small.argc() == 0 && native::page_pool.object_count() == 0);
    }
    native::Arguments arguments;
    CHECK(arguments.argc() == 0 && arguments.envc() == 0 && arguments.string_bytes() == 0);
    // Far past the former 16 x 256-byte bound, growing the run as it fills.
    const std::string word(100, 'a');
    for (usize i = 0; i < 1000; ++i)
    {
        CHECK(arguments.push_argv(word));
    }
    for (usize i = 0; i < 100; ++i)
    {
        CHECK(arguments.push_envp("NAME=value"));
    }
    CHECK(arguments.argc() == 1000 && arguments.envc() == 100 && native::page_pool.object_count() != 0);
    CHECK(arguments.string_bytes() == 1000 * 101 + 100 * 11);
    CHECK(arguments.prepend_argv("first") && arguments.argv(0) == "first" && arguments.argv(1) == word);
    CHECK(arguments.replace_argv(1, "second") && arguments.argc() == 1001);
    CHECK(arguments.argv(0) == "first" && arguments.argv(1) == "second" && arguments.argv(2) == word);
    CHECK(arguments.envp(99) == "NAME=value");
    // Moving the arena keeps its strings; the source becomes empty.
    native::Arguments moved{std::move(arguments)};
    CHECK(moved.argc() == 1001 && moved.argv(1) == "second" && arguments.argc() == 0);

    native::Arguments limits;
    const std::string longest(native::Arguments::max_string_bytes - 1, 'x');
    CHECK(limits.push_argv(longest));
    const std::string too_long(native::Arguments::max_string_bytes, 'x');
    CHECK(limits.push_argv(too_long).code() == StatusCode::argument_list_too_long);
    CHECK(limits.push_envp(longest));
    CHECK(limits.push_envp(std::string(2, 'y')).code() == StatusCode::argument_list_too_long);
    CHECK(limits.argc() == 1 && limits.envc() == 1);
    // Two strings of 128 KiB with their pointers: a quarter of the stack limit.
    const u64 needed = 2 * native::Arguments::max_string_bytes + 2 * sizeof(uptr);
    CHECK(limits.fit(~u64{0}) && limits.fit(4 * needed) && !limits.fit(4 * needed - 4) && !limits.fit(0));
    native::Arguments least;
    CHECK(least.push_argv(std::string(128 * 1024 - sizeof(uptr) - 1, 'x')) && least.fit(0));
    CHECK(least.push_envp("") && !least.fit(0) && !least.fit(512 * 1024) && least.fit(1024 * 1024));
    native::Arguments many;
    for (usize i = 0; i < native::Arguments::max_strings / 2; ++i)
    {
        CHECK(many.push_argv("z"));
    }
    CHECK(many.push_argv("z").code() == StatusCode::argument_list_too_long);
    CHECK(syscall::ErrnoMapper::errno_for(Status::argument_list_too_long()) == 7);
    CHECK(syscall::ErrnoMapper::errno_for(Status::exec_format()) == 8);
}

#if defined(OK_ARCH_TARGET_X86_64)
constexpr usize file_bytes = 50 * hw::page_size + 79;
constexpr usize start = 37;
std::array<std::byte, file_bytes> program{};

struct Source final : fs::Node
{
    Source* child{};
    mutable usize reads{}, heads{}, bytes_read{}, queries{};
    usize lookups{}, pins{};
    mutable usize direct{};
    bool fail{};
    mutable std::span<std::byte> failed{};

    Status read_image(usize offset, fs::ImageBuffers buffers) const override
    {
        CHECK(pins);
        ++reads;
        heads += !offset;
        for (auto buffer : buffers)
        {
            CHECK(offset + buffer.size() <= program.size());
            if (offset >= native::ElfPrefix::initial_bytes)
            {
                if (fail)
                {
                    failed = buffer;
                    buffer[0] = std::byte{42};
                    return Status::io_error("short transfer");
                }
                for (auto value : buffer)
                {
                    direct += value == std::byte{0xaa};
                }
            }
            std::memcpy(buffer.data(), program.data() + offset, buffer.size());
            offset += buffer.size();
            bytes_read += buffer.size();
        }
        return {};
    }

    std::string_view name() const override
    {
        return "program";
    }

    fs::Metadata metadata() const override
    {
        ++queries;
        return child ? fs::Metadata{.type = fs::NodeType::directory, .mode = 0755}
                     : fs::Metadata{.size = program.size(), .mode = 0755};
    }

    Status retain() override
    {
        ++pins;
        return {};
    }

    Status release() override
    {
        CHECK(pins);
        --pins;
        return {};
    }

    fs::Node* lookup(std::string_view) override
    {
        ++lookups;
        return child;
    }

    Result<fs::FileBuffer> read(usize offset, usize count) const override
    {
        fs::FileBuffer out{};
        out.size = std::min({count, program.size() - offset, out.data.size()});
        std::memcpy(out.data.data(), program.data() + offset, out.size);
        ++reads;
        heads += !offset;
        bytes_read += out.size;
        return out;
    }

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::unsupported();
    }

    Status create(std::string_view, fs::NodeType) override
    {
        return Status::unsupported();
    }

    Status chmod(u32) override
    {
        return Status::unsupported();
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported();
    }
};

void image_reads(Kernel& kernel)
{
    static Source root, file;
    root.child = &file;
    CHECK(kernel.vfs().create("/count", fs::NodeType::directory));
    CHECK(kernel.vfs().mount("/count", root));
    std::memcpy(program.data(), "\177ELF\2\1\1", 7);
    auto put = [](usize at, u64 value, usize length)
    {
        for (usize i = 0; i < length; ++i)
        {
            program[at + i] = std::byte(value >> (8 * i));
        }
    };
    put(16, 2, 2);
    put(18, 62, 2);
    put(20, 1, 4);
    put(24, hw::user_begin + 256, 8);
    put(32, 64, 8);
    put(52, 64, 2);
    put(54, 56, 2);
    put(56, 1, 2);
    put(64, 1, 4);
    put(68, 5, 4);
    put(72, start, 8);
    put(80, hw::user_begin + start, 8);
    put(96, file_bytes - start, 8);
    put(104, file_bytes + hw::page_size, 8);
    put(112, hw::page_size, 8);
    for (usize i = 120; i < file_bytes; ++i)
    {
        program[i] = std::byte(i % 251 + 1);
    }
    for (auto& page : native::physical_pages)
    {
        page.fill(std::byte{0xaa});
    }
    native::Arguments arguments;
    PathString path("/count/program");
    native::Executable input;
    CHECK(native::resolve_scripts(kernel, path, path.view(), arguments, input));
    CHECK(file.pins == 1);
    auto image = native::load(kernel, path.view(), arguments, input);
    if (!image)
    {
        std::fprintf(stderr, "%s\n", image.status().message().data());
    }
    CHECK(image);
    CHECK(!file.pins);
    std::printf(
        "lookups=%zu metadata=%zu heads=%zu reads=%zu bytes=%zu\n",
        root.lookups,
        file.queries,
        file.heads,
        file.reads,
        file.bytes_read
    );
    CHECK(root.lookups == 1 && file.queries == 2 && file.heads == 1 && file.reads == 5);
    CHECK(file.bytes_read == file_bytes && file.direct == file_bytes - native::ElfPrefix::initial_bytes);
    const auto bss = hw::user_begin + 51 * hw::page_size;
    CHECK(image.value().pages.view().find(bss)->reservation());
    for (usize i = 0; i < 51 * hw::page_size; ++i)
    {
        auto* page = image.value().pages.view().find(hw::user_begin + i);
        CHECK(page);
        const auto actual = reinterpret_cast<std::byte*>(page->physical_address)[i % hw::page_size];
        CHECK(actual == (i < start || i >= file_bytes ? std::byte{} : program[i]));
    }
    input.prefix.release();
    CHECK(image.value().retire());
    file.bytes_read = file.heads = 0;
    CHECK(file.retain());
    CHECK(input.prefix.read(file, 256));
    CHECK(input.prefix.read(file, file_bytes));
    CHECK(file.heads == 1 && file.bytes_read == file_bytes);
    CHECK(!std::memcmp(input.prefix.data(), program.data(), file_bytes));
    input.prefix.release();
    CHECK(file.release());
    {
        native::Pages pages;
        CHECK(native::allocate(pages, hw::user_begin + hw::page_size, hw::page_read));
        CHECK(native::allocate(pages, hw::user_begin, hw::page_read));
        CHECK(native::allocate(pages, hw::user_begin, hw::page_read).code() == StatusCode::invalid_argument);
        CHECK(pages.size() == 2 && native::page_pool.user_count() == 2);
        hw::AddressSpace empty{};
        native::release(empty, pages);
        CHECK(!native::page_pool.user_count());
    }
    file.fail = true;
    auto rejected = native::load(kernel, path.view(), arguments);
    CHECK(!rejected && rejected.status().code() == StatusCode::io_error && !file.pins);
    CHECK(!file.failed.empty() && native::page_pool.user_count() == 0);
    for (auto byte : file.failed)
    {
        CHECK(byte == std::byte{});
    }
}
#endif

void scripts(Kernel& kernel)
{
    auto resolve = [&](PathString& path, native::Arguments& args)
    {
        native::Executable input;
        return native::resolve_scripts(kernel, path, path.view(), args, input);
    };
    CHECK(kernel.vfs().create_readonly_file(
        "/interp",
        bytes(
            "\x7f"
            "ELF"
        ),
        0755
    ));
    CHECK(kernel.vfs().create_readonly_file("/one", bytes("#! /interp  -x -y \t\nexit\n"), 0755));
    {
        const auto script = std::string(4091, '/') + "/one";
        PathString path;
        native::Arguments arguments;
        CHECK(path.assign(script) && resolve(path, arguments));
        CHECK(path.view() == "/interp" && arguments.argv(2) == script);
    }
    CHECK(kernel.vfs().create_readonly_file("/two", bytes("#!/one\n"), 0755));
    CHECK(kernel.vfs().create_readonly_file("/bare", bytes("#!/interp\n"), 0755));
    CHECK(kernel.vfs().create_readonly_file("/empty", bytes("#!   \n"), 0755));
    CHECK(kernel.vfs().create_readonly_file("/text", bytes("echo plain\n"), 0755));
    CHECK(kernel.vfs().create_readonly_file("/hidden", bytes("#!/interp\n"), 0644));
    {
        PathString path("/one");
        native::Arguments arguments;
        CHECK(arguments.push_argv("one-name") && arguments.push_argv("a"));
        CHECK(resolve(path, arguments));
        // Linux passes the rest of the line, trimmed, as one argument.
        CHECK(path.view() == "/interp" && arguments.argc() == 4);
        CHECK(arguments.argv(0) == "/interp" && arguments.argv(1) == "-x -y");
        CHECK(arguments.argv(2) == "/one" && arguments.argv(3) == "a");
    }
    {
        PathString path("/two");
        native::Arguments arguments;
        CHECK(arguments.push_argv("two") && arguments.push_argv("b"));
        CHECK(resolve(path, arguments));
        CHECK(path.view() == "/interp" && arguments.argc() == 5);
        CHECK(arguments.argv(0) == "/interp" && arguments.argv(1) == "-x -y" && arguments.argv(2) == "/one");
        CHECK(arguments.argv(3) == "/two" && arguments.argv(4) == "b");
    }
    {
        PathString path("/bare");
        native::Arguments arguments;
        CHECK(resolve(path, arguments));
        CHECK(path.view() == "/interp" && arguments.argc() == 2 && arguments.argv(1) == "/bare");
    }
    {
        // Five nested interpreters exceed the Linux limit of four. Read-only
        // RAM files reference their bytes, so the bodies stay alive.
        static const std::array<std::string, 5>
            bodies{"#!/interp\n", "#!/nest0\n", "#!/nest1\n", "#!/nest2\n", "#!/nest3\n"};
        for (int level = 0; level < 5; ++level)
        {
            CHECK(kernel.vfs().create_readonly_file("/nest" + std::to_string(level), bytes(bodies[level]), 0755));
        }
        PathString path("/nest3");
        native::Arguments arguments;
        CHECK(resolve(path, arguments) && path.view() == "/interp");
        PathString deep("/nest4");
        native::Arguments deeper;
        CHECK(resolve(deep, deeper).code() == StatusCode::too_many_symlinks);
    }
    {
        PathString path("/empty");
        native::Arguments arguments;
        CHECK(resolve(path, arguments).code() == StatusCode::exec_format);
        PathString hidden("/hidden");
        CHECK(resolve(hidden, arguments).code() == StatusCode::denied);
        PathString text("/text");
        CHECK(resolve(text, arguments) && text.view() == "/text");
        auto loaded = native::load(kernel, "/text", arguments);
        CHECK(!loaded && loaded.status().code() == StatusCode::exec_format);
    }
}
} // namespace

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    CHECK(kernel.posix().activate(0));
#if defined(OK_ARCH_TARGET_X86_64)
    image_reads(kernel);
#endif
    arena();
    scripts(kernel);
    CHECK(native::page_pool.object_count() == 0);
    std::puts("PASS native exec arguments: arena, ARG_MAX, #! interpreters, ENOEXEC; hosted, no guest execution");
}
