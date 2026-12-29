// Use the pipe fixture's syscall registers and bounded copy backend.
template <lu::Profile P, class Call>
void sysv_calls(Call call)
{
    using Op = lu::Operation;
    using Codec = lu::Codec<P>;
    constexpr auto wire = lu::SysvWire::target<P>();
    constexpr uptr addr = hw::user_begin + 1024;
    auto* p = reinterpret_cast<u8*>(mock::memory.data() + 1024);
    ipc::sysv::objects.limits = ipc::sysv::ShmLimits::from_pool(32768);
    CHECK(call(Op::shmget, {0, 0, 0600}) == -22);
    CHECK(call(Op::shmctl, {0, 3, addr}) == 0);
    CHECK(wire.load(p, wire.word) == 33554432);
    CHECK(wire.load(p + 4 * wire.word, wire.word) == 16384);
    CHECK(call(Op::shmctl, {0, 3, 0}) == -14);
    CHECK(call(Op::shmat, {0, 0, 040000}) == -22);
    CHECK(call(Op::shmdt, {0}) == -22);
    const auto set = static_cast<uptr>(call(Op::semget, {0, 2, 0600}));
    CHECK(set > 0 && set <= 0x7fffffff);
    const uptr value = P == lu::Profile::mips64 ? u64{3} << 32 : 3;
    CHECK(call(Op::semctl, {set, 1, 16, value}) == 0);
    CHECK(call(Op::semctl, {set, 1, 12}) == 3);
    CHECK(call(Op::semctl, {set, 0, 17, 0}) == -14);
    CHECK(call(Op::semctl, {set, 1, 12}) == 3);
    CHECK(call(Op::semctl, {set, 0, 2, addr}) == 0);
    CHECK(wire.load(p + 20, 4) == 0600);
    wire.store(p, 1, 2);
    wire.store(p + 2, -3, 2);
    wire.store(p + 4, 0, 2);
    std::memset(p + 8, 0, 16);
    if constexpr (wire.word == 4)
    {
        wire.store(p + 16, 0xfedcba9800000000ULL, 8);
        CHECK(call(Op::semtimedop_time64, {set, addr, 1, addr + 8}) == 0);
        CHECK(call(Op::semtimedop_time64, {set, addr, 1, addr + 8}) == -11);
        wire.store(p + 16, 1000000000, 8);
        CHECK(call(Op::semtimedop_time64, {set, addr, 1, addr + 8}) == -22);
    }
    else
    {
        CHECK(call(Op::semop, {set, addr, 1}) == 0);
    }
    if constexpr (Codec::syscall_number(Op::ipc))
    {
        wire.store(p + 2, 2, 2);
        CHECK(call(Op::ipc, {1, set, 1, 0}, addr) == 0);
        wire.store(p, 0, 4);
        CHECK(call(Op::ipc, {3, set, 1, 12}, addr) == 2);
        CHECK(call(Op::ipc, {3, set, 1, 12}, 0) == -22);
    }
    CHECK(call(Op::semctl, {set, 0, 0}) == 0);
    CHECK(call(Op::semctl, {set, 0, 2, addr}) == -22);
    const auto queue = static_cast<uptr>(call(Op::msgget, {0, 0600}));
    CHECK(queue > 0 && queue <= 0x7fffffff);
    CHECK(call(Op::msgrcv, {queue, addr, 4, 0}, 04000) == -42);
    wire.store(p, 17, wire.word);
    p[wire.word] = 0x55;
    CHECK(call(Op::msgsnd, {queue, addr, 1, 0}) == 0);
    CHECK(call(Op::msgrcv, {queue, addr + 32, 0, 0}, 04000) == -7);
    CHECK(call(Op::msgrcv, {queue, addr + 32, 1, static_cast<uptr>(-20)}, 04000) == 1);
    CHECK(wire.load(p + 32, wire.word) == 17 && p[32 + wire.word] == 0x55);
    CHECK(call(Op::msgctl, {queue, 0}) == 0);
    std::printf("PASS Linux IPC %s\n", Codec::profile.name);
}
