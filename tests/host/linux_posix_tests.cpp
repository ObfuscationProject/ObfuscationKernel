// Hosted Linux adapters, including the MIPS register and byte conventions.
#define OK_SYSCALL_ORIGIN_MODEL 1
#include "native_clock_model.hpp"

namespace
{
using O = lu::Operation;
constexpr uptr buffer = hw::user_begin + 64;

template <lu::Profile P>
struct Calls
{
    Kernel& kernel;
    sched::ProcessId pid;
    using Codec = lu::Codec<P>;

    i64 operator()(O op, std::array<uptr, 4> arguments) const
    {
        const auto number = Codec::syscall_number(op);
        CHECK(number);
        hw::UserFrame frame{};
        constexpr usize nr = P == lu::Profile::i386     ? 7
                             : P == lu::Profile::x86_64 ? 14
                                                        : Codec::profile.number_register;
        frame.registers[nr] = *number;
        for (usize i = 0; i < arguments.size(); ++i)
        {
            constexpr usize x86[]{4, 6, 5, 1}, amd64[]{9, 10, 11, 5};
            const usize slot = P == lu::Profile::i386     ? x86[i]
                               : P == lu::Profile::x86_64 ? amd64[i]
                                                          : Codec::profile.argument_registers[i];
            frame.registers[slot] = arguments[i];
        }
        bool done = true;
        auto result = user::linux_bootstrap::dispatch<P>(
            kernel,
            pid,
            frame,
            done,
            [&](hw::Syscall call, bool& complete) { return native::dispatch(kernel, pid, call, complete); }
        );
        CHECK(done && user::linux_bootstrap::complete<P>(frame, result));
        const auto returned = lu::NativeBridge<P>::decode_return(frame);
        CHECK(
            returned
            && (result < 0 ? returned.value().error == -result : returned.value().value == static_cast<u64>(result))
        );
        return result;
    }

    static void put(usize at, u32 word)
    {
        for (usize i = 0; i < 4; ++i)
        {
            mock::memory[64 + at + i] = static_cast<std::byte>(word >> (8 * (Codec::profile.big_endian ? 3 - i : i)));
        }
    }

    static u64 get(usize at, usize width = 4)
    {
        u64 result = 0;
        for (usize i = 0; i < width; ++i)
        {
            result = (result << 8)
                     | static_cast<u8>(mock::memory[64 + at + (Codec::profile.big_endian ? i : width - 1 - i)]);
        }
        return result;
    }
};

template <lu::Profile P>
void queued_info(Calls<P> call)
{
    using Wire = native::SignalInfoCodec<P>;
    constexpr bool mips = P == lu::Profile::mips || P == lu::Profile::mips64;
    constexpr usize start = lu::Codec<P>::profile.word_bytes == 8 ? 16 : 12;
    for (i32 code : {-1, -4, -6, 128})
    {
        mock::memory.fill(std::byte{});
        call.put(0, 10);
        call.put(mips ? 4 : 8, static_cast<u32>(code));
        call.put(mips ? 8 : 4, 42);
        call.put(start, 1234);
        call.put(start + 4, 4321);
        call.put(start + 8, 0x87654321);
        if constexpr (start == 16)
        {
            call.put(start + 12, 0x12345678);
        }
        std::array<std::byte, Wire::bytes> data{}, encoded{};
        std::memcpy(data.data(), mock::memory.data() + 64, data.size());
        const auto info = Wire::queued(data, 10);
        CHECK(info.signal == 10 && info.sender_pid == 1234 && info.sender_uid == 4321);
        CHECK(info.value == call.get(start + 8, lu::Codec<P>::profile.word_bytes));
        CHECK(Wire::encode(info, encoded) && encoded == data);
    }
}

template <lu::Profile P>
void scheduling(Calls<P> call)
{
    auto& scheduler = call.kernel.scheduler();
    const auto tid = scheduler.current_thread()->tid;
    CHECK(call.kernel.posix().set_identity(0, 0));
    CHECK(call(O::sched_getscheduler, {0}) == 0);
    CHECK(call(O::sched_getscheduler, {~uptr{0}}) == -22);
    CHECK(call(O::sched_getscheduler, {123456}) == -3);
    for (u32 p : {0, 1, 2, 3, 5, 6})
    {
        const bool real = p == 1 || p == 2;
        CHECK(call(O::sched_get_priority_min, {p}) == (real ? 1 : 0));
        CHECK(call(O::sched_get_priority_max, {p}) == (real ? 99 : 0));
    }
    CHECK(call(O::sched_get_priority_min, {4}) == -22 && call(O::sched_get_priority_max, {99}) == -22);
    for (auto op : {O::sched_rr_get_interval, O::sched_rr_get_interval_time64})
    {
        if (lu::Codec<P>::syscall_number(op))
        {
            const usize width = op == O::sched_rr_get_interval_time64 ? 8 : lu::Codec<P>::profile.word_bytes;
            mock::memory.fill(std::byte{0xaa});
            CHECK(call(op, {tid, buffer}) == 0 && !call.get(0, width) && call.get(width, width) == 10000000);
            CHECK(mock::memory[64 + width * 2] == std::byte{0xaa});
            CHECK(call(op, {0, 1}) == -14 && call(op, {123456, buffer}) == -3);
        }
    }
    CHECK(call(O::sched_getparam, {tid, buffer}) == 0 && !call.get(0));
    CHECK(call(O::sched_getparam, {tid, 1}) == -14 && call(O::sched_setparam, {0, 0}) == -22);
    CHECK(call(O::sched_setparam, {tid, buffer}) == 0);
    CHECK(call(O::sched_setscheduler, {0, 1, buffer}) == -22);
    CHECK(call(O::sched_setscheduler, {0, 4, buffer}) == -22);
    CHECK(call(O::sched_setscheduler, {0, 3, buffer}) == 0);
    CHECK(call(O::sched_getscheduler, {tid}) == 3);
    const auto child = scheduler.create_thread(call.pid, scheduler.current_thread()->context);
    CHECK(child && call(O::sched_getscheduler, {child.value()}) == 3);
    CHECK(call(O::sched_setscheduler, {child.value(), 5, buffer}) == 0);
    CHECK(call(O::sched_getscheduler, {child.value()}) == 5 && call(O::sched_getscheduler, {0}) == 3);
    CHECK(scheduler.exit_thread(call.pid, child.value()));
    CHECK(call(O::sched_getparam, {child.value(), buffer}) == -3);
    mock::memory.fill(std::byte{0xaa});
    CHECK(call(O::sched_getattr, {tid, buffer, 48}) == 0);
    CHECK(call.get(0) == 48 && call.get(4) == 3 && call.get(24, 8) == sched::fair_granule_ns);
    CHECK(mock::memory[64 + 48] == std::byte{0xaa});
    CHECK(call(O::sched_getattr, {tid, buffer, 47}) == -22 && call(O::sched_getattr, {tid, buffer, 56, 1}) == -22);
    CHECK(call(O::sched_getattr, {tid, buffer, 56}) == 0 && call.get(52) == 1024);
    call.put(4, 0);
    CHECK(call(O::sched_setattr, {0, buffer}) == 0 && call(O::sched_getscheduler, {0}) == 0);
    call.put(0, 27);
    CHECK(call(O::sched_setattr, {tid, buffer}) == -7 && call.get(0) == 56);
    call.put(0, 1);
    CHECK(call(O::sched_setscheduler, {0, 1, buffer}) == -1);
    CHECK(call.kernel.posix().set_identity(1000, 1000));
    CHECK(call(O::sched_setscheduler, {0, 2, buffer}) == -1);
    CHECK(call(O::sched_setparam, {tid, buffer}) == -22);
    call.put(0, 0);
    CHECK(call(O::sched_setscheduler, {0, 5, buffer}) == 0);
    CHECK(call(O::sched_setscheduler, {0, 0, buffer}) == -1);
    CHECK(call.kernel.posix().set_identity(0, 0));
    CHECK(call(O::sched_setscheduler, {0, 0, buffer}) == 0);
    CHECK(sched::charged_runtime(10000, -20, sched::SharingPolicy::idle) > sched::nice_runtime(10000, 19));
}

template <lu::Profile P>
void locks(Calls<P> call)
{
    using Limits = lu::ResourceLimitCodec<P>;
    constexpr uptr unit = P == lu::Profile::ppc ? 0x2000 : 1;
    constexpr uptr at = hw::user_begin, step = hw::page_size;
    auto& r = call.kernel.scheduler().find(call.pid)->resources();
    CHECK(call.kernel.posix().set_identity(1000, 1000));
    const auto set_limit = [&](u64 current)
    {
        std::array<u8, 16> record{};
        Limits::encode(record, {current, 2 * step}, Limits::Call::wide);
        std::memcpy(mock::memory.data() + 64, record.data(), record.size());
        CHECK(call(O::prlimit64, {0, Limits::mips ? 9u : 8u, buffer}) == 0);
        CHECK(r.limits.other[8].current == current);
    };
    set_limit(0);
    CHECK(call(O::mlock, {at, 1}) == -1 && call(O::mlockall, {unit}) == -1);
    CHECK(call(O::mlock2, {at, 1, 2}) == -22);
    CHECK(call(O::mlockall, {0}) == -22 && call(O::mlockall, {4 * unit}) == -22);
    CHECK(call(O::mlockall, {8 * unit | unit}) == -22);
    set_limit(step);
    CHECK(call(O::mlock, {at + 7, 1}) == 0 && r.native_pages[0].locked);
    CHECK(call(O::mlock2, {at, step, 1}) == 0);
    CHECK(call(O::mlock, {at + 1, step}) == -12);
    CHECK(call(O::mlockall, {unit}) == -12 && !r.native_pages[1].locked);
    CHECK(call(O::munlock, {at, 1}) == 0 && !r.native_pages[0].locked);
    CHECK(call(O::munlock, {at + 2 * step, 1}) == -12);
    CHECK(call(O::mlock, {at + 2 * step, 1}) == -12);
    CHECK(call(O::mlock2, {at + step, 1, 0}) == 0);
    CHECK(call(O::munlockall, {}) == 0 && !r.native_pages[1].locked);
    set_limit(2 * step);
    CHECK(call(O::mlockall, {unit * 7}) == 0 && r.native_pages[0].locked && r.native_pages[1].locked);
    CHECK(r.lock_future == sched::ProcessResources::LockFuture::on_fault);
    CHECK(call(O::munlockall, {}) == 0 && !r.native_pages[0].locked && !r.native_pages[1].locked);
    CHECK(call.kernel.posix().set_identity(0, 0));
}
} // namespace

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    const auto pid = kernel.scheduler().create_user_process(
        "posix",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(pid && kernel.posix().activate(pid.value()));
    auto& r = kernel.scheduler().find(pid.value())->resources();
    r.personality = sched::UserPersonality::linux;
    mock::spaces_enabled = true;
    CHECK(native::allocate(r.native_pages, hw::user_begin, hw::page_read));
    CHECK(native::allocate(r.native_pages, hw::user_begin + hw::page_size, hw::page_read));
    auto space = native::create_page_space(r.native_pages);
    CHECK(space);
    r.native_space = space.value();
    CHECK(native::page_memory_map(r.native_pages, r.memory));
    [&]<usize... I>(std::index_sequence<I...>)
    {
        (queued_info(Calls<static_cast<lu::Profile>(I)>{kernel, pid.value()}), ...);
        (scheduling(Calls<static_cast<lu::Profile>(I)>{kernel, pid.value()}), ...);
        (locks(Calls<static_cast<lu::Profile>(I)>{kernel, pid.value()}), ...);
    }(std::make_index_sequence<static_cast<usize>(lu::Profile::count)>{});
    native::release(r.native_space, r.native_pages);
    std::puts("PASS Linux queued siginfo, scheduling and memory lock adapters, ten hosted profiles");
}
