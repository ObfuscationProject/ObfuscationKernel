// Actual Linux adapter/common native copy boundary with hosted mappings only.
#include "native_runtime_units.hpp"
#include "unavailable_realtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
namespace lu = ok::abi::linux_user;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace mock
{
alignas(16) std::array<std::byte, 8192> memory{};
uptr forbidden{};
usize copies{};
usize outputs{};
usize partial_output{};
uptr last_input{};
usize last_input_size{};
} // namespace mock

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
    return Status::unsupported();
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

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& view)
{
    if (!view.valid())
    {
        return Status::invalid_argument("hosted entry requires a live lease");
    }
    auto result = enter(space, frame);
    if (result)
    {
        result.value().kernel_stack_pointer = view.lower(); // Synthetic hosted capture only.
    }
    return result;
}

Result<Trap> enter(AddressSpace&, UserFrame&)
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

void set_return_value(UserFrame& f, i64 v)
{
    f.registers[0] = static_cast<uptr>(v);
}

bool user_range(const AddressSpace&, uptr address, usize size, bool)
{
    return !size
           || (address >= user_begin && address - user_begin < mock::memory.size()
               && size <= mock::memory.size() - (address - user_begin)
               && (!mock::forbidden || address >= mock::forbidden + 1 || size <= mock::forbidden - address));
}

Status copy_from_user(const AddressSpace& s, void* out, uptr address, usize size)
{
    ++mock::copies;
    mock::last_input = address;
    mock::last_input_size = size;
    if (!user_range(s, address, size, false))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(out, mock::memory.data() + address - user_begin, size);
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& s, uptr address, const void* in, usize size)
{
    ++mock::outputs;
    if (!user_range(s, address, size, true))
    {
        return Status::fault();
    }
    if (mock::partial_output)
    {
        std::memcpy(mock::memory.data() + address - user_begin, in, mock::partial_output);
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(mock::memory.data() + address - user_begin, in, size);
    }
    return Status::success();
}

Result<u32*> user_word(const AddressSpace& s, uptr address, bool write)
{
    if (address % sizeof(u32))
    {
        return Status::invalid_argument();
    }
    if (!user_range(s, address, sizeof(u32), write))
    {
        return Status::fault();
    }
    return reinterpret_cast<u32*>(mock::memory.data() + (address - user_begin));
}
} // namespace ok::arch::execution

template <lu::Profile P>
void mask(Kernel& kernel, sched::ProcessId parent, usize number_slot, usize argument_slot)
{
    auto pid = parent;
    auto raw = [&](u64 value)
    {
        auto number = lu::Codec<P>::syscall_number(lu::Operation::umask);
        CHECK(number);
        hw::UserFrame frame{};
        frame.registers.fill(~uptr{0});
        frame.registers[number_slot] = *number;
        frame.registers[argument_slot] = value;
        const auto reads = mock::copies, writes = mock::outputs;
        bool done = true;
        const auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            done,
            [&](hw::Syscall request, bool& complete) { return native::dispatch(kernel, pid, request, complete); }
        );
        CHECK(done && result >= 0 && result <= 0777 && user::linux_bootstrap::complete<P>(frame, result));
        auto returned = lu::NativeBridge<P>::decode_return(frame);
        CHECK(returned && returned.value().error == 0 && returned.value().value == static_cast<u64>(result));
        CHECK(reads == mock::copies && writes == mock::outputs);
        return result;
    };
    CHECK(kernel.posix().umask(0022) == 0022);
    CHECK(raw(0) == 0022 && raw(01077) == 0 && raw(~u64{0}) == 0077);
    CHECK(raw((~u64{0} << 32) | 0022) == 0777 && raw(0077) == 0022);
    char directory[48], file[64];
    std::snprintf(directory, sizeof directory, "/mask-%s", lu::Codec<P>::profile.name);
    std::snprintf(file, sizeof file, "%s/data", directory);
    CHECK(kernel.posix().mkdir(directory, 0777));
    CHECK((kernel.posix().stat(directory).value().mode & 0777) == 0700);
    auto opened = kernel.posix().open(file, posix::o_CREAT | posix::o_RDWR, 0666);
    CHECK(opened);
    CHECK(kernel.posix().close(opened.value()));
    CHECK((kernel.posix().stat(file).value().mode & 0777) == 0600);
    CHECK(raw(0) == 0077);
    opened = kernel.posix().open(file, posix::o_CREAT | posix::o_TRUNC | posix::o_RDWR, 0666);
    CHECK(opened);
    CHECK(kernel.posix().close(opened.value()));
    CHECK((kernel.posix().stat(file).value().mode & 0777) == 0600);
    CHECK(raw(0027) == 0);
    auto child = kernel.posix().fork(parent);
    CHECK(child && kernel.posix().activate(child.value()));
    pid = child.value();
    CHECK(raw(0007) == 0027);
    CHECK(kernel.posix().exit(pid, 17) && kernel.posix().activate(parent));
    pid = parent;
    CHECK(kernel.posix().wait(parent, child.value()).value() == 17);
    CHECK(raw(0027) == 0027 && kernel.posix().umask(0022) == 0027);
    CHECK(kernel.posix().unlink(file) && kernel.posix().rmdir(directory));
    std::printf(
        "PASS Linux umask %s: scalars, return values, common creation modes, existing inode, fork isolation, native "
        "sharing\n",
        lu::Codec<P>::profile.name
    );
}

// prlimit64 and the word calls: numbers, layouts and rules per profile, and
// the open files limit where descriptors are handed out.
template <lu::Profile P>
void limits(Kernel& kernel, sched::ProcessId parent, usize number_slot, std::array<usize, 4> slots)
{
    using O = lu::Operation;
    using Codec = lu::Codec<P>;
    constexpr bool mips = P == lu::Profile::mips || P == lu::Profile::mips64;
    constexpr usize word = Codec::profile.word_bytes;
    constexpr uptr in = hw::user_begin + 256, out = hw::user_begin + 512;
    constexpr u64 most = ~u64{0}, files = mips ? 5 : 7, space = mips ? 6 : 9, processes = mips ? 8 : 6;
    constexpr u64 open_max = sched::max_process_fds;
    auto pid = parent;
    auto raw = [&](O operation, std::array<u64, 4> args)
    {
        const auto number = Codec::syscall_number(operation);
        CHECK(number);
        hw::UserFrame frame{};
        frame.registers.fill(~uptr{0});
        frame.registers[number_slot] = *number;
        for (usize i = 0; i < args.size(); ++i)
        {
            frame.registers[slots[i]] = static_cast<uptr>(args[i]);
        }
        bool done = true;
        const auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            done,
            [&](hw::Syscall request, bool& complete) { return native::dispatch(kernel, pid, request, complete); }
        );
        CHECK(done);
        return result;
    };
    auto put = [&](usize width, u64 current, u64 maximum)
    {
        for (usize i = 0; i < width; ++i)
        {
            const auto at = Codec::profile.big_endian ? width - 1 - i : i;
            mock::memory[256 + at] = static_cast<std::byte>(current >> (8 * i));
            mock::memory[256 + width + at] = static_cast<std::byte>(maximum >> (8 * i));
        }
    };
    auto got = [&](usize width, bool maximum)
    {
        u64 value{};
        for (usize i = 0; i < width; ++i)
        {
            const auto at = Codec::profile.big_endian ? width - 1 - i : i;
            value |= static_cast<u64>(mock::memory[512 + (maximum ? width : 0) + at]) << (8 * i);
        }
        return value;
    };
    auto get = [&](u64 resource, u64 current, u64 maximum)
    { return raw(O::prlimit64, {0, resource, 0, out}) == 0 && got(8, false) == current && got(8, true) == maximum; };
    auto set = [&](u64 resource, u64 current, u64 maximum)
    {
        put(8, current, maximum);
        return raw(O::prlimit64, {0, resource, in, 0});
    };
    // The caller under its own number, its limits and what is not enforced.
    CHECK(get(files, open_max, open_max) && get(3, 8u << 20, most) && get(2, most, most) && get(space, most, most));
    CHECK(get(processes, most, most) && get(0, most, most) && get(4, 0, most) && get(15, most, most));
    CHECK(raw(O::prlimit64, {pid, files, 0, out}) == 0 && got(8, false) == open_max);
    CHECK(raw(O::prlimit64, {pid + 1000, files, 0, out}) == -3 && raw(O::prlimit64, {0, 16, 0, out}) == -22);
    CHECK(raw(O::prlimit64, {0, files, 0, 0}) == 0);
    CHECK(raw(O::prlimit64, {0, files, 0, 8}) == -14 && raw(O::prlimit64, {0, files, 8, 0}) == -14);
    // Rules: soft above hard, the table's size, what nothing enforces.
    CHECK(set(files, 9, 8) == -22 && set(files, open_max, open_max + 1) == -1 && get(files, open_max, open_max));
    CHECK(
        set(4, 0, most) == 0 && set(4, most, most) == 0 && get(4, most, most) && set(4, 0, most) == 0
        && set(0, 5, 5) == 0 && get(0, 5, 5) && set(0, most, most) == 0
    );
    // Old and new in one call.
    put(8, 6, open_max);
    CHECK(raw(O::prlimit64, {0, files, in, out}) == 0 && got(8, false) == open_max && get(files, 6, open_max));
    // The soft limit bounds every number handed out; a child inherits it.
    auto child = kernel.posix().fork(parent);
    CHECK(
        child && raw(O::prlimit64, {child.value(), files, 0, out}) == 0 && got(8, false) == 6
        && kernel.posix().activate(child.value())
    );
    pid = child.value();
    CHECK(get(files, 6, open_max));
    std::array<posix::Fd, 8> opened{};
    usize count = 0;
    for (;;)
    {
        auto next = kernel.posix().open("/", posix::o_RDONLY | posix::o_DIRECTORY);
        if (!next)
        {
            CHECK(next.status().code() == StatusCode::process_file_limit);
            break;
        }
        CHECK(next.value() < 6 && count < opened.size());
        opened[count++] = next.value();
    }
    CHECK(count && !kernel.posix().pipe());
    const auto held = static_cast<u64>(static_cast<u32>(opened[0]));
    CHECK(raw(O::dup, {held, 0, 0, 0}) == -24 && raw(O::dup3, {held, 6, 0, 0}) == -9);
    const auto control = Codec::syscall_number(O::fcntl64) ? O::fcntl64 : O::fcntl;
    CHECK(raw(control, {held, 0, 6, 0}) == -22 && raw(control, {held, 0, 5, 0}) == -24);
    // What needs no new number works at the limit: the same descriptor, a path.
    if (Codec::syscall_number(O::dup2))
    {
        CHECK(set(files, 1, open_max) == 0 && held >= 1);
        CHECK(raw(O::dup2, {held, held, 0, 0}) == static_cast<i64>(held) && raw(O::dup2, {held, 6, 0, 0}) == -9);
        CHECK(raw(O::dup3, {held, held, 0, 0}) == -22 && set(files, 6, open_max) == 0);
    }
    CHECK(!kernel.posix().open("/", posix::o_RDONLY | posix::o_DIRECTORY));
    CHECK(kernel.posix().truncate("/", 0).code() == StatusCode::is_directory);
    CHECK(kernel.posix().truncate("/absent", 0).code() == StatusCode::not_found);
    CHECK(set(files, 7, 7) == 0 && raw(O::dup, {held, 0, 0, 0}) == 6 && set(files, 7, open_max) == 0);
    CHECK(kernel.posix().exit(pid, 3) && kernel.posix().activate(parent));
    pid = parent;
    CHECK(kernel.posix().wait(parent, child.value()).value() == 3);
    CHECK(get(files, 6, open_max) && set(files, open_max, open_max) == 0);
    // The calls with the profile's word.
    constexpr u64 fits = word == 8 ? most : mips ? 0x7fffffff : 0xffffffff;
    for (const auto operation : {O::getrlimit, O::ugetrlimit})
    {
        if (!Codec::syscall_number(operation))
        {
            continue;
        }
        const u64 saturated = word == 4 && operation == O::getrlimit ? 0x7fffffff : fits;
        CHECK(raw(operation, {3, out, 0, 0}) == 0 && got(word, false) == 8u << 20 && got(word, true) == saturated);
        CHECK(raw(operation, {files, out, 0, 0}) == 0 && got(word, false) == open_max);
        CHECK(raw(operation, {files, 0, 0, 0}) == -14 && raw(operation, {16, out, 0, 0}) == -22);
    }
    if (Codec::syscall_number(O::setrlimit))
    {
        put(word, 1u << 20, fits);
        CHECK(raw(O::setrlimit, {3, in, 0, 0}) == 0 && get(3, 1u << 20, most));
        CHECK(raw(O::setrlimit, {3, 0, 0, 0}) == -14);
        // MIPS names unlimited 0x7fffffff; the numbers above it are limits.
        put(word, 1u << 20, fits - 1);
        CHECK(raw(O::setrlimit, {2, in, 0, 0}) == 0 && get(2, 1u << 20, fits - 1) && set(2, most, most) == 0);
        if (mips && word == 4)
        {
            put(word, 0x80000000, 0xffffffff);
            CHECK(raw(O::setrlimit, {2, in, 0, 0}) == 0 && get(2, 0x80000000, 0xffffffff));
            CHECK(raw(O::getrlimit, {2, out, 0, 0}) == 0 && got(word, false) == 0x80000000);
            CHECK(set(2, most, most) == 0);
        }
    }
    // A 32-bit Linux keeps a limit in its word.
    for (const u64 value : {u64{0xfffffffe}, u64{0xffffffff}, u64{0x100000000}})
    {
        const u64 kept = word == 4 && value >= 0xffffffff ? most : value;
        CHECK(set(2, value, value) == 0 && get(2, kept, kept) && set(2, most, most) == 0);
    }
    // A thread names its process's limits by its own number.
    auto& scheduler = kernel.scheduler();
    auto sibling = scheduler.create_thread(pid, kernel.arch().make_user_context({hw::user_begin, hw::user_end - 8192}));
    CHECK(sibling && sibling.value() != pid);
    CHECK(raw(O::prlimit64, {sibling.value(), files, 0, out}) == 0 && got(8, false) == open_max);
    CHECK(raw(O::prlimit64, {~u64{0}, files, 0, out}) == -3);
    CHECK(scheduler.exit_thread(pid, sibling.value(), 0));
    CHECK(raw(O::prlimit64, {sibling.value() + 1, files, 0, out}) == -3);
    CHECK(set(3, 8u << 20, most) == 0);
    std::printf("PASS Linux resource limits %s: numbers, layouts, rules, open files, fork\n", Codec::profile.name);
}

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    auto made = kernel.scheduler().create_user_process(
        "umask-adapter",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(made && kernel.posix().activate(made.value()));
    mask<lu::Profile::i386>(kernel, made.value(), 7, 4);
    mask<lu::Profile::x86_64>(kernel, made.value(), 14, 9);
    mask<lu::Profile::aarch64>(kernel, made.value(), 8, 0);
    mask<lu::Profile::arm32>(kernel, made.value(), 7, 0);
    mask<lu::Profile::rv64>(kernel, made.value(), 17, 10);
    mask<lu::Profile::rv32>(kernel, made.value(), 17, 10);
    mask<lu::Profile::loongarch64>(kernel, made.value(), 11, 4);
    mask<lu::Profile::mips>(kernel, made.value(), 2, 4);
    mask<lu::Profile::mips64>(kernel, made.value(), 2, 4);
    mask<lu::Profile::ppc>(kernel, made.value(), 0, 3);
    limits<lu::Profile::i386>(kernel, made.value(), 7, {4, 6, 5, 1});
    limits<lu::Profile::x86_64>(kernel, made.value(), 14, {9, 10, 11, 5});
    limits<lu::Profile::aarch64>(kernel, made.value(), 8, {0, 1, 2, 3});
    limits<lu::Profile::arm32>(kernel, made.value(), 7, {0, 1, 2, 3});
    limits<lu::Profile::rv64>(kernel, made.value(), 17, {10, 11, 12, 13});
    limits<lu::Profile::rv32>(kernel, made.value(), 17, {10, 11, 12, 13});
    limits<lu::Profile::loongarch64>(kernel, made.value(), 11, {4, 5, 6, 7});
    limits<lu::Profile::mips>(kernel, made.value(), 2, {4, 5, 6, 7});
    limits<lu::Profile::mips64>(kernel, made.value(), 2, {4, 5, 6, 7});
    limits<lu::Profile::ppc>(kernel, made.value(), 0, {3, 4, 5, 6});
}
