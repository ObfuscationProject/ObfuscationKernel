#define OK_SYSCALL_ORIGIN_MODEL 1
#ifdef OK_LINUX_DIFFERENTIAL
#define OK_NATIVE_SIGNAL_RUNTIME 1
#endif
#include "ok/arch/realtime.hpp"
#include "ok/fs/devfs.hpp"
// Model coverage only: the free path of the Linux file-I/O calls (route_linux
// and free_file_call, src/user/runtime/entry.cpp) against the kernel-lock
// path, which share the bodies of ok/user/linux_file_io.hpp, over all ten
// Linux profiles with a hosted mapping/copy backend. No guest executes; the
// hardware lane is the OS SMP stress gate.
#include "native_runtime_units.hpp"
#include "ok/fs/procfs.hpp"
#include "tcp_test_storage.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <utility>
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

namespace ok::user::native
{
// Gives a thread a live origin record, as its trapped Linux read leaves one.
struct SyscallOriginTestAccess
{
    static void live(SyscallOrigins& table, const sched::ThreadControlBlock& thread)
    {
        table.pool_ = const_cast<SyscallOrigins::Pool*>(thread.entry_stack.pool);
        auto& record = table.records_[thread.entry_stack.slot];
        record.identity.lease = thread.entry_stack;
        record.identity.pid = thread.owner;
        record.identity.tid = thread.tid;
        record.live = true;
    }

    static void clear(SyscallOrigins& table, const sched::ThreadControlBlock& thread, SyscallOrigins::Pool* pool)
    {
        table.records_[thread.entry_stack.slot] = {};
        table.pool_ = pool;
    }

    static SyscallOrigins::Pool* pool(SyscallOrigins& table)
    {
        return table.pool_;
    }
};
} // namespace ok::user::native

namespace mock
{
alignas(16) std::array<std::byte, 96 * 1024> memory{};
// The register the profile under test passes its first argument in, as the
// native trap decoder reports it.
ok::usize first_argument_slot{};
bool use_mapping_records{};
ok::uptr native_number{};
// Runs once after the next copy to user memory: between two chunks of a read.
std::function<void()> after_copy_out;
// Runs once after the next copy from user memory: before a chunk of a write.
std::function<void()> after_copy_in;
} // namespace mock

namespace ok::arch
{
// A fixed RTC paired with the stationary monotonic sample. Nothing here
// advances the clock or measures elapsed host time.
Result<time::EpochTime> realtime()
{
    if (!mock::use_mapping_records)
    {
        return Status::not_initialized("hosted RTC unavailable");
    }
    return time::EpochTime{1700000000, 42};
}

Result<time::MonotonicPoint> monotonic_sample()
{
    return time::MonotonicPoint{monotonic_nanoseconds().value(), 1};
}

Status set_realtime_now(time::EpochTime)
{
    return Status::unsupported();
}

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
#ifdef OK_LINUX_DIFFERENTIAL
    // In the VM comparisons the native mapping records are the translation model.
    if (mock::use_mapping_records)
    {
        return {};
    }
#endif
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
    space = {};
    return Status::success();
}

Result<Trap> enter(AddressSpace&, UserFrame&)
{
    return Status::unsupported();
}

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& view)
{
    if (!view.valid())
    {
        return Status::invalid_argument("hosted entry requires a live lease");
    }
    if (mock::use_mapping_records)
    {
        Trap trap{TrapKind::syscall, 256};
        trap.kernel_stack_pointer = view.lower();
        return trap;
    }
    return enter(space, frame);
}

UserFrame initial_frame(uptr pc, uptr sp)
{
    UserFrame f{};
    f.pc = pc;
    f.sp = sp;
    return f;
}

Syscall syscall(const UserFrame& f)
{
    if (mock::use_mapping_records)
    {
        return {
            f.registers[14],
            {f.registers[9], f.registers[10], f.registers[11], f.registers[5], f.registers[7], f.registers[6]}
        };
    }
    Syscall call{};
    call.number = mock::native_number;
    call.arguments[0] = f.registers[mock::first_argument_slot];
    return call;
}

void set_return_value(UserFrame& f, i64 v)
{
    f.registers[0] = static_cast<uptr>(v);
}

bool user_range(const AddressSpace&, uptr address, usize size, bool)
{
    return !size
           || (address >= user_begin && address - user_begin < mock::memory.size()
               && size <= mock::memory.size() - (address - user_begin));
}

Status copy_from_user(const AddressSpace& s, void* out, uptr address, usize size)
{
    if (!user_range(s, address, size, false))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(out, mock::memory.data() + address - user_begin, size);
    }
    if (auto hook = std::exchange(mock::after_copy_in, nullptr))
    {
        hook();
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& s, uptr address, const void* in, usize size)
{
    if (!user_range(s, address, size, true))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(mock::memory.data() + address - user_begin, in, size);
    }
    if (auto hook = std::exchange(mock::after_copy_out, nullptr))
    {
        hook();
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
// A regular file whose provider calls serialize themselves (as Ext4Node's
// operation gate does), so its calls route free; `concurrent` false models
// every other provider.
class MemoryNode final : public fs::Node
{
public:
    std::array<std::byte, 80 * 1024> bytes{};
    usize size{};
    usize syncs{};
    bool concurrent{true};
    fs::DisplayNode display{};
    std::function<void()> after_write;
    std::function<void()> inspect;

    std::string_view name() const override
    {
        return "file-io-model";
    }

    fs::Metadata metadata() const override
    {
        fs::Metadata info{};
        info.type = fs::NodeType::regular;
        info.size = size;
        return info;
    }

    Result<fs::FileBuffer> read(usize offset, usize count) const override
    {
        fs::FileBuffer out{};
        if (offset >= size)
        {
            return out;
        }
        out.size = count < size - offset ? count : size - offset;
        if (out.size > out.data.size())
        {
            out.size = out.data.size();
        }
        std::memcpy(out.data.data(), bytes.data() + offset, out.size);
        return out;
    }

    Status write(usize offset, std::span<const std::byte> data) override
    {
        if (offset > bytes.size() || data.size() > bytes.size() - offset)
        {
            return Status::no_space();
        }
        std::memcpy(bytes.data() + offset, data.data(), data.size());
        if (offset + data.size() > size)
        {
            size = offset + data.size();
        }
        if (auto hook = std::exchange(after_write, nullptr))
        {
            hook();
        }
        return Status::success();
    }

    Status sync() override
    {
        ++syncs;
        return Status::success();
    }

    fs::DisplayNode display_node() const override
    {
        return display;
    }

    bool concurrent_io() const override
    {
        if (inspect)
        {
            inspect();
        }
        return concurrent;
    }

    fs::Node* lookup(std::string_view) override
    {
        return nullptr;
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

constexpr uptr stack = hw::user_begin + 1024;
constexpr uptr input = hw::user_begin + 4096, output = hw::user_begin + 32768, record = hw::user_begin + 256;

template <lu::Profile P>
struct Model
{
    Kernel& kernel;
    sched::ProcessId pid;
    usize number_slot;
    std::array<usize, 6> slots;

    // The frame of `operation` with `args`; a 64-bit offset at `wide` goes
    // into the profile's register pair. MIPS O32 passes words 4 and 5 on
    // the user stack.
    hw::UserFrame frame(lu::Operation operation, std::array<u64, 6> args, int wide = -1) const
    {
        using Codec = lu::Codec<P>;
        auto number = Codec::syscall_number(operation);
        if (!number)
        {
            std::fprintf(
                stderr,
                "%s: no number for operation %u\n",
                Codec::profile.name,
                static_cast<unsigned>(operation)
            );
        }
        CHECK(number);
        hw::UserFrame f{};
        f.sp = stack;
        f.registers[number_slot] = *number;
        if (wide >= 0 && Codec::profile.word_bytes == 4)
        {
            const u64 value = args[static_cast<usize>(wide)];
            const usize first = Codec::profile.aligned_64bit_pairs ? 4 : 3;
            args[static_cast<usize>(wide)] = 0;
            args[first] = Codec::profile.big_endian ? value >> 32 : static_cast<u32>(value);
            args[first + 1] = Codec::profile.big_endian ? static_cast<u32>(value) : value >> 32;
        }
        for (usize i = 0; i < 6; ++i)
        {
            if constexpr (P == lu::Profile::mips)
            {
                if (i >= 4)
                {
                    for (usize byte = 0; byte < 4; ++byte)
                    {
                        mock::memory[1024 + i * 4 + byte] = static_cast<std::byte>(args[i] >> (8 * (3 - byte)));
                    }
                    continue;
                }
            }
            f.registers[slots[i]] = static_cast<uptr>(args[i]);
        }
        return f;
    }

    // The kernel-lock path: the Linux dispatcher and the native boundary.
    i64 locked(const hw::UserFrame& call)
    {
        auto f = call;
        bool done = true;
        const auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            f,
            done,
            [&](hw::Syscall request, bool& complete) { return native::dispatch(kernel, pid, request, complete); }
        );
        CHECK(done && user::linux_bootstrap::complete<P>(f, result));
        return result;
    }

    sched::ThreadControlBlock& thread()
    {
        return kernel.scheduler().find(pid)->leader();
    }

    // The step's route for the frame pending on the process's thread.
    native::SyscallRoute route(const hw::UserFrame& call)
    {
        auto& t = thread();
        t.native_frame = call;
        return native::route_linux<P>(kernel, *kernel.scheduler().find(pid), t);
    }

    // The free path: routed free as a file call, then free_file_call with the
    // caller bound, as the step runs it without the kernel lock.
    i64 free(const hw::UserFrame& call)
    {
        auto& process = *kernel.scheduler().find(pid);
        auto& t = thread();
        auto routed = route(call);
        if (routed.family != smp::KernelFamily::file_io || !routed.free || routed.bail_out)
        {
            std::fprintf(
                stderr,
                "%s: file call not routed free (family %u free %d bail %d)\n",
                lu::Codec<P>::profile.name,
                static_cast<unsigned>(routed.family),
                routed.free,
                routed.bail_out
            );
            std::abort();
        }
        t.syscall_pending = true;
        kernel.posix().bind_cpu_caller(0, process, t);
        bool complete = true;
        i64 result{};
        {
            const smp::FreeSyscallScope scope;
            result = native::free_file_call<P>(kernel, process, t, routed, true, complete);
        }
        kernel.posix().unbind_cpu_caller(0);
        native::drop_route_pin(routed);
        t.syscall_pending = false;
        CHECK(complete);
        return result;
    }

    // A file call the route sends to the kernel lock (a bail-out).
    void bails(const hw::UserFrame& call)
    {
        auto routed = route(call);
        CHECK(routed.family == smp::KernelFamily::file_io && !routed.free && routed.bail_out);
        native::drop_route_pin(routed);
    }
};

usize offset_of(Kernel& kernel, sched::ProcessId pid, posix::Fd fd)
{
    const auto* slot = kernel.scheduler().find(pid)->fd_table().entry(fd);
    return kernel.scheduler().open_description(slot->description)->offset;
}

// sendfile and copy_file_range between RAM files: positions, offsets of both
// widths, short ends and the refusals that send a caller back to read and write.
template <lu::Profile P>
void file_copies(Model<P>& model, posix::PosixService& posix)
{
    static MemoryNode source, target;
    using O = lu::Operation;
    using Codec = lu::Codec<P>;
    constexpr usize size = 70000;
    source.size = size;
    target.size = 0;
    const auto& bytes = source.bytes;
    for (usize i = 0; i < size; ++i)
    {
        source.bytes[i] = static_cast<std::byte>(i * 7 + i / 251);
    }
    const auto create = [&](const char* path, u32 flags = 0)
    { return posix.open(path, posix::o_CREAT | posix::o_TRUNC | posix::o_RDWR | flags, 0600); };
    const auto from = create("/copy-from"), to = create("/copy-to"), tail = create("/copy-tail", posix::o_APPEND);
    CHECK(from && to && tail);
    // A RAM file holds one page, so the copied files are model nodes.
    const auto description = [&](posix::Fd fd)
    {
        auto& scheduler = model.kernel.scheduler();
        return scheduler.open_description(scheduler.find(model.pid)->fd_table().entry(fd)->description);
    };
    auto *ram_from = description(from.value())->node, *ram_to = description(to.value())->node;
    description(from.value())->node = &source;
    description(to.value())->node = &target;
    const u64 in = static_cast<u64>(from.value()), out = static_cast<u64>(to.value());
    const uptr place = output;
    const auto put = [&](uptr address, usize width, u64 value)
    {
        for (usize i = 0; i < width; ++i)
        {
            mock::memory[address - hw::user_begin + i] =
                static_cast<std::byte>(value >> (8 * (Codec::profile.big_endian ? width - i - 1 : i)));
        }
    };
    const auto get = [&](uptr address, usize width)
    {
        u64 value = 0;
        for (usize i = 0; i < width; ++i)
        {
            value |= std::to_integer<u64>(mock::memory[address - hw::user_begin + i])
                     << (8 * (Codec::profile.big_endian ? width - i - 1 : i));
        }
        return value;
    };
    const auto call = [&](O operation, std::array<u64, 6> args) { return model.locked(model.frame(operation, args)); };
    const auto holds = [&](usize count)
    { return target.size == count && std::equal(bytes.begin(), bytes.begin() + count, target.bytes.begin()); };
    const auto restart = [&]
    {
        target.size = 0;
        return posix.seek(to.value(), 0, posix::SeekWhence::set).ok();
    };
    CHECK(posix.seek(from.value(), 0, posix::SeekWhence::set));
    // The copy ends at the end of the file.
    CHECK(call(O::copy_file_range, {in, 0, out, 0, 65536, 0}) == 65536);
    CHECK(call(O::copy_file_range, {in, 0, out, 0, 100000, 0}) == static_cast<i64>(size - 65536));
    CHECK(call(O::copy_file_range, {in, 0, out, 0, 100000, 0}) == 0 && holds(size));
    // Offsets move instead of the positions.
    CHECK(restart() && posix.seek(from.value(), 11, posix::SeekWhence::set));
    put(place, 8, 0);
    put(place + 8, 8, 0);
    CHECK(call(O::copy_file_range, {in, place, out, place + 8, 5000, 0}) == 5000 && holds(5000));
    CHECK(get(place, 8) == 5000 && get(place + 8, 8) == 5000);
    CHECK(
        posix.seek(from.value(), 0, posix::SeekWhence::current).value() == 11
        && posix.seek(to.value(), 0, posix::SeekWhence::current).value() == 0
    );
    // Without a copy the offsets stay.
    const auto mount = description(to.value())->mount_id;
    description(to.value())->mount_id = mount + 1;
    CHECK(call(O::copy_file_range, {in, place, out, place + 8, 10, 0}) == -18 && get(place, 8) == 5000);
    description(to.value())->mount_id = mount;
    CHECK(call(O::copy_file_range, {in, place, out, place + 8, 10, 1}) == -22 && get(place, 8) == 5000);
    CHECK(call(O::copy_file_range, {in, 0, in, 0, 10, 0}) == -22);
    put(place, 8, 0);
    CHECK(call(O::copy_file_range, {in, place, in, 0, 12, 0}) == -22);
    CHECK(call(O::copy_file_range, {in, 0, static_cast<u64>(tail.value()), 0, 10, 0}) == -9);
    CHECK(call(O::copy_file_range, {in, 8, out, 0, 10, 0}) == -14);
    // The target is full after one chunk: what was read and not written is given back.
    CHECK(restart() && posix.seek(from.value(), 0, posix::SeekWhence::set));
    CHECK(posix.seek(to.value(), target.bytes.size() - 5000, posix::SeekWhence::set));
    CHECK(call(O::copy_file_range, {in, 0, out, 0, 10000, 0}) == static_cast<i64>(sched::pipe_capacity));
    CHECK(posix.seek(from.value(), 0, posix::SeekWhence::current).value() == sched::pipe_capacity);
    CHECK(call(O::copy_file_range, {in, 0, out, 0, 10000, 0}) == -28);
    CHECK(posix.seek(from.value(), 0, posix::SeekWhence::current).value() == sched::pipe_capacity);
    for (const bool wide : {false, true})
    {
        const auto operation = wide ? O::sendfile64 : O::sendfile;
        if (!Codec::syscall_number(operation))
        {
            continue;
        }
        const usize width = wide ? 8 : Codec::profile.word_bytes;
        CHECK(restart() && posix.seek(from.value(), 0, posix::SeekWhence::set));
        CHECK(call(operation, {out, in, 0, 3000}) == 3000 && holds(3000));
        put(place, 8, 0x1122334455667788);
        put(place, width, 3000);
        CHECK(call(operation, {out, in, place, 6000}) == 6000 && holds(9000) && get(place, width) == 9000);
        CHECK(width == 8 || get(place + 4, 4) == (Codec::profile.big_endian ? 0x55667788u : 0x11223344u));
        CHECK(posix.seek(from.value(), 0, posix::SeekWhence::current).value() == 3000);
        put(place, width, ~u64{0});
        CHECK(call(operation, {out, in, place, 1}) == -22);
        CHECK(call(operation, {static_cast<u64>(tail.value()), in, 0, 1}) == -22);
        CHECK(call(operation, {out, 63, 0, 1}) == -9);
        for (bool stream : {false, true})
        {
            const auto pipe = stream ? posix.unix_socketpair(posix::o_NONBLOCK) : posix.pipe(posix::o_NONBLOCK);
            CHECK(pipe);
            const auto sink = static_cast<u64>(pipe.value()[1]);
            const auto channel = description(pipe.value()[0])->pipe;
            const auto capacity = model.kernel.scheduler().pipe_readiness(channel).value().available;
            put(place, width, 5);
            CHECK(call(operation, {sink, in, place, capacity + 9}) == static_cast<i64>(capacity));
            CHECK(get(place, width) == capacity + 5 && description(from.value())->offset == 3000);
            CHECK(call(operation, {sink, in, place, 1}) == -11 && get(place, width) == capacity + 5);
            std::array<std::byte, 7> data{};
            CHECK(
                posix.read(pipe.value()[0], data).value() == 7
                && std::equal(data.begin(), data.end(), bytes.begin() + 5)
            );
            CHECK(call(O::copy_file_range, {in, 0, sink, 0, 10}) == -22 && description(from.value())->offset == 3000);
            CHECK(call(O::copy_file_range, {in, 0, sink, place, 10}) == -22);
            CHECK(posix.close(pipe.value()[0]));
            CHECK(call(operation, {sink, in, 0, 1}) == -32 && description(from.value())->offset == 3000);
            CHECK(posix.close(pipe.value()[1]));
            CHECK(posix.seek(from.value(), 3000, posix::SeekWhence::set));
        }
    }
    {
        constexpr usize width = Codec::profile.word_bytes;
        const auto vectors = [&](uptr address)
        {
            put(record, width, address);
            put(record + width, width, 4095);
            put(record + width * 2, width, address + 4100);
            put(record + width * 3, width, 5);
        };
        vectors(input);
        CHECK(restart());
        CHECK(call(O::pwritev, {out, record, 2, 0, 0}) == 4100 && !description(to.value())->offset);
        CHECK(posix.fcntl(to.value(), posix::f_SETFL, posix::o_APPEND));
        CHECK(call(O::pwritev2, {out, record, 2, 0, 0, 32}) == 4100 && target.size == 4100);
        CHECK(posix.fcntl(to.value(), posix::f_SETFL, 0));
        CHECK(
            call(O::pwritev2, {out, record, 2, 1, 0, 16}) == 4100 && target.size == 8200
            && !description(to.value())->offset
        );
        CHECK(call(O::pwritev2, {out, record, 2, 0, 0, 48}) == -22);
        CHECK(call(O::pwritev2, {out, record, 2, 0, 0, 0x80}) == -95);
        CHECK(call(O::preadv2, {out, record, 2, 0, 0, 8}) == -95);
        CHECK(call(O::preadv2, {out, record, 2, 0, 0, 0x80000000}) == -95);
        CHECK(call(O::preadv2, {out, record, 2, 0, 0, 1}) == 4100 && !description(to.value())->offset);
        CHECK(
            call(O::pwritev2, {out, record, 2, ~u64{0}, ~u64{0}, 4}) == 4100 && description(to.value())->offset == 4100
        );
        CHECK(call(O::pwritev, {out, record, 2, ~u64{0}, ~u64{0}}) == -22);
        if constexpr (width == 4)
        {
            CHECK(call(O::preadv, {out, record, 2, 0, 1}) == -75);
        }
        vectors(output);
        CHECK(call(O::preadv, {out, record, 2, 0, 0}) == 4100 && description(to.value())->offset == 4100);
        CHECK(!std::memcmp(
            mock::memory.data() + (output - hw::user_begin),
            mock::memory.data() + (input - hw::user_begin),
            4095
        ));
        CHECK(!std::memcmp(
            mock::memory.data() + (output - hw::user_begin) + 4100,
            mock::memory.data() + (input - hw::user_begin) + 4100,
            5
        ));
        CHECK(
            call(O::preadv2, {out, record, 2, ~u64{0}, ~u64{0}, 0}) == 4100 && description(to.value())->offset == 8200
        );
        CHECK(call(O::preadv, {out, record, 1025, 0, 0}) == -22);
        // Of thirty vectors with every other one empty, fifteen move whole. Of forty, the first sixteen others.
        for (usize i = 0; i < 40; ++i)
        {
            put(record + 2 * i * width, width, output + i);
            put(record + (2 * i + 1) * width, width, i % 2);
        }
        CHECK(call(O::preadv, {out, record, 30, 0, 0}) == 15 && call(O::preadv, {out, record, 40, 0, 0}) == 16);
        CHECK(call(O::pwritev, {out, record, 40, 0, 0}) == 16);
        CHECK(call(O::preadv, {out, 8, 1, 0, 0}) == -14);
        // Only the returned bytes exist in the hosted user mapping.
        constexpr auto hole = hw::user_begin + mock::memory.size();
        put(record, width, hole - 4096);
        put(record + width, width, 512u << 20);
        CHECK(call(O::preadv, {out, record, 1, 4104, 0}) == 4096);
        CHECK(call(O::preadv, {out, record, 1, 8200, 0}) == 0);
        put(record, width, hole - 13);
        CHECK(call(O::preadv, {out, record, 1, 0, 0}) == 13);
        CHECK(call(O::pwritev, {out, record, 1, 0, 0}) == 13);
        CHECK(description(to.value())->offset == 8200);
        put(record, width, hw::user_end - 4);
        CHECK(call(O::preadv, {out, record, 1, 8200, 0}) == -14);
    }
    // One descriptor at both ends, with ranges that do not meet; the count is cut to the file.
    put(place, 8, size - 10);
    put(place + 8, 8, size);
    CHECK(call(O::copy_file_range, {in, place, in, place + 8, 5000, 0}) == 10);
    CHECK(source.size == size + 10 && std::equal(&bytes[size - 10], &bytes[size], &bytes[size]));
    description(from.value())->node = ram_from;
    description(to.value())->node = ram_to;
    CHECK(posix.close(from.value()) && posix.close(to.value()) && posix.close(tail.value()));
    CHECK(posix.unlink("/copy-from") && posix.unlink("/copy-to") && posix.unlink("/copy-tail"));
}

#include "linux_program_calls.hpp"

template <lu::Profile P>
void equivalence(Kernel& kernel, sched::ProcessId pid, usize number_slot, std::array<usize, 6> slots)
{
    using O = lu::Operation;
    Model<P> model{kernel, pid, number_slot, slots};
    mock::first_argument_slot = slots[0];
    auto& process = *kernel.scheduler().find(pid);
    auto& t = model.thread();
    const auto saved_state = t.state;
    const bool saved_active = t.native_active;
    const auto saved_personality = process.resources().personality;
    t.state = sched::ProcessState::running;
    t.native_active = true;
    process.resources().personality = sched::UserPersonality::linux;
    // Two descriptions with equal files: the free path uses `a`, the
    // kernel-lock path `b`, call for call. The RAM nodes are swapped for
    // the model nodes in this serialized model and restored before closing.
    auto a = kernel.posix().open("/file-io-a", posix::o_CREAT | posix::o_TRUNC | posix::o_RDWR, 0600);
    auto b = kernel.posix().open("/file-io-b", posix::o_CREAT | posix::o_TRUNC | posix::o_RDWR, 0600);
    CHECK(a && b);
    auto description = [&](posix::Fd fd)
    { return kernel.scheduler().open_description(process.fd_table().entry(fd)->description); };
    MemoryNode na, nb;
    auto *ra = description(a.value())->node, *rb = description(b.value())->node;
    description(a.value())->node = &na;
    description(b.value())->node = &nb;
    for (usize i = 0; i < 20000; ++i)
    {
        mock::memory[input - hw::user_begin + i] = static_cast<std::byte>('a' + i % 26);
    }
    const auto fa = static_cast<u64>(a.value()), fb = static_cast<u64>(b.value());
    // One call on each path; results, positions and files must agree.
    auto both = [&](O operation, std::array<u64, 6> args, int wide = -1)
    {
        auto sa = args, sb = args;
        sa[0] = fa;
        sb[0] = fb;
        std::array<std::byte, 20000> out_a{};
        std::fill(
            mock::memory.begin() + (output - hw::user_begin),
            mock::memory.begin() + (output - hw::user_begin) + 20000,
            std::byte{0}
        );
        const auto ra_ = model.free(model.frame(operation, sa, wide));
        std::memcpy(out_a.data(), mock::memory.data() + (output - hw::user_begin), out_a.size());
        std::fill(
            mock::memory.begin() + (output - hw::user_begin),
            mock::memory.begin() + (output - hw::user_begin) + 20000,
            std::byte{0}
        );
        const auto rb_ = model.locked(model.frame(operation, sb, wide));
        CHECK(ra_ == rb_);
        CHECK(!std::memcmp(out_a.data(), mock::memory.data() + (output - hw::user_begin), out_a.size()));
        CHECK(offset_of(kernel, pid, a.value()) == offset_of(kernel, pid, b.value()));
        CHECK(na.size == nb.size && !std::memcmp(na.bytes.data(), nb.bytes.data(), na.size));
        CHECK(na.syncs == nb.syncs);
        return ra_;
    };
    // lseek, or on a profile with only _llseek (rv32) _llseek: the free path
    // on `a`, the kernel-lock path on `b`.
    constexpr bool has_lseek = lu::Codec<P>::syscall_number(O::lseek).has_value();
    auto seek = [&](i64 offset, u64 whence) -> i64
    {
        if constexpr (has_lseek)
        {
            return both(O::lseek, {0, static_cast<u64>(offset), whence});
        }
        std::array<i64, 2> results{};
        for (usize k = 0; k < 2; ++k)
        {
            const auto fd = k ? fb : fa;
            const auto raw = static_cast<u64>(offset);
            const auto frame = model.frame(O::_llseek, {fd, raw >> 32, static_cast<u32>(raw), record, whence});
            results[k] = k ? model.locked(frame) : model.free(frame);
            if (results[k] == 0)
            {
                u64 value{};
                for (usize i = 0; i < 8; ++i)
                {
                    const auto byte = std::to_integer<u64>(mock::memory[record - hw::user_begin + i]);
                    value |= byte << (8 * (lu::Codec<P>::profile.big_endian ? 7 - i : i));
                }
                results[k] = static_cast<i64>(value);
            }
        }
        CHECK(results[0] == results[1] && offset_of(kernel, pid, a.value()) == offset_of(kernel, pid, b.value()));
        return results[0];
    };
    // Results Linux gives.
    CHECK(both(O::write, {0, input, 5}) == 5);
    CHECK(both(O::write, {0, input + 5, 4096}) == 4096);
    CHECK(seek(0, 0) == 0);
    CHECK(both(O::read, {0, output, 3}) == 3 && mock::memory[output - hw::user_begin] == std::byte{'a'});
    CHECK(both(O::read, {0, output, 9000}) == 4098);
    CHECK(both(O::read, {0, output, 7}) == 0);
    CHECK(seek(0, 2) == 4101);
    CHECK(seek(-5, 1) == 4096);
    CHECK(both(O::write, {0, input, 4096}) == 4096 && na.size == 8192);
    CHECK(seek(1, 0) == 1);
    CHECK(both(O::read, {0, output, 12000}) == 8191);
    CHECK(seek(-1, 0) == -22);
    CHECK(both(O::pread64, {0, output, 6, 2}, 3) == 6 && mock::memory[output - hw::user_begin] == std::byte{'c'});
    CHECK(both(O::pread64, {0, output, 6, 9000}, 3) == 0);
    CHECK(both(O::pwrite64, {0, input + 1, 3, 8190}, 3) == 3 && na.size == 8193);
    CHECK(both(O::pread64, {0, output, 9000, 0}, 3) == 8193);
    CHECK(both(O::fsync, {0}) == 0 && na.syncs == 1);
    CHECK(both(O::fdatasync, {0}) == 0 && na.syncs == 2);
    CHECK(both(O::write, {0, input, 0}) == 0 && both(O::read, {0, output, 0}) == 0);
    // Error cases the kernel-lock path answers before any work: both paths
    // agree on them.
    CHECK(both(O::read, {0, 0, 1}) == -14);
    CHECK(both(O::pread64, {0, output, 1, static_cast<u64>(-1)}, 3) == -22);
    if constexpr (has_lseek)
    {
        CHECK(both(O::lseek, {0, 0, 3}) == -22);
    }
    CHECK(seek(0, 0) == 0);
    static_cast<void>(both(O::read, {0, output, 1 << 20}));
    // A closed descriptor routes free and fails EBADF there, as under the
    // lock.
    CHECK(model.free(model.frame(O::read, {~u64{0} >> 33, output, 1})) == -9);
    CHECK(model.locked(model.frame(O::read, {~u64{0} >> 33, output, 1})) == -9);
    // O_APPEND writes at the end on both paths.
    CHECK(
        kernel.posix().fcntl(a.value(), posix::f_SETFL, posix::o_APPEND)
        && kernel.posix().fcntl(b.value(), posix::f_SETFL, posix::o_APPEND)
    );
    CHECK(seek(0, 0) == 0);
    CHECK(both(O::write, {0, input, 7}) == 7 && na.size == 8200);
    CHECK(kernel.posix().fcntl(a.value(), posix::f_SETFL, 0) && kernel.posix().fcntl(b.value(), posix::f_SETFL, 0));
    // A write longer than the staging buffer stores every byte and moves the
    // position past them, at any offset; a positioned one leaves it alone.
    CHECK(seek(3, 0) == 3);
    na.size = nb.size = 0;
    CHECK(both(O::write, {0, input, 20000}) == 20000 && na.size == 20003 && seek(0, 1) == 20003);
    CHECK(!std::memcmp(na.bytes.data() + 3, mock::memory.data() + (input - hw::user_begin), 20000));
    CHECK(both(O::pwrite64, {0, input + 7, 9001, 5001}, 3) == 9001 && seek(0, 1) == 20003 && na.size == 20003);
    CHECK(!std::memcmp(na.bytes.data() + 5001, mock::memory.data() + (input + 7 - hw::user_begin), 9001));
    CHECK(na.bytes[14002] == mock::memory[input - hw::user_begin + 13999]);
    CHECK(both(O::pread64, {0, output, 12289, 5001}, 3) == 12289);
    // With O_APPEND all of it goes to the end.
    CHECK(
        kernel.posix().fcntl(a.value(), posix::f_SETFL, posix::o_APPEND)
        && kernel.posix().fcntl(b.value(), posix::f_SETFL, posix::o_APPEND)
    );
    CHECK(seek(0, 0) == 0);
    CHECK(both(O::write, {0, input + 1, 5000}) == 5000 && na.size == 25003 && seek(0, 1) == 25003);
    CHECK(!std::memcmp(na.bytes.data() + 20003, mock::memory.data() + (input + 1 - hw::user_begin), 5000));
    CHECK(both(O::pwrite64, {0, input, 4097, 0}, 3) == 4097 && na.size == 29100 && seek(0, 1) == 25003);
    CHECK(kernel.posix().fcntl(a.value(), posix::f_SETFL, 0) && kernel.posix().fcntl(b.value(), posix::f_SETFL, 0));
    // A provider or address that fails after some bytes were stored reports
    // those bytes; the next call reports the failure.
    const usize whole = na.bytes.size();
    CHECK(seek(static_cast<i64>(whole - 4196), 0) == static_cast<i64>(whole - 4196));
    CHECK(both(O::write, {0, input, 9000}) == 4096 && seek(0, 1) == static_cast<i64>(whole - 100));
    CHECK(both(O::write, {0, input, 9000}) == -28 && seek(0, 1) == static_cast<i64>(whole - 100));
    CHECK(both(O::pwrite64, {0, input, 9000, whole - 4096}, 3) == 4096);
    CHECK(both(O::pwrite64, {0, input, 9000, whole}, 3) == -28);
    constexpr uptr memory_end = hw::user_begin + mock::memory.size();
    CHECK(seek(0, 0) == 0);
    CHECK(both(O::write, {0, memory_end - 5000, 9000}) == 4096 && seek(0, 1) == 4096);
    CHECK(both(O::write, {0, memory_end - 5, 9000}) == -14 && seek(0, 1) == 4096);
    CHECK(both(O::pwrite64, {0, memory_end - 5000, 9000, 0}, 3) == 5000);
    CHECK(both(O::pread64, {0, memory_end - 5000, 9000, 0}, 3) == 5000);
    // Vectored calls through the locked dispatcher: chunks cross the ranges, and
    // empty ranges anywhere are skipped.
    {
        const auto vectors = [&](std::initializer_list<std::pair<uptr, usize>> ranges)
        {
            usize at = record - hw::user_begin;
            for (const auto& [base, length] : ranges)
            {
                for (const u64 word : {static_cast<u64>(base), static_cast<u64>(length)})
                {
                    // Vectors reach the native boundary in the host's word
                    // (the profile of this build), whatever P is.
                    std::memcpy(mock::memory.data() + at, &word, sizeof(uptr));
                    at += sizeof(uptr);
                }
            }
        };
        const auto native_call = [&](syscall::Number number, usize count)
        {
            bool complete = true;
            hw::Syscall call{};
            call.number = static_cast<u64>(number);
            call.arguments = {static_cast<uptr>(fa), record, count};
            const auto result = native::dispatch(kernel, pid, call, complete);
            CHECK(complete);
            return result;
        };
        na.size = 0;
        CHECK(kernel.posix().seek(a.value(), 0, posix::SeekWhence::set));
        vectors({{input, 0}, {input, 4095}, {input + 4095, 2}, {input, 0}, {input + 4097, 6000}, {input, 0}});
        CHECK(native_call(syscall::Number::writev, 6) == 10097 && na.size == 10097);
        CHECK(offset_of(kernel, pid, a.value()) == 10097);
        CHECK(!std::memcmp(na.bytes.data(), mock::memory.data() + (input - hw::user_begin), 10097));
        CHECK(kernel.posix().seek(a.value(), 1, posix::SeekWhence::set));
        std::fill_n(mock::memory.begin() + (output - hw::user_begin), 20000, std::byte{0});
        vectors({{output + 9000, 5000}, {output, 1}, {output + 1, 8000}});
        CHECK(native_call(syscall::Number::readv, 3) == 10096 && offset_of(kernel, pid, a.value()) == 10097);
        CHECK(!std::memcmp(mock::memory.data() + (output + 9000 - hw::user_begin), na.bytes.data() + 1, 5000));
        CHECK(!std::memcmp(mock::memory.data() + (output - hw::user_begin), na.bytes.data() + 5001, 5096));
        CHECK(mock::memory[output - hw::user_begin + 5096] == std::byte{0});
        vectors({{output, 512u << 20}});
        CHECK(kernel.posix().seek(a.value(), 6001, posix::SeekWhence::set));
        CHECK(native_call(syscall::Number::readv, 1) == 4096);
        CHECK(kernel.posix().seek(a.value(), 0, posix::SeekWhence::set));
        vectors({{output, 11}, {memory_end, 7}});
        CHECK(native_call(syscall::Number::readv, 2) == 11 && offset_of(kernel, pid, a.value()) == 11);
        CHECK(native_call(syscall::Number::writev, 2) == 11 && offset_of(kernel, pid, a.value()) == 22);
        vectors({{memory_end, 7}});
        CHECK(native_call(syscall::Number::readv, 1) == -14 && offset_of(kernel, pid, a.value()) == 22);
        vectors({{output, 8}, {hw::user_end - 1, 2}});
        CHECK(native_call(syscall::Number::readv, 2) == -14 && offset_of(kernel, pid, a.value()) == 22);
    }
    // A provider that does not serialize itself keeps its calls under the
    // kernel lock.
    na.concurrent = false;
    model.bails(model.frame(O::read, {fa, output, 1}));
    model.bails(model.frame(O::fsync, {fa}));
    const auto check_routes = [&](bool free, bool referenced, bool console_output = false)
    {
        using N = syscall::Number;
        for (const auto& [op, number] :
             {std::pair{O::read, N::read}, {O::write, N::write}, {O::readv, N::readv}, {O::writev, N::writev}})
        {
            const auto check = [&](native::SyscallRoute route)
            {
                CHECK(route.pinned && route.pinned->get() == description(a.value()));
                CHECK(route.pinned->referenced() == referenced);
                const bool unlocked = free || (console_output && (op == O::write || op == O::writev));
                CHECK(route.free == unlocked && route.bail_out != unlocked);
                if (console_output)
                {
                    CHECK(route.family == smp::KernelFamily::tty && native::binds_route_pin(route));
                }
                native::drop_route_pin(route);
            };
            check(model.route(model.frame(op, {fa, record, 1})));
            mock::native_number = static_cast<uptr>(number);
            check(native::route_native(kernel, process, t));
            mock::native_number = 0;
        }
    };
    check_routes(false, false);
    // A character device has both a module handle and a non-concurrent node.
    description(a.value())->module_file = {0, 1};
    check_routes(true, false);
    description(a.value())->module_file = {};
    na.concurrent = true;
    check_routes(true, false);
    description(a.value())->desktop = {sched::DesktopKind::eventfd, 0, 1};
    check_routes(false, false);
    description(a.value())->desktop = {};
    description(a.value())->input_console = true;
    check_routes(false, false);
    description(a.value())->console = true;
    check_routes(false, false, true);
    t.console_wait_epoch = 1;
    check_routes(false, false);
    t.console_wait_epoch = 0;
    description(a.value())->console = false;
    description(a.value())->input_console = false;
    na.display = {fs::DisplayNodeKind::display, 0};
    check_routes(false, false);
    na.display = {};
    // Identity through the kernel-lock path (the free path runs the same
    // dispatcher for it).
    CHECK(
        model.locked(model.frame(O::getpid, {})) == static_cast<i64>(pid)
        && model.locked(model.frame(O::gettid, {})) == static_cast<i64>(t.tid)
    );
    if constexpr (P == lu::Profile::x86_64)
    {
        auto* shared = description(a.value());
        auto* lock = kernel.scheduler().position_lock(shared);
        CHECK(lock != nullptr);

        // A read staged in several chunks holds the description's position
        // across all of them and the copy-outs between them, on both paths
        // and without re-entering the lock: a reader on another CPU that
        // arrives between two chunks reads after the whole read.
        for (const bool free_path : {false, true})
        {
            constexpr usize chunk = sched::pipe_capacity;
            na.size = 3 * chunk;
            for (usize i = 0; i < na.size; ++i)
            {
                na.bytes[i] = static_cast<std::byte>(i / chunk * 64 + i % 61);
            }
            shared->offset = 0;
            std::fill(
                mock::memory.begin() + (output - hw::user_begin),
                mock::memory.begin() + (output - hw::user_begin) + 2 * chunk,
                std::byte{0}
            );
            std::atomic<bool> entered{false}, done{false};
            Result<usize> second = usize{0};
            std::array<std::byte, chunk> second_out{};
            std::thread reader;
            mock::after_copy_out = [&]
            {
                // A free call of the same process on CPU 1 reads the description.
                reader = std::thread(
                    [&]
                    {
                        const smp::ScopedHostedCpu cpu(1);
                        smp::set_cpu_mode(1, smp::mode_kernel_free);
                        kernel.posix().bind_cpu_caller(1, process, t);
                        entered.store(true);
                        second = kernel.posix().read(a.value(), second_out);
                        kernel.posix().unbind_cpu_caller(1);
                        smp::clear_cpu_mode(1, smp::mode_kernel_free);
                        done.store(true);
                    }
                );
                while (!entered.load())
                {
                    std::this_thread::yield();
                }
                // Room for the second reader to take the position if it were free.
                for (int spin = 0; spin < 200000 && !done.load(); ++spin)
                {
                    std::this_thread::yield();
                }
            };
            const auto staged_violations = smp::lock_violation_count(0) + smp::lock_violation_count(1);
            const auto call = model.frame(O::read, {fa, output, 2 * chunk});
            i64 first{};
            first = free_path ? model.free(call) : model.locked(call);
            CHECK(!mock::after_copy_out && reader.joinable());
            reader.join();
            CHECK(first == static_cast<i64>(2 * chunk) && second && second.value() == chunk);
            CHECK(!std::memcmp(mock::memory.data() + (output - hw::user_begin), na.bytes.data(), 2 * chunk));
            CHECK(!std::memcmp(second_out.data(), na.bytes.data() + 2 * chunk, chunk));
            CHECK(shared->offset == 3 * chunk && !lock->owned_by_current_cpu());
            CHECK(smp::lock_violation_count(0) + smp::lock_violation_count(1) == staged_violations);
        }

        // A write in several chunks holds the position the same way: another
        // CPU's write of the same description lands after all of it.
        for (const bool free_path : {false, true})
        {
            constexpr usize chunk = sched::pipe_capacity;
            na.size = 0;
            shared->offset = 0;
            std::atomic<bool> entered{false}, done{false};
            Result<usize> second = usize{0};
            const std::array<std::byte, 64> mark = []
            {
                std::array<std::byte, 64> m{};
                m.fill(std::byte{'#'});
                return m;
            }();
            std::thread writer;
            // The first copy fills the first chunk; the second runs between two chunks.
            mock::after_copy_in = [&]
            {
                mock::after_copy_in = [&]
                {
                    writer = std::thread(
                        [&]
                        {
                            const smp::ScopedHostedCpu cpu(1);
                            smp::set_cpu_mode(1, smp::mode_kernel_free);
                            kernel.posix().bind_cpu_caller(1, process, t);
                            entered.store(true);
                            second = kernel.posix().write(a.value(), mark);
                            kernel.posix().unbind_cpu_caller(1);
                            smp::clear_cpu_mode(1, smp::mode_kernel_free);
                            done.store(true);
                        }
                    );
                    while (!entered.load())
                    {
                        std::this_thread::yield();
                    }
                    for (int spin = 0; spin < 200000 && !done.load(); ++spin)
                    {
                        std::this_thread::yield();
                    }
                };
            };
            const auto violations = smp::lock_violation_count(0) + smp::lock_violation_count(1);
            const auto call = model.frame(O::write, {fa, input, 3 * chunk});
            const i64 first = free_path ? model.free(call) : model.locked(call);
            CHECK(!mock::after_copy_in && writer.joinable());
            writer.join();
            CHECK(first == static_cast<i64>(3 * chunk) && second && second.value() == mark.size());
            CHECK(!std::memcmp(na.bytes.data(), mock::memory.data() + (input - hw::user_begin), 3 * chunk));
            CHECK(!std::memcmp(na.bytes.data() + 3 * chunk, mark.data(), mark.size()));
            CHECK(na.size == 3 * chunk + mark.size() && !lock->owned_by_current_cpu());
            CHECK(smp::lock_violation_count(0) + smp::lock_violation_count(1) == violations);
        }

        constexpr usize page = sched::pipe_capacity;
        const auto* source = mock::memory.data() + (input - hw::user_begin);
        // The first unread byte survives a failed second copy, also through a dup.
        const auto memfd = kernel.posix().memfd_create("fault", 0);
        CHECK(memfd && kernel.posix().pwrite(memfd.value(), {source, 2 * page}, 0).value() == 2 * page);
        std::memcpy(na.bytes.data(), source, 2 * page);
        na.size = 2 * page;
        for (const auto fd : {a.value(), memfd.value()})
        {
            const auto dup = kernel.posix().duplicate(fd);
            CHECK(dup && kernel.posix().seek(fd, 0, posix::SeekWhence::set));
            const auto call = model.frame(O::read, {static_cast<u64>(fd), memory_end - page, 2 * page});
            CHECK((fd == a.value() ? model.free(call) : model.locked(call)) == page);
            CHECK(offset_of(kernel, pid, dup.value()) == page);
            CHECK(model.locked(model.frame(O::read, {static_cast<u64>(dup.value()), output, page})) == page);
            CHECK(!std::memcmp(mock::memory.data() + (output - hw::user_begin), source + page, page));
            CHECK(kernel.posix().close(dup.value()));
        }
        CHECK(kernel.posix().close(memfd.value()));

        // Independent opens of one node and a duplicate of the first open.
        auto* other = description(b.value());
        other->node = &na;
        const auto dup = kernel.posix().duplicate(a.value());
        CHECK(dup && kernel.posix().fcntl(b.value(), posix::f_SETFL, posix::o_APPEND));
        enum class Race
        {
            write,
            writev,
            service_writev,
            positioned,
            duplicate,
            clear_append,
            set_append,
        };
        const auto violations = smp::lock_violation_count(0) + smp::lock_violation_count(1);
        for (const auto race :
             {Race::write,
              Race::writev,
              Race::service_writev,
              Race::positioned,
              Race::duplicate,
              Race::clear_append,
              Race::set_append})
        {
            const bool flags = race == Race::clear_append || race == Race::set_append;
            const bool positioned = flags || race == Race::positioned || race == Race::duplicate;
            const bool append = race != Race::set_append;
            CHECK(kernel.posix().fcntl(a.value(), posix::f_SETFL, append ? posix::o_APPEND : 0));
            na.bytes.fill(std::byte{});
            na.size = 4 * page;
            shared->offset = 31;
            other->offset = 47;
            std::atomic<bool> done{false};
            std::thread competitor;
            const std::array mark{std::byte{'#'}};
            auto between = [&]
            {
                // A fault may take mm between provider calls.
                {
                    const sched::AddressSpaceGate::Hold hold(process.resources().mm);
                    CHECK(process.resources().mm.owned_by_current_cpu());
                }
                competitor = std::thread(
                    [&]
                    {
                        const smp::ScopedHostedCpu cpu(1);
                        kernel.posix().bind_cpu_caller(1, process, t);
                        if (flags)
                        {
                            CHECK(kernel.posix().fcntl(dup.value(), posix::f_SETFL, append ? 0 : posix::o_APPEND));
                        }
                        else if (positioned)
                        {
                            const auto fd = race == Race::duplicate ? dup.value() : b.value();
                            CHECK(
                                kernel.posix()
                                    .pwrite_with_policy<posix::PositionedWritePolicy::linux_append>(fd, mark, 0)
                                    .value()
                                == 1
                            );
                        }
                        else
                        {
                            CHECK(kernel.posix().write(b.value(), mark).value() == 1);
                        }
                        kernel.posix().unbind_cpu_caller(1);
                        done.store(true);
                    }
                );
                while (!done.load() && !(smp::cpu_mode(1) & smp::cpu_mode_spinning))
                {
                    std::this_thread::yield();
                }
            };
            i64 count{};
            if (race == Race::service_writev)
            {
                na.after_write = between;
                const auto base = reinterpret_cast<uptr>(source);
                const posix::IoVector vectors[]{{base, page}, {base + page, page}};
                const auto written = kernel.posix().writev(a.value(), vectors);
                CHECK(written);
                count = static_cast<i64>(written.value());
            }
            else if (race == Race::writev)
            {
                // The vector array itself is copied first.
                mock::after_copy_in = [&] { mock::after_copy_in = [&] { mock::after_copy_in = between; }; };
                const posix::IoVector vectors[]{{input, page}, {input + page, page}};
                std::memcpy(mock::memory.data() + (record - hw::user_begin), vectors, sizeof(vectors));
                count = model.locked(model.frame(O::writev, {fa, record, 2}));
            }
            else
            {
                mock::after_copy_in = [&] { mock::after_copy_in = between; };
                count = model.free(model.frame(positioned ? O::pwrite64 : O::write, {fa, input, 2 * page, 0}));
            }
            CHECK(competitor.joinable());
            competitor.join();
            CHECK(count == 2 * page && shared->offset == (positioned ? 31 : 6 * page));
            const usize end = append ? 6 * page : 4 * page;
            CHECK(na.size == (flags ? end : end + mark.size()));
            CHECK(!std::memcmp(na.bytes.data() + (append ? 4 * page : 0), source, 2 * page));
            CHECK(flags || na.bytes[6 * page] == mark[0]);
            CHECK(!positioned || other->offset == 47);
        }
        CHECK(kernel.posix().fcntl(a.value(), posix::f_SETFL, posix::o_APPEND));
        na.size = 0;
        CHECK(model.free(model.frame(O::write, {fa, memory_end - page, 2 * page})) == page);
        CHECK(na.size == page && shared->offset == page);
        CHECK(kernel.posix().write(b.value(), {source, 1}).value() == 1 && na.size == page + 1);
        CHECK(smp::lock_violation_count(0) + smp::lock_violation_count(1) == violations);
        other->node = &nb;
        CHECK(kernel.posix().fcntl(a.value(), posix::f_SETFL, 0));
        CHECK(kernel.posix().fcntl(b.value(), posix::f_SETFL, 0));

        // Replace the routed slot after one chunk. The route still owns the original.
        const auto peer = kernel.scheduler().create_thread(pid, t.context);
        CHECK(peer && process.live_count() == 2);
        na.concurrent = false;
        check_routes(false, true);
        const auto tasks = [] { return smp::lock_stat_total(smp::LockStat::task, false); };
        const auto before = tasks();
        auto vector = model.route(model.frame(O::readv, {fa, record, 1}));
        CHECK(tasks() == before + 1 && !vector.free && vector.bail_out);
        native::drop_route_pin(vector);
        shared->console = true;
        check_routes(false, true);
        shared->console = false;
        shared->module_file = {0, 1};
        check_routes(true, true);
        shared->module_file = {};
        na.concurrent = true;
        for (const auto op : {O::write, O::pwrite64, O::read, O::pread64, O::writev, O::readv})
        {
            const bool reading = op == O::read || op == O::pread64 || op == O::readv;
            const bool positioned = op == O::pwrite64 || op == O::pread64;
            shared->offset = 0;
            na.size = reading ? 2 * page : 0;
            nb.size = 0;
            auto replace = [&]
            {
                const smp::ScopedHostedCpu cpu(1);
                auto& scheduler = kernel.scheduler();
                const auto id = process.fd_table().entry(b.value())->description;
                CHECK(scheduler.close_descriptor(process.resources(), a.value()));
                CHECK(scheduler.install_descriptor(process.resources(), a.value(), id));
            };
            const auto address = reading ? output : input;
            if (op == O::readv || op == O::writev)
            {
                // The Linux access check already pinned the file before importing the array.
                const posix::IoVector vectors[]{{address, page}, {address + page, page}};
                std::memcpy(mock::memory.data() + (record - hw::user_begin), vectors, sizeof(vectors));
                mock::after_copy_in = replace;
                CHECK(model.locked(model.frame(op, {fa, record, 2})) == 2 * page);
            }
            else
            {
                if (reading)
                {
                    mock::after_copy_out = replace;
                }
                else
                {
                    mock::after_copy_in = [&] { mock::after_copy_in = replace; };
                }
                CHECK(model.free(model.frame(op, {fa, address, 2 * page, 0})) == 2 * page);
            }
            CHECK(description(a.value()) == other && nb.size == 0);
            CHECK(shared->offset == (positioned ? 0 : 2 * page) && na.size == 2 * page);
            CHECK(kernel.posix().duplicate_to(dup.value(), a.value()));
        }
        CHECK(smp::lock_violation_count(0) + smp::lock_violation_count(1) == violations);
        // A sibling replaces an eventfd or a socket while the call waits for the
        // kernel lock: the call reads the new file, never end of file or EINVAL.
        for (const bool socket : {false, true})
        {
            i32 fd;
            if (socket)
            {
                const auto stream = kernel.native_tcp_operations().open(pid);
                CHECK(stream);
                fd = stream.value();
            }
            else
            {
                fd = static_cast<i32>(native::desktop_eventfd(kernel, pid, 7, false, false, false));
                CHECK(fd >= 0);
            }
            auto* open = description(fd);
            const auto frame = model.frame(O::read, {static_cast<u64>(fd), output, 8});
            auto waiting = model.route(frame);
            CHECK(!waiting.free && waiting.pinned && waiting.pinned->get() == open);
            CHECK(waiting.family == (socket ? smp::KernelFamily::net : smp::KernelFamily::fd));
            process.resources().personality = sched::UserPersonality::native;
            for (const auto number : {syscall::Number::read, syscall::Number::write})
            {
                mock::native_number = static_cast<uptr>(number);
                const auto routed = native::route_native(kernel, process, t);
                CHECK(routed.pinned && routed.pinned->get() == open && routed.pinned->referenced());
                CHECK(routed.bail_out && !routed.free && !native::binds_route_pin(routed));
            }
            mock::native_number = 0;
            process.resources().personality = sched::UserPersonality::linux;
            nb.size = 8;
            other->offset = 0;
            {
                const smp::ScopedHostedCpu cpu(1);
                auto& scheduler = kernel.scheduler();
                const auto id = process.fd_table().entry(b.value())->description;
                CHECK(scheduler.close_descriptor(process.resources(), fd));
                CHECK(scheduler.install_descriptor(process.resources(), fd, id));
            }
            {
                std::optional<posix::PosixService::FileBinding> binding;
                if (native::binds_route_pin(waiting))
                {
                    binding.emplace(kernel.posix(), waiting.fd, &*waiting.pinned);
                }
                CHECK(model.locked(frame) == 8 && other->offset == 8);
            }
            native::drop_route_pin(waiting);
            CHECK(kernel.posix().close(fd));
        }
        // The sibling retires between pinning and the final routing decision.
        na.inspect = [&]
        {
            const smp::ScopedHostedCpu cpu(1);
            CHECK(kernel.scheduler().exit_thread(pid, peer.value()));
        };
        auto retiring = model.route(model.frame(O::readv, {fa, record, 1}));
        na.inspect = {};
        CHECK(process.live_count() == 1 && !retiring.free && retiring.bail_out);
        CHECK(retiring.pinned && retiring.pinned->referenced());
        native::drop_route_pin(retiring);
        CHECK(smp::lock_violation_count(0) + smp::lock_violation_count(1) == violations);
        CHECK(kernel.posix().close(dup.value()));
    }
    // Teardown: the RAM nodes return before their descriptions close.
    description(a.value())->node = ra;
    description(b.value())->node = rb;
    CHECK(kernel.posix().close(a.value()) && kernel.posix().close(b.value()));
    CHECK(kernel.posix().unlink("/file-io-a") && kernel.posix().unlink("/file-io-b"));
    {
        using Unix = lu::UnixPathCodec<P>;
        auto frame = model.frame(O::read, {1, Unix::datagram | Unix::nonblock, 0, record});
        frame.registers[number_slot] = lu::SocketPairCodec<P>::numbers.direct;
        CHECK(model.locked(frame) == 0);
        const auto fd = [&](usize offset)
        {
            return Unix::load({reinterpret_cast<const u8*>(mock::memory.data() + record - hw::user_begin + offset), 4});
        };
        const auto left = fd(0), right = fd(4);
        CHECK(left != right);
        CHECK(model.locked(model.frame(O::write, {left, input, 12})) == 12);
        CHECK(model.locked(model.frame(O::write, {left, input + 20, 5})) == 5);
        CHECK(model.locked(model.frame(O::read, {right, output, 2})) == 2);
        CHECK(model.locked(model.frame(O::read, {right, output, 20})) == 5);
        CHECK(!std::memcmp(
            mock::memory.data() + (output - hw::user_begin),
            mock::memory.data() + (input - hw::user_begin + 20),
            5
        ));
        CHECK(model.locked(model.frame(O::read, {right, output, 1})) == -11);
        CHECK(kernel.posix().close(right));
        CHECK(model.locked(model.frame(O::write, {left, input, 1})) == -111);
        CHECK(kernel.posix().close(left));
    }
    file_copies(model, kernel.posix());
    {
        using E = posix::ReadyEvents;
        using Open = lu::OpenCodec<P>;
        auto& service = kernel.posix();
        const auto call = [&](O op, std::array<u64, 6> args) { return model.locked(model.frame(op, args)); };
        constexpr u64 cwd = static_cast<u64>(posix::at_FDCWD);
        constexpr char path[] = "/fifo-io";
        std::memcpy(mock::memory.data() + (record - hw::user_begin), path, sizeof(path));
        const auto mask = service.umask(0027);
        CHECK(call(O::mknodat, {cwd, record, fs::mode_fifo | 0666, 123}) == 0);
        CHECK(service.stat(path).value().mode == (fs::mode_fifo | 0640));
        CHECK(call(O::statx, {cwd, record, 0, 0x7ff, output}) == 0);
        CHECK(
            lu::UnixPathCodec<P>::load(
                {reinterpret_cast<const u8*>(mock::memory.data() + (output - hw::user_begin) + 28), 2}
            )
            == (fs::mode_fifo | 0640)
        );
        CHECK(call(O::mknodat, {cwd, record, fs::mode_fifo | 0666}) == -17);
        CHECK(call(O::openat, {cwd, record, 1 | Open::nonblock}) == -6);
        const auto reader = call(O::openat, {cwd, record, Open::nonblock});
        CHECK(reader >= 0);
        const auto poll = [&]()
        {
            return service
                .poll_description<posix::ReadinessPolicy::linux>(
                    process.fd_table().entry(reader)->description,
                    E::readable
                )
                .value()
                .events;
        };
        CHECK(poll() == E::none);
        const auto writer = call(O::openat, {cwd, record, 1});
        CHECK(writer >= 0);
        CHECK(service.unlink(path));
        CHECK(
            !service.fstat(reader).value().link_count && service.fstat(reader).value().mode == (fs::mode_fifo | 0640)
        );
        const auto old = service.fstat(reader).value().attributes.inode;
        if (lu::Codec<P>::syscall_number(O::mknod))
        {
            CHECK(call(O::mknod, {record, fs::mode_fifo | 0600}) == 0);
        }
        else
        {
            CHECK(call(O::mknodat, {cwd, record, fs::mode_fifo | 0600}) == 0);
        }
        const auto both = call(O::openat, {cwd, record, 2});
        CHECK(both >= 0 && service.fstat(both).value().attributes.inode != old);
        std::array<std::byte, 1> data{std::byte{3}};
        CHECK(service.write(writer, data).value() == 1 && poll() == E::readable);
        CHECK(service.close(writer) && poll() == (E::readable | E::hangup));
        CHECK(
            service.read(reader, data).value() == 1 && poll() == E::hangup && service.read(reader, data).value() == 0
        );
        CHECK(service.close(reader) && service.close(both) && service.unlink(path));
        static_cast<void>(service.umask(mask));
    }
    program_calls(model, process);
    std::printf("PASS Linux program calls %s (hosted model)\n", lu::Codec<P>::profile.name);
    t.state = saved_state;
    t.native_active = saved_active;
    process.resources().personality = saved_personality;
    std::printf(
        "PASS Linux file I/O equivalence %s: the free path equals the kernel-lock path; a provider without "
        "its own gate stays under the lock\n",
        lu::Codec<P>::profile.name
    );
}
} // namespace

#ifdef OK_LINUX_DIFFERENTIAL
#include "linux_differential.hpp"

void differential(Kernel& kernel, sched::ProcessId pid, unsigned sequences)
{
    Model<lu::Profile::x86_64> model{kernel, pid, 14, {9, 10, 11, 5, 7, 6}};
    mock::first_argument_slot = model.slots[0];
    mock::use_mapping_records = true;
    auto& process = *kernel.scheduler().find(pid);
    auto& t = model.thread();
    t.state = sched::ProcessState::running;
    t.native_active = true;
    process.resources().personality = sched::UserPersonality::linux;
    kernel.scheduler().bind_pipe_pages(native::page_pool);
    CHECK(native::entry_stacks.activate(native::entry_stack_arena) && native::prepare_native_thread(t));
    kernel.vfs().set_ram_clock(
        [](fs::EpochTimestamp& now)
        {
            auto time = arch::realtime();
            if (!time)
            {
                return false;
            }
            now.seconds = time.value().seconds;
            now.nanoseconds = time.value().nanoseconds;
            return true;
        }
    );
    native::runtime_kernel = &kernel;
    auto* actions = native::private_signal_table(kernel, pid);
    CHECK(actions);
    actions->find(13)->handler = sched::SignalAction::ignored_handler;
    auto call = [&](long number, std::array<unsigned long, 6> args) -> long
    {
        auto frame = model.frame(lu::Operation::read, {args[0], args[1], args[2], args[3], args[4], args[5]});
        frame.registers[model.number_slot] = number;
        auto& caller = model.thread();
        frame.pc = hw::user_begin + 256;
        caller.native_frame = frame;
        // Network dispatch consumes a captured operation and original file
        // description. Present a synthetic trap through the normal capture path.
        if (model.pid == pid
            && (native::tcp_immediate_frame(kernel, process, t) || native::linux_udp_frame(kernel, process, t)))
        {
            auto active = native::entry_stacks.activate_entry(t.entry_stack, {pid, t.tid}, 0);
            CHECK(
                active
                && native::shared_capture.enter(
                    native::syscall_origins,
                    native::vfs_continuations,
                    process,
                    t,
                    active.value(),
                    kernel.scheduler()
                )
            );
            CHECK(native::entry_stacks.deactivate_entry(t.entry_stack, {pid, t.tid}, 0));
            if (native::syscall_origins.has_tcp_immediate(t) || native::syscall_origins.has_linux_udp_immediate(t))
            {
                t.syscall_pending = true;
                std::optional<native::SignalHold> signals;
                if (native::syscall_origins.has_tcp_immediate(t))
                {
                    signals.emplace();
                }
                native::dispatch_captured_socket(kernel, process, t);
                if (const auto status = native::runtime_status(); !status || t.syscall_pending)
                {
                    std::fprintf(
                        stderr,
                        "network call %ld(%ld, , %ld, %#lx) %s: %.*s\n",
                        number,
                        long(args[0]),
                        long(args[2]),
                        args[3],
                        t.syscall_pending ? "is still pending" : "failed",
                        int(status.message().size()),
                        status.message().data()
                    );
                    std::exit(1);
                }
                return static_cast<long>(t.native_frame.registers[model.number_slot]);
            }
            // A UNIX socket takes the ordinary path.
            native::syscall_origins.revoke(t);
            native::vfs_continuations.revoke(t);
        }
        caller.syscall_pending = true;
        i64 result{};
        if (model.pid != pid || !native::private_timer_call(kernel, process, t, result))
        {
            result = model.locked(frame);
        }
        caller.syscall_pending = false;
        return result;
    };
    // Exercise fork inheritance and exec's descriptor pass. No guest image is loaded.
    auto child = [&](int fd, int alias, Child mode)
    {
        auto& service = kernel.posix();
        auto made = service.fork(pid);
        CHECK(made);
        auto& resources = kernel.scheduler().find(made.value())->resources();
        if (mode == Child::exec)
        {
            CHECK(kernel.scheduler().close_on_exec_descriptors(resources));
        }
        int changes = 0;
        if (mode == Child::group || mode == Child::session)
        {
            CHECK(service.activate(made.value()));
            if (mode == Child::group)
            {
                changes = service.setpgid(0, 0).ok() ? 4 : 0;
            }
            else
            {
                changes = service.setsid() ? 4 : 0;
            }
            if (service.getpgid().value() == made.value())
            {
                changes += 8;
            }
            if (service.getsid().value() == made.value())
            {
                changes += 16;
            }
        }
        auto present = [&](int number)
        {
            const auto* slot = resources.files.entry(number);
            return slot && slot->used;
        };
        const int code = present(fd) + 2 * present(alias) + changes;
        CHECK(service.exit(made.value(), code) && service.activate(pid));
        return int(made.value());
    };
    auto fork_call = [&](long number, std::array<unsigned long, 6> args)
    {
        auto& service = kernel.posix();
        auto made = service.fork(pid);
        CHECK(made && service.activate(made.value()));
        model.pid = made.value();
        const auto result = call(number, args);
        model.pid = pid;
        CHECK(service.exit(made.value(), 0) && service.activate(pid) && service.wait(pid, made.value()));
        return result;
    };
    static fs::DeviceFileSystem devices;
    CHECK(devices.attach_terminals(kernel.vfs()) && kernel.vfs().mount("/dev", devices.root()));
    CHECK(kernel.vfs().mount_shm(native::shared_files.storage()));
    auto owner = [&](bool same)
    {
        auto ids = user::default_user_credentials();
        if (!same)
        {
            ids.uid = ids.euid = ids.suid = ids.uid + 1;
        }
        process.set_credentials(ids);
    };
    linux_differential({hw::user_begin, mock::memory.data(), call, child, fork_call, owner}, sequences);
    CHECK(native::retire_native_thread(t));
}

int main(int argc, char** argv)
#else
int main()
#endif
{
#ifdef OK_LINUX_DIFFERENTIAL
    if (argc == 4 && std::string_view(argv[1]) == "--child")
    {
        return linux_child_status(std::atoi(argv[2]), std::atoi(argv[3]));
    }
#endif
    static Kernel kernel;
    CHECK(kernel.boot({}));
    HostedTcpStorage tcp_storage(kernel.native_tcp());
    CHECK(kernel.scheduler().configure_cpus(2) && kernel.scheduler().set_online_cpus(3));
    auto made = kernel.scheduler().create_user_process(
        "file-io-model",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(made && kernel.posix().activate(made.value()));
    const auto pid = made.value();
    CHECK(native::activate_pool() && native::shared_files.bind(native::page_pool));
    CHECK(kernel.scheduler().set_shared_memory_files(native::shared_files));
    native::started = true;
#ifdef OK_LINUX_DIFFERENTIAL
    if (argc == 2)
    {
        differential(kernel, pid, std::strtoul(argv[1], nullptr, 10));
        return 0;
    }
#endif
    equivalence<lu::Profile::i386>(kernel, pid, 7, {4, 6, 5, 1, 0, 2});
    equivalence<lu::Profile::x86_64>(kernel, pid, 14, {9, 10, 11, 5, 7, 6});
    equivalence<lu::Profile::aarch64>(kernel, pid, 8, {0, 1, 2, 3, 4, 5});
    equivalence<lu::Profile::arm32>(kernel, pid, 7, {0, 1, 2, 3, 4, 5});
    equivalence<lu::Profile::rv64>(kernel, pid, 17, {10, 11, 12, 13, 14, 15});
    equivalence<lu::Profile::rv32>(kernel, pid, 17, {10, 11, 12, 13, 14, 15});
    equivalence<lu::Profile::loongarch64>(kernel, pid, 11, {4, 5, 6, 7, 8, 9});
    equivalence<lu::Profile::mips>(kernel, pid, 2, {4, 5, 6, 7, 0, 0});
    equivalence<lu::Profile::mips64>(kernel, pid, 2, {4, 5, 6, 7, 8, 9});
    equivalence<lu::Profile::ppc>(kernel, pid, 0, {3, 4, 5, 6, 7, 8});
    native::started = false;
}
