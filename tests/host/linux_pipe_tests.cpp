#include "unavailable_realtime.hpp"
// Actual Linux adapter/common native copy boundary with hosted mappings only.
#include "native_runtime_units.hpp"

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
usize outputs{}, output_bytes{};
bool fail_output{};
usize fail_output_at{};
posix::PosixService* replace_on_input{};
i32 source{}, target{};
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
    if (auto* service = std::exchange(mock::replace_on_input, nullptr))
    {
        CHECK(service->duplicate_to(mock::source, mock::target));
    }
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
    mock::output_bytes = size;
    if (mock::fail_output || (mock::fail_output_at && mock::outputs == mock::fail_output_at)
        || !user_range(s, address, size, true))
    {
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

namespace
{
usize descriptor_count(const sched::ProcessResources& resources)
{
    usize count = 0;
    for (i32 fd = 0; fd < static_cast<i32>(posix::max_open_files); ++fd)
    {
        count += resources.files.contains(fd);
    }
    return count;
}

#include "linux_sysv_calls.hpp"

template <lu::Profile P>
void pipes(Kernel& kernel, sched::ProcessId pid, usize number_slot, std::array<usize, 4> slots)
{
    using Flags = lu::OpenCodec<P>;
    constexpr uptr output = hw::user_begin + 128;
    auto& resources = kernel.scheduler().find(pid)->resources();
    const usize original_descriptions = kernel.scheduler().open_description_count();
    hw::UserFrame returned_frame{};
    auto call = [&](lu::Operation operation, std::array<uptr, 4> arguments, uptr fifth = 0)
    {
        auto number = lu::Codec<P>::syscall_number(operation);
        CHECK(number);
        hw::UserFrame frame{};
        frame.registers[number_slot] = *number;
        for (usize i = 0; i < arguments.size(); ++i)
        {
            frame.registers[slots[i]] = arguments[i];
        }
        if (operation == lu::Operation::ipc || operation == lu::Operation::msgrcv)
        {
            if constexpr (P == lu::Profile::mips)
            {
                frame.sp = hw::user_begin + 512;
                lu::SysvWire::target<P>().store(reinterpret_cast<u8*>(mock::memory.data() + 528), fifth, 4);
            }
            else
            {
                constexpr usize slot = P == lu::Profile::i386     ? 0
                                       : P == lu::Profile::x86_64 ? 7
                                                                  : lu::Codec<P>::profile.argument_registers[4];
                frame.registers[slot] = fifth;
            }
        }
        bool done = true;
        const i64 result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            done,
            [&](hw::Syscall request, bool& complete) { return native::dispatch(kernel, pid, request, complete); }
        );
        CHECK(done && user::linux_bootstrap::complete<P>(frame, result));
        const auto returned = lu::NativeBridge<P>::decode_return(frame);
        CHECK(returned);
        if (result >= 0)
        {
            CHECK(!returned.value().error && returned.value().value == static_cast<u64>(result));
        }
        else
        {
            const auto expected = result == -42   ? *lu::Codec<P>::errno_number(lu::Error::e_nomsg)
                                  : result == -75 ? *lu::Codec<P>::errno_number(lu::Error::e_overflow)
                                                  : static_cast<u32>(-result);
            CHECK(returned.value().error == expected);
        }
        returned_frame = frame;
        return result;
    };
    auto clean = [&]
    {
        CHECK(descriptor_count(resources) == 3);
        CHECK(kernel.scheduler().open_description_count() == original_descriptions);
    };
    auto close = [&](i32 fd) { CHECK(call(lu::Operation::close, {static_cast<uptr>(fd), 0, 0, 0}) == 0); };
    auto pair = [&]
    {
        std::array<i32, 2> values{};
        for (usize fd = 0; fd < 2; ++fd)
        {
            for (usize i = 0; i < 4; ++i)
            {
                const auto byte = static_cast<u8>(mock::memory[128 + 4 * fd + i]);
                const auto shift = lu::Codec<P>::profile.big_endian ? 3 - i : i;
                values[fd] |= static_cast<i32>(static_cast<u32>(byte) << (8 * shift));
            }
        }
        CHECK(mock::memory[127] == std::byte{0x55} && mock::memory[136] == std::byte{0x55});
        return values;
    };
    const auto fcntl =
        lu::Codec<P>::syscall_number(lu::Operation::fcntl64) ? lu::Operation::fcntl64 : lu::Operation::fcntl;
    const auto before_output = mock::outputs;
    CHECK(call(lu::Operation::pipe2, {0, Flags::append, 0, 0}) == -22);
    CHECK(call(lu::Operation::pipe2, {0, 0, 0, 0}) == -14);
    CHECK(call(lu::Operation::pipe2, {hw::user_begin + mock::memory.size() - 4, 0, 0, 0}) == -14);
    mock::forbidden = output + 7;
    CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == -14);
    mock::forbidden = 0;
    CHECK(mock::outputs == before_output + 3);
    clean();
    mock::fail_output = true;
    for (usize i = 0; i < 80; ++i)
    {
        CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == -14);
        clean();
    }
    mock::fail_output = false;
    mock::memory.fill(std::byte{0x55});
    CHECK(call(lu::Operation::pipe2, {output, Flags::nonblock | Flags::cloexec, 0, 0}) == 0);
    auto fds = pair();
    CHECK(fds[0] == 3 && fds[1] == 4);
    CHECK(call(fcntl, {3, 1, 0, 0}) == 1 && call(fcntl, {4, 1, 0, 0}) == 1);
    CHECK(call(fcntl, {3, 3, 0, 0}) == Flags::nonblock && call(fcntl, {4, 3, 0, 0}) == (Flags::nonblock | 1));
    constexpr uptr data = hw::user_begin + 256;
    using Pipe = lu::PipeCodec<P>;
    using Lock = user::native::RecordLockCodec<P>;
    constexpr u32 query = Lock::narrow ? Lock::get64 : Lock::get;
    constexpr u32 set = Lock::narrow ? Lock::get64 + 1 : 6;
    constexpr usize start = P == lu::Profile::i386 ? 4 : 8;
    std::array<u8, 32> flock{};
    auto lockfield = [&](usize offset, usize width, u64 value)
    {
        lu::UnixPathCodec<P>::store(std::span<u8>{flock}.subspan(offset, width), value);
        std::memcpy(mock::memory.data() + 256, flock.data(), flock.size());
    };
    if constexpr (P == lu::Profile::mips)
    {
        // O32 legacy locks have a system ID and four untouched padding words.
        std::memset(mock::memory.data() + 256, 0, 36);
        std::memset(mock::memory.data() + 272, 0x5a, 20);
        mock::forbidden = data + 16;
        CHECK(call(fcntl, {4, 6, data}) == -14);
        CHECK(call(fcntl, {4, Lock::get, data}) == -14);
        mock::forbidden = 0;
        CHECK(call(fcntl, {4, Lock::get, data}) == 0 && mock::output_bytes == 36);
        for (usize i = 16; i < 36; ++i)
        {
            CHECK(mock::memory[256 + i] == std::byte{0x5a});
        }
    }
    lockfield(0, 2, 1);
    lockfield(start, 8, 15);
    lockfield(start + 8, 8, static_cast<u64>(-5));
    CHECK(call(fcntl, {3, set, data}) == -9);
    CHECK(call(fcntl, {4, set, data}) == 0);
    CHECK(call(fcntl, {3, query, data}) == 0);
    CHECK(lu::UnixPathCodec<P>::load({reinterpret_cast<u8*>(mock::memory.data()) + 256, 2}) == 2);
    static sched::ProcessResources other;
    const auto key = sched::lock_file_key(
        resources.files.entry(3)->description,
        *kernel.scheduler().open_description(resources.files.entry(3)->description)
    );
    sched::RecordLock conflict{key, 123, &other, 0, 20, 1};
    CHECK(kernel.scheduler().record_lock(conflict, true, false));
    CHECK(conflict.pid == pid && conflict.first == 10 && conflict.last == 14);
    auto duplicate = kernel.posix().duplicate(3);
    CHECK(duplicate && kernel.posix().close(duplicate.value()));
    conflict = {key, 123, &other, 0, 20, 1};
    CHECK(kernel.scheduler().record_lock(conflict, true, false) && conflict.type == 2);
    // The OFD commands always carry 64-bit offsets, including on O32.
    {
        constexpr usize owner = start + 16;
        auto record = [&](u16 type, i64 offset = 0, i64 length = 0)
        {
            flock.fill(0);
            lockfield(0, 2, type);
            lockfield(start, 8, offset);
            lockfield(start + 8, 8, length);
        };
        auto field = [&](usize at, usize n)
        { return lu::UnixPathCodec<P>::load({reinterpret_cast<const u8*>(mock::memory.data()) + 256 + at, n}); };
        auto& service = kernel.posix();
        auto file = service.open("/ofd-model", posix::o_CREAT | posix::o_RDWR, 0600);
        CHECK(file);
        auto alias = service.duplicate(file.value());
        auto reopen = service.open("/ofd-model", posix::o_RDWR);
        CHECK(alias && reopen);
        const auto a = static_cast<uptr>(file.value()), b = static_cast<uptr>(alias.value());
        const auto c = static_cast<uptr>(reopen.value());
        constexpr usize bytes = P == lu::Profile::i386 ? 24 : 32;
        record(2);
        mock::forbidden = data + bytes - 1;
        CHECK(call(fcntl, {a, 36, data}) == -14);
        mock::forbidden = data + bytes;
        CHECK(call(fcntl, {a, 36, data}) == 0 && field(0, 2) == 2);
        CHECK(mock::output_bytes == bytes);
        mock::forbidden = 0;
        record(1);
        lockfield(owner, 4, 1);
        for (uptr command : {36, 37, 38})
        {
            CHECK(call(fcntl, {a, command, data}) == -22);
        }
        record(1, -1);
        CHECK(call(fcntl, {a, 37, data}) == -22);
        record(1, __INT64_MAX__, 2);
        CHECK(call(fcntl, {a, 37, data}) == -75);
        constexpr i64 base = i64{1} << 34;
        record(1, base + 20, -20);
        CHECK(call(fcntl, {a, 37, data}) == 0);
        CHECK(call(fcntl, {c, 37, data}) == -11 && call(fcntl, {b, set, data}) == -11);
        CHECK(call(fcntl, {b, 36, data}) == 0 && field(0, 2) == 2);
        record(2, base + 5, 5);
        CHECK(call(fcntl, {b, 37, data}) == 0);
        record(0, base + 5, 5);
        CHECK(call(fcntl, {c, set, data}) == 0);
        record(1, base + 5, 1);
        CHECK(call(fcntl, {a, 36, data}) == 0 && field(owner, 4) == pid && field(0, 2) == 0);
        record(1, base + 10, 1);
        CHECK(call(fcntl, {a, query, data}) == 0 && field(owner, 4) == 0xffffffffu);
        CHECK(field(start, 8) == base + 10 && field(start + 8, 8) == 10);
        close(file.value());
        record(1, base + 5, 5);
        CHECK(call(fcntl, {b, 36, data}) == 0 && field(0, 2) == 2);
        record(0, base);
        CHECK(call(fcntl, {c, 36, data}) == 0 && field(0, 2) == 1 && field(owner, 4) == 0xffffffffu);
        CHECK(field(start, 8) == base && field(start + 8, 8) == 5);
        record(0, base);
        CHECK(call(fcntl, {b, 38, data}) == 0 && call(fcntl, {c, 37, data}) == 0);
        record(1, base);
        CHECK(call(fcntl, {c, 37, data}) == -11);
        close(alias.value());
        CHECK(call(fcntl, {c, 37, data}) == 0);
        // dup2 in the copy-in window must not redirect the lock. Keep
        // the original alive through c and query it from another open.
        auto other_open = service.open("/ofd-model", posix::o_RDWR);
        auto target = service.duplicate(reopen.value());
        CHECK(other_open && target);
        record(1, 0, 1);
        mock::source = other_open.value();
        mock::target = target.value();
        mock::replace_on_input = &service;
        CHECK(call(fcntl, {static_cast<uptr>(target.value()), 37, data}) == 0 && !mock::replace_on_input);
        CHECK(call(fcntl, {static_cast<uptr>(other_open.value()), 36, data}) == 0 && field(owner, 4) == 0xffffffffu);
        close(target.value());
        close(reopen.value());
        close(other_open.value());
    }
    CHECK(call(fcntl, {4, 1032}) == 65536);
    CHECK(call(fcntl, {3, 1031, 4097}) == 8192);
    CHECK(call(fcntl, {4, 1031, 65537}) == -1);
    CHECK(call(fcntl, {3, 1031, 0xffffffffu}) == -22);
    CHECK(call(fcntl, {1, 1032}) == -9);
    CHECK(call(lu::Operation::ioctl, {3, Pipe::fionbio, 0}) == -14);
    std::memset(mock::memory.data() + 256, 0, 4);
    CHECK(call(lu::Operation::ioctl, {3, Pipe::fionbio, data}) == 0);
    CHECK(call(fcntl, {3, 3}) == 0);
    {
        auto alias = kernel.posix().duplicate(3);
        CHECK(alias);
        const auto shared = kernel.scheduler().pin_descriptor(resources, alias.value(), true);
        CHECK(shared && shared->flags.snapshot() == 0);
        CHECK(call(fcntl, {3, 4, Flags::append}) == 0);
        mock::memory[256] = std::byte{1};
        CHECK(call(lu::Operation::ioctl, {static_cast<u64>(alias.value()), Pipe::fionbio, data}) == 0);
        CHECK(shared->flags.snapshot() == (posix::o_APPEND | posix::o_NONBLOCK));
        CHECK(call(fcntl, {3, 3}) == (Flags::append | Flags::nonblock));
        CHECK(call(fcntl, {3, 4, Flags::nonblock}) == 0);
        CHECK(shared->flags.snapshot() == posix::o_NONBLOCK);
        CHECK(kernel.posix().close(alias.value()));
    }
    const auto info = kernel.posix().fstat(3);
    CHECK(info && info.value().attributes.inode == kernel.posix().fstat(4).value().attributes.inode);
    std::array<u8, 256> stat{};
    CHECK(lu::StatCodec<P>::encode(info.value(), lu::StatLayout::statx, stat));
    CHECK(lu::UnixPathCodec<P>::load(std::span<u8>{stat}.subspan(28, 2)) == (fs::mode_fifo | 0600u));
    std::array<std::byte, 8192> block{};
    for (usize i = 0; i < block.size(); ++i)
    {
        block[i] = static_cast<std::byte>(i % 251);
    }
    CHECK(kernel.posix().write(4, std::span{block}.first(8191)).value() == 8191);
    CHECK(kernel.posix().write(4, std::span{block}.first(2)).status().code() == StatusCode::would_block);
    CHECK(call(fcntl, {3, 1031, 4096}) == -16);
    CHECK(call(lu::Operation::ioctl, {4, Pipe::fionread, data}) == 0);
    CHECK(lu::UnixPathCodec<P>::load({reinterpret_cast<u8*>(mock::memory.data()) + 256, 4}) == 8191);
    std::array<std::byte, 8192> got{};
    CHECK(kernel.posix().read(3, got).value() == 8191);
    CHECK(std::memcmp(block.data(), got.data(), 8191) == 0);
    std::memcpy(mock::memory.data(), block.data(), block.size());
    CHECK(call(lu::Operation::write, {4, hw::user_begin, block.size(), 0}) == 8192);
    CHECK(kernel.posix().read(3, got).value() == 8192 && block == got);
    CHECK(call(fcntl, {3, 1031, 0}) == 4096);
    CHECK(call(lu::Operation::read, {3, data, 1, 0}) == -11);
    mock::memory[256] = std::byte{'p'};
    CHECK(call(lu::Operation::write, {4, data, 1, 0}) == 1);
    mock::memory[256] = std::byte{};
    CHECK(call(lu::Operation::read, {3, data, 1, 0}) == 1 && mock::memory[256] == std::byte{'p'});
    CHECK(call(lu::Operation::dup, {4, 0, 0, 0}) == 5);
    CHECK(call(fcntl, {5, 1, 0, 0}) == 0);
    close(4);
    CHECK(call(lu::Operation::read, {3, data, 1, 0}) == -11);
    close(5);
    CHECK(call(lu::Operation::read, {3, data, 1, 0}) == 0);
    close(3);
    clean();
    CHECK(call(lu::Operation::pipe2, {output, Flags::nonblock, 0, 0}) == 0);
    close(3);
    CHECK(call(lu::Operation::write, {4, data, 1, 0}) == -32); // errno only; no SIGPIPE delivery claim.
    CHECK(call(lu::Operation::write, {4, data, 0, 0}) == 0);
    close(4);
    clean();
    if (lu::Codec<P>::syscall_number(lu::Operation::pipe))
    {
        mock::memory.fill(std::byte{0x55});
        const auto copies = mock::copies, outputs = mock::outputs;
        constexpr bool registers = lu::PipeCodec<P>::register_pair;
        CHECK(call(lu::Operation::pipe, {registers ? 0 : output, ~uptr{0}, ~uptr{0}, ~uptr{0}}) == (registers ? 3 : 0));
        if constexpr (registers)
        {
            CHECK(returned_frame.registers[3] == 4 && returned_frame.registers[7] == 0);
            CHECK(mock::outputs == outputs && mock::copies == copies && mock::memory[128] == std::byte{0x55});
        }
        else
        {
            CHECK((pair() == std::array<i32, 2>{3, 4}));
        }
        close(3);
        close(4);
        clean();
        if constexpr (!registers)
        {
            mock::fail_output = true;
            CHECK(call(lu::Operation::pipe, {output, 0, 0, 0}) == -14);
            mock::fail_output = false;
            clean();
        }
    }
    if constexpr (lu::Codec<P>::profile.word_bytes == 8)
    {
        CHECK(call(lu::Operation::pipe2, {output, (uptr{1} << 32) | Flags::nonblock, 0, 0}) == 0);
        CHECK(call(fcntl, {3, 3, 0, 0}) == Flags::nonblock);
        close(3);
        close(4);
        clean();
    }
    std::array<i32, sched::max_process_fds - 4> held{};
    for (auto& fd : held)
    {
        auto result = kernel.posix().duplicate(1);
        CHECK(result);
        fd = result.value();
    }
    const auto descriptions = kernel.scheduler().open_description_count();
    CHECK(descriptor_count(resources) == sched::max_process_fds - 1);
    CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == -24);
    const auto failed_outputs = mock::outputs;
    CHECK(call(lu::Operation::pipe2, {0, 0, 0, 0}) == -24);
    CHECK(mock::outputs == failed_outputs);
    CHECK(
        descriptor_count(resources) == sched::max_process_fds - 1
        && kernel.scheduler().open_description_count() == descriptions
    );
    std::array<u16, sched::max_open_descriptions> global_descriptions{};
    usize held_descriptions = 0;
    for (;;)
    {
        auto made = kernel.scheduler().allocate_description({});
        if (!made)
        {
            CHECK(made.status().code() == StatusCode::system_file_limit);
            break;
        }
        CHECK(held_descriptions < global_descriptions.size());
        global_descriptions[held_descriptions++] = made.value();
        CHECK(kernel.scheduler().retain_description(made.value()));
    }
    CHECK(call(lu::Operation::pipe2, {0, 0, 0, 0}) == -23);
    CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == -23);
    CHECK(call(lu::Operation::pipe2, {0, Flags::append, 0, 0}) == -22);
    CHECK(mock::outputs == failed_outputs && descriptor_count(resources) == sched::max_process_fds - 1);
    while (held_descriptions)
    {
        CHECK(kernel.scheduler().release_description(global_descriptions[--held_descriptions]));
    }
    static std::array<
        sched::ProcessResources,
        (sched::max_process_pipes + sched::max_process_fds / 2 - 1) / (sched::max_process_fds / 2)>
        holders;
    holders = {};
    for (usize i = 0; i < sched::max_process_pipes; ++i)
    {
        CHECK(kernel.scheduler().create_pipe(holders[i / (sched::max_process_fds / 2)]));
    }
    CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == -23);
    CHECK(call(lu::Operation::pipe2, {0, 0, 0, 0}) == -23);
    CHECK(mock::outputs == failed_outputs && descriptor_count(resources) == sched::max_process_fds - 1);
    for (i32 fd = 0; fd < static_cast<i32>(sched::max_process_fds); ++fd)
    {
        for (auto& holder : holders)
        {
            if (holder.files.contains(fd))
            {
                CHECK(kernel.scheduler().close_descriptor(holder, fd));
            }
        }
    }
    CHECK(kernel.scheduler().open_description_count() == descriptions);
    if constexpr (lu::PipeCodec<P>::register_pair)
    {
        CHECK(call(lu::Operation::pipe, {0, 0, 0, 0}) == -24);
        CHECK(returned_frame.registers[7] == 1);
    }
    for (auto fd : held)
    {
        close(fd);
    }
    CHECK(call(lu::Operation::pipe2, {output, 0, 0, 0}) == 0);
    close(3);
    close(4);
    clean();
    sysv_calls<P>(call);
    std::printf(
        "PASS Linux pipes %s: target codec, two-register ABI, flags, EAGAIN/EOF/EPIPE, references, copy rollback and "
        "capacity\n",
        lu::Codec<P>::profile.name
    );
}

void native_fallback(Kernel& kernel, sched::ProcessId pid)
{
    const auto before = kernel.scheduler().open_description_count();
    bool complete = true;
    hw::Syscall request{
        static_cast<uptr>(syscall::Number::pipe2),
        {hw::user_begin + 128, posix::o_NONBLOCK | posix::o_CLOEXEC, 0, 0, 0, 0}
    };
    mock::fail_output = true;
    for (usize i = 0; i < 80; ++i)
    {
        CHECK(native::dispatch(kernel, pid, request, complete) == -14 && complete);
        CHECK(descriptor_count(kernel.scheduler().find(pid)->resources()) == 3);
        CHECK(kernel.scheduler().open_description_count() == before);
    }
    mock::fail_output = false;
    CHECK(native::dispatch(kernel, pid, request, complete) == 0);
    std::array<i32, 2> fds{};
    std::memcpy(fds.data(), mock::memory.data() + 128, sizeof(fds));
    CHECK((fds == std::array<i32, 2>{3, 4}));
    CHECK(kernel.posix().fcntl(3, posix::f_GETFD, 0).value() == 1);
    CHECK(kernel.posix().close(3) && kernel.posix().close(4));
    CHECK(kernel.scheduler().open_description_count() == before);
}

template <lu::Profile P>
void socket_pairs(Kernel& kernel, sched::ProcessId pid, usize number_slot, std::array<usize, 4> slots)
{
    using Sockets = lu::SocketPairCodec<P>;
    using Flags = lu::OpenCodec<P>;
    constexpr uptr output = hw::user_begin + 128;
    const auto before = kernel.scheduler().open_description_count();
    auto call = [&](u32 number, std::array<uptr, 4> arguments)
    {
        hw::UserFrame frame{};
        frame.registers[number_slot] = number;
        for (usize i = 0; i < arguments.size(); ++i)
        {
            frame.registers[slots[i]] = arguments[i];
        }
        bool complete = true;
        const auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            complete,
            [&](hw::Syscall request, bool& done) { return native::dispatch(kernel, pid, request, done); }
        );
        CHECK(complete && user::linux_bootstrap::complete<P>(frame, result));
        return result;
    };
    hw::UserFrame route{};
    route.registers[number_slot] = Sockets::numbers.direct;
    CHECK(native::linux_udp_immediate_operation_for_frame<P>(route) == native::LinuxUdpImmediateOperation::none);
    if constexpr (Sockets::numbers.legacy_socketcall != 0)
    {
        route.registers[number_slot] = Sockets::numbers.legacy_socketcall;
        route.registers[slots[0]] = 8;
        const auto copies = mock::copies;
        CHECK(native::linux_udp_immediate_operation_for_frame<P>(route) == native::LinuxUdpImmediateOperation::none);
        CHECK(mock::copies == copies);
        route.registers[slots[0]] = 1;
        CHECK(
            native::linux_udp_immediate_operation_for_frame<P>(route) == native::LinuxUdpImmediateOperation::socketcall
        );
    }
    auto clean = [&]
    {
        CHECK(descriptor_count(kernel.scheduler().find(pid)->resources()) == 3);
        CHECK(kernel.scheduler().open_description_count() == before);
    };
    auto fds = [&]
    {
        std::array<i32, 2> result{};
        for (usize entry = 0; entry < 2; ++entry)
        {
            for (usize byte = 0; byte < 4; ++byte)
            {
                const usize shift = lu::Codec<P>::profile.big_endian ? 3 - byte : byte;
                result[entry] |=
                    static_cast<i32>(static_cast<u32>(mock::memory[128 + entry * 4 + byte]) << (8 * shift));
            }
        }
        return result;
    };
    auto close = [&]
    {
        CHECK(kernel.posix().close(3) && kernel.posix().close(4));
        clean();
    };
    CHECK(call(Sockets::numbers.direct, {2, Sockets::stream, 0, output}) == -97);
    CHECK(call(Sockets::numbers.direct, {1, 0, 0, output}) == -22);
    CHECK(call(Sockets::numbers.direct, {1, Sockets::stream, 1, output}) == -93);
    CHECK(call(Sockets::numbers.direct, {1, Sockets::stream, 0, 0}) == -14);
    clean();
    mock::fail_output = true;
    for (usize i = 0; i < 20; ++i)
    {
        CHECK(call(Sockets::numbers.direct, {1, Sockets::stream, 0, output}) == -14);
        clean();
    }
    mock::fail_output = false;
    mock::memory.fill(std::byte{0x55});
    CHECK(call(Sockets::numbers.direct, {1, Sockets::stream | Flags::nonblock | Flags::cloexec, 0, output}) == 0);
    CHECK((fds() == std::array<i32, 2>{3, 4}));
    CHECK(mock::memory[127] == std::byte{0x55} && mock::memory[136] == std::byte{0x55});
    CHECK(kernel.posix().fcntl(3, posix::f_GETFD, 0).value() == posix::fd_CLOEXEC);
    std::array<std::byte, 2> read{};
    const std::array<std::byte, 2> payload{std::byte{'a'}, std::byte{'b'}};
    CHECK(kernel.posix().write(3, payload).value() == 2);
    CHECK(kernel.posix().read(4, read).value() == 2 && read[0] == std::byte{'a'});
    // FIONBIO is not a pipe's request alone: asyncio sets its socket pair,
    // and curses its terminal, with it. Descriptor 0 is the console.
    for (const i32 fd : {3, 0})
    {
        const auto old = kernel.posix().fcntl(fd, posix::f_GETFL, 0).value();
        for (const u32 value : {0u, 2u})
        {
            lu::UnixPathCodec<P>::store({reinterpret_cast<u8*>(mock::memory.data()) + 256, 4}, value);
            const std::array<uptr, 4>
                arguments{static_cast<uptr>(fd), lu::PipeCodec<P>::fionbio, hw::user_begin + 256, 0};
            CHECK(call(lu::Codec<P>::syscall_number(lu::Operation::ioctl).value(), arguments) == 0);
            const auto want = static_cast<i64>(value ? posix::o_NONBLOCK : 0u);
            CHECK((kernel.posix().fcntl(fd, posix::f_GETFL, 0).value() & posix::o_NONBLOCK) == want);
        }
        CHECK(kernel.posix().fcntl(fd, posix::f_SETFL, static_cast<uptr>(old)));
    }
    close();
    if constexpr (Sockets::numbers.legacy_socketcall != 0)
    {
        constexpr uptr input = hw::user_begin + 384;
        const std::array<u32, 4> arguments{1, Sockets::stream, 0, static_cast<u32>(output)};
        for (usize entry = 0; entry < arguments.size(); ++entry)
        {
            for (usize byte = 0; byte < 4; ++byte)
            {
                const usize shift = lu::Codec<P>::profile.big_endian ? 3 - byte : byte;
                mock::memory[384 + entry * 4 + byte] = static_cast<std::byte>(arguments[entry] >> (8 * shift));
            }
        }
        CHECK(call(Sockets::numbers.legacy_socketcall, {7, input, 0, 0}) == -38);
        CHECK(call(Sockets::numbers.legacy_socketcall, {8, 0, 0, 0}) == -14);
        CHECK(call(Sockets::numbers.legacy_socketcall, {8, input, 0, 0}) == 0);
        CHECK((fds() == std::array<i32, 2>{3, 4}));
        route.registers[slots[0]] = 15;
        CHECK(native::linux_udp_immediate_operation_for_frame<P>(route) == native::LinuxUdpImmediateOperation::none);
        using Unix = lu::UnixPathCodec<P>;
        auto word = [](usize offset) { return std::span<u8>{reinterpret_cast<u8*>(mock::memory.data()) + offset, 4}; };
        for (auto option : {Unix::so_domain, Unix::so_protocol})
        {
            const std::array<u64, 5> args{3, Unix::sol_socket, option, output, output + 4};
            for (usize i = 0; i < args.size(); ++i)
            {
                Unix::store(word(384 + i * 4), args[i]);
            }
            Unix::store(word(132), 4);
            CHECK(call(Sockets::numbers.legacy_socketcall, {15, input, 0, 0}) == 0);
            CHECK(Unix::load(word(128)) == (option == Unix::so_domain ? 1u : 0u) && Unix::load(word(132)) == 4);
        }
        close();
    }
    std::printf(
        "PASS Linux AF_UNIX socketpair %s: direct/legacy ABI, target endian, flags and rollback\n",
        lu::Codec<P>::profile.name
    );
}

#include "linux_unix_message_cases.hpp"
} // namespace

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    // Leave enough object quota to exercise ENFILE before frame exhaustion.
    const memory::MemoryRegion arena{
        reinterpret_cast<uptr>(native::physical_pages.data()),
        sizeof(native::physical_pages),
        memory::RegionType::usable
    };
    CHECK(native::native_frames.initialize({&arena, 1}, hw::page_size, native::native_frame_metadata.bytes));
    CHECK(
        native::page_pool.activate(
            native::native_frames,
            native::NativePagePool::Source::linker_reserved,
            native::hosted_page_count - 1
        )
    );
    kernel.scheduler().bind_pipe_pages(native::page_pool);
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    const auto made = kernel.scheduler().create_user_process("pipe-adapter", context);
    CHECK(made && kernel.posix().activate(made.value()));
    const auto pid = made.value();
    {
        auto& scheduler = kernel.scheduler();
        auto& service = kernel.posix();
        auto& resources = scheduler.find(pid)->resources();
        const auto pipe_id = [&](i32 fd)
        { return scheduler.open_description(resources.files.entry(fd)->description)->pipe; };
        // Descriptor leaves remain until teardown. Prime the one used by this workload.
        CHECK(resources.files.ensure(33, &native::page_pool, &resources.files_lock));
        const auto baseline = native::page_pool.object_count();
        std::array<i32, 33> readers{};
        for (usize i = 0; i < readers.size(); ++i)
        {
            const auto ends = service.pipe();
            CHECK(ends);
            readers[i] = ends.value()[0];
            CHECK(service.close(ends.value()[1]));
            CHECK(scheduler.pipe_size(pipe_id(readers[i])).value() == (i == 32 ? 4096 : 65536));
        }
        // Five free bootstrap descriptions, then four readers per page.
        CHECK(native::page_pool.object_count() == baseline + (readers.size() - 5) / 4);
        CHECK(scheduler.pipe_size(pipe_id(readers.back()), 8192).status().code() == StatusCode::permission);
        CHECK(service.close(readers[0]));
        CHECK(scheduler.pipe_size(pipe_id(readers.back()), 65536).value() == 65536);
        for (usize i = 1; i < readers.size(); ++i)
        {
            CHECK(service.close(readers[i]));
        }
        const auto ends = service.pipe();
        CHECK(ends);
        const auto reader = ends.value()[0], writer = ends.value()[1];
        static std::array<std::byte, 65536> in{}, out{};
        for (usize i = 0; i < in.size(); ++i)
        {
            in[i] = static_cast<std::byte>(i % 251);
        }
        CHECK(service.write(writer, in).value() == in.size());
        CHECK(native::page_pool.object_count() == baseline + 15);
        CHECK(service.read(reader, std::span{out}.first(65000)).value() == 65000);
        CHECK(scheduler.pipe_size(pipe_id(reader), 4096).value() == 4096);
        CHECK(service.write(writer, std::span{in}.first(3560)).value() == 3560);
        CHECK(service.read(reader, out).value() == 4096);
        CHECK(!std::memcmp(out.data(), in.data() + 65000, 536) && !std::memcmp(out.data() + 536, in.data(), 3560));
        CHECK(native::page_pool.object_count() == baseline);
        CHECK(scheduler.pipe_size(pipe_id(reader), 65536).value() == 65536);
        CHECK(service.write(writer, in).value() == in.size());
        CHECK(service.close(reader) && service.close(writer));
        CHECK(native::page_pool.object_count() == baseline);
    }
    pipes<lu::Profile::i386>(kernel, pid, 7, {4, 6, 5, 1});
    pipes<lu::Profile::x86_64>(kernel, pid, 14, {9, 10, 11, 5});
    pipes<lu::Profile::aarch64>(kernel, pid, 8, {0, 1, 2, 3});
    pipes<lu::Profile::arm32>(kernel, pid, 7, {0, 1, 2, 3});
    pipes<lu::Profile::rv64>(kernel, pid, 17, {10, 11, 12, 13});
    pipes<lu::Profile::rv32>(kernel, pid, 17, {10, 11, 12, 13});
    pipes<lu::Profile::loongarch64>(kernel, pid, 11, {4, 5, 6, 7});
    pipes<lu::Profile::mips>(kernel, pid, 2, {4, 5, 6, 7});
    pipes<lu::Profile::mips64>(kernel, pid, 2, {4, 5, 6, 7});
    pipes<lu::Profile::ppc>(kernel, pid, 0, {3, 4, 5, 6});
    socket_pairs<lu::Profile::i386>(kernel, pid, 7, {4, 6, 5, 1});
    socket_pairs<lu::Profile::x86_64>(kernel, pid, 14, {9, 10, 11, 5});
    socket_pairs<lu::Profile::aarch64>(kernel, pid, 8, {0, 1, 2, 3});
    socket_pairs<lu::Profile::arm32>(kernel, pid, 7, {0, 1, 2, 3});
    socket_pairs<lu::Profile::rv64>(kernel, pid, 17, {10, 11, 12, 13});
    socket_pairs<lu::Profile::rv32>(kernel, pid, 17, {10, 11, 12, 13});
    socket_pairs<lu::Profile::loongarch64>(kernel, pid, 11, {4, 5, 6, 7});
    socket_pairs<lu::Profile::mips>(kernel, pid, 2, {4, 5, 6, 7});
    socket_pairs<lu::Profile::mips64>(kernel, pid, 2, {4, 5, 6, 7});
    socket_pairs<lu::Profile::ppc>(kernel, pid, 0, {3, 4, 5, 6});
    unix_messages<lu::Profile::i386>(kernel, pid, 7, {4, 6, 5, 1});
    unix_messages<lu::Profile::x86_64>(kernel, pid, 14, {9, 10, 11, 5});
    unix_messages<lu::Profile::aarch64>(kernel, pid, 8, {0, 1, 2, 3});
    unix_messages<lu::Profile::arm32>(kernel, pid, 7, {0, 1, 2, 3});
    unix_messages<lu::Profile::rv64>(kernel, pid, 17, {10, 11, 12, 13});
    unix_messages<lu::Profile::rv32>(kernel, pid, 17, {10, 11, 12, 13});
    unix_messages<lu::Profile::loongarch64>(kernel, pid, 11, {4, 5, 6, 7});
    unix_messages<lu::Profile::mips>(kernel, pid, 2, {4, 5, 6, 7});
    unix_messages<lu::Profile::mips64>(kernel, pid, 2, {4, 5, 6, 7});
    unix_messages<lu::Profile::ppc>(kernel, pid, 0, {3, 4, 5, 6});
    unix_messages<lu::configured_native_profile(), true>(kernel, pid, 0, {0, 0, 0, 0});
    native_fallback(kernel, pid);
}
