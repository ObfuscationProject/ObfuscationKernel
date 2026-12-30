#include "../../src/user/runtime/mqueue_abi.hpp"
#include "../../src/user/signals/process_pending.hpp"
#include "ok/abi/linux_dispatch.hpp"
#include "ok/user/native_signal_info.hpp"

#include <cassert>

using namespace ok;
using namespace ok::abi::linux_user;

template <Profile P>
void check_queue(u32 base, usize width, bool big)
{
    using Q = QueueCodec<P>;
    using C = Codec<P>;
    using O = Operation;
    usize n{};
    for (auto op : {O::mq_open, O::mq_unlink, O::mq_timedsend, O::mq_timedreceive, O::mq_notify, O::mq_getsetattr})
    {
        const bool absent = P == Profile::rv32 && (n == 2 || n == 3);
        auto number = C::syscall_number(op);
        assert(absent ? !number : number == base + n && ClassifiedCall<P>(*number).operation() == op);
        ++n;
    }
    for (auto op : {O::mq_timedsend_time64, O::mq_timedreceive_time64})
    {
        auto number = C::syscall_number(op);
        assert(
            width == 8 ? !number : number == (P == Profile::mips ? 4418u : 418u) + (op == O::mq_timedreceive_time64)
        );
        assert(queue_arguments(op) == 5 && C::timespec_size(Q::format(op)) == 16);
        if (number)
        {
            assert(ClassifiedCall<P>(*number).operation() == op);
            std::array<u8, 16> ts{};
            ts[big ? 3 : 4] = 1;
            ts[big ? 15 : 8] = 9;
            auto decoded = C::decode_timespec(ts, Q::format(op));
            assert(decoded && decoded.value().seconds == 4294967296LL && decoded.value().nanoseconds == 9);
            ts[big ? 12 : 11] = 0x40;
            assert(!C::decode_timespec(ts, Q::format(op)));
        }
    }
    assert(C::timespec_size(Q::format(O::mq_timedsend)) == 2 * width);
    assert(Q::Flags::nonblock == ((P == Profile::mips || P == Profile::mips64) ? 0200 : 04000));
    QueueAttributes attr{-1, 0x1234, 8192, 3};
    auto bytes = Q::encode(attr);
    assert(bytes.size() == 8 * width && Q::decode(bytes) == attr);
    assert(bytes[big ? 2 * width - 1 : width] == 0x34 && bytes[big ? 2 * width - 2 : width + 1] == 0x12);
    for (usize i = 4 * width; i < bytes.size(); ++i)
    {
        assert(!bytes[i]);
    }
    std::array<u8, 64> event{};
    event[big ? width - 1 : 0] = 0x45;
    event[big ? 0 : width - 1] = 0x12;
    event[width + (big ? 3 : 0)] = 10;
    event[width + (big ? 7 : 4)] = 1;
    auto e = Q::decode_sigevent(event);
    assert(e.signal == 10 && e.notify == 1 && e.value == ((u64{0x12} << (8 * (width - 1))) | 0x45));
    event[width + (big ? 7 : 4)] = 2;
    const auto thread = Q::decode_sigevent(event);
    assert(thread.notify == sigev_thread && thread.signal == 10 && thread.value == e.value);
    assert(Q::priority(0x1234)[big ? 3 : 0] == 0x34);
    using Wire = user::native::SignalInfoCodec<P>;
    sched::PendingSignalInfo info{
        .signal = 10,
        .code = (P == Profile::mips || P == Profile::mips64) ? -4 : -3,
        .sender_pid = 17,
        .sender_uid = 32,
        .value = e.value
    };
    std::array<std::byte, 128> signal{};
    assert(Wire::encode(info, signal));
    assert(signal[Wire::code_offset + (big ? 3 : 0)] == static_cast<std::byte>(info.code));
    assert(signal[Wire::value_offset + (big ? width - 1 : 0)] == std::byte{0x45});
    assert(signal[Wire::pid_offset + (big ? 3 : 0)] == std::byte{17});
    using Pending = user::native::ProcessPendingSignals<Wire::maximum_signal, 1>;
    Pending pending;
    typename Pending::Delivery delivery;
    assert(pending.reset({1, 1, 1}));
    info.signal = 42;
    assert(pending.enqueue_value(info) == Pending::Queue::Enqueue::invalid);
    assert(pending.enqueue({41, 0, 1}) == Pending::Enqueue::queued);
    assert(pending.enqueue({42, 0, 1}) == Pending::Enqueue::queued);
    assert(pending.enqueue_message(info) == Pending::Queue::Enqueue::full);
    assert(pending.peek({}, delivery) && delivery.info.signal == 41 && pending.consume(delivery));
    assert(pending.enqueue_message(info) == Pending::Queue::Enqueue::queued);
    assert(pending.peek({}, delivery) && delivery.info == info && pending.consume(delivery));
    assert(!pending.peek({}, delivery));
    info.sender_pid = 0;
    assert(!Wire::encode(info, signal));
    RegisterFile frame{};
    frame.integer[C::profile.number_register] = base + 2;
    if constexpr (P == Profile::mips)
    {
        assert(!C::decode_call(frame, 5));
        std::array<u8, 20> stack{};
        stack[17] = 1;
        assert(C::decode_call(frame, 5, stack).value().arguments[4] == 65536);
    }
    else
    {
        assert(C::decode_call(frame, 5));
    }
}

int main()
{
    check_queue<Profile::i386>(277, 4, false);
    check_queue<Profile::x86_64>(240, 8, false);
    check_queue<Profile::aarch64>(180, 8, false);
    check_queue<Profile::arm32>(274, 4, false);
    check_queue<Profile::rv64>(180, 8, false);
    check_queue<Profile::rv32>(180, 4, false);
    check_queue<Profile::loongarch64>(180, 8, false);
    check_queue<Profile::mips>(4271, 4, true);
    check_queue<Profile::mips64>(5230, 8, true);
    check_queue<Profile::ppc>(262, 4, true);
}
