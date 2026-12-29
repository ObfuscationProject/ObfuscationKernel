// Bounded IPC objects and Linux wire layouts. No guest execution.
#include "ok/abi/linux_dispatch.hpp"
static unsigned unmap_visits;
#define OK_SYSV_UNMAP_VISIT() ++unmap_visits
#include "ok/ipc/sysv_control.hpp"
#undef OK_SYSV_UNMAP_VISIT

#include <cassert>
#include <cstdio>

namespace
{
using namespace ok;
using namespace ipc::sysv;
namespace lu = abi::linux_user;
using P = lu::Profile;
using Op = lu::Operation;
constexpr auto wire = lu::SysvWire::target<P::x86_64>();
constexpr Actor owner{41, 7, 8}, other{42, 10, 11};
Service service;

struct Files
{
    using File = user::native::SharedFileHandle;
    int failure{};
    usize live{};

    struct Reservation
    {
        Files* store;

        Result<File> publish()
        {
            if (store->failure == 2)
            {
                return Status::no_memory();
            }
            return File{1, ++store->live};
        }
    };

    Result<Reservation> reserve(const char*, u32, u32)
    {
        if (failure == 1)
        {
            return Status::no_memory();
        }
        return Reservation{this};
    }

    Status initialize_segment(File, usize pages)
    {
        assert(pages);
        return failure == 3 ? Status::no_memory() : Status{};
    }

    Status release_description(File)
    {
        assert(live);
        --live;
        return {};
    }
} files;

i64 control(Kind kind, i32 id, u32 cmd, u64 value = 0, Actor a = owner, u32 index = 0)
{
    Control c{wire, kind, id, index, cmd, value};
    return c.run(service, a, 42, files);
}

void segments()
{
    constexpr auto small = ShmLimits::from_pool(16384);
    static_assert(small.shmmax == 16 * 1024 * 1024 && small.shmall == 8192);
    service.limits = ShmLimits::from_pool(32768);
    const auto maximum = service.limits.shmmax;
    assert(maximum >= 3840 * 2160 * 4);
    assert(service.shmget(owner, 0, maximum + 1, 0600, 1, files) == -22);
    for (int i = 1; i <= 3; ++i)
    {
        files.failure = i;
        assert(service.shmget(owner, 5, 4097, 01640, 1, files) == -12);
        assert(!files.live && !service.pages && !service.segments.slots[0].id);
    }
    files.failure = 0;
    const i32 id = service.shmget(owner, 5, 4097, 01640, 1, files);
    Control usage{wire, Kind::shm, 0, 0, 14, 0};
    assert(usage.run(service, owner, 1, files) == 0 && usage.output == 48);
    assert(wire.load(usage.data.data(), 4) == 1 && wire.load(usage.data.data() + 8, 8) == 2);
    assert(id > 0 && files.live == 1 && service.pages == 2);
    assert(service.shmget(owner, 5, 0, 0, 1, files) == id);
    assert(service.shmget(owner, 5, 4098, 0, 1, files) == -22);
    assert(service.shmget(owner, 5, 1, 03000, 1, files) == -17);
    assert(service.shmget(other, 5, 1, 4, 1, files) == -13);
    user::GroupList groups{{8}, 1};
    const Actor member{43, 10, 11, &groups};
    assert(control(Kind::shm, id, 2, 0, member) == 0);
    assert(control(Kind::shm, id, 0, 0, other) == -1);
    assert(control(Kind::shm, 0, 13, 0, other) == -13 && control(Kind::shm, 0, 15, 0, other) == id);
    auto& s = *service.segments.find(id);
    assert(s.permits(member, 4) && !s.permits(member, 6));
    auto* first = service.reserve(s);
    service.attach(*first, s, &owner, 4096, 41, 10);
    assert(service.inherit(&owner, &other, 42, 11));
    assert(control(Kind::shm, id, 0) == 0 && s.removed() && s.attached == 2);
    assert(service.shmget(owner, 5, 0, 0, 1, files) == -2);
    unmap_visits = 0;
    service.unmap(&owner, 4096, 4096, 41, 12, files);
    assert(unmap_visits == Limits::attachments);
    assert(s.attached == 2 && !first->mapped(0) && first->mapped(1));
    service.unmap(&other, 0, 0, 42, 13, files);
    service.unmap(&owner, 8192, 4096, 41, 14, files);
    assert(!files.live && !service.pages && !service.segments.find(id));
    unmap_visits = 0;
    service.unmap(&owner, 4096, 4096, 41, 15, files);
    assert(!unmap_visits);
    const auto large = service.shmget(owner, 0, maximum, 0600, 1, files);
    assert(large > 0);
    auto& full = *service.segments.find(large);
    auto* held = service.reserve(full);
    assert(held);
    service.attach(*held, full, &owner, 4096, owner.pid, 10);
    assert(control(Kind::shm, large, 0) == 0 && full.removed());
    auto changed = other;
    changed.real_uid = owner.real_uid;
    assert(service.shmget(changed, 0, maximum, 0600, 1, files) == -28);
    assert(service.shmget(other, 0, maximum, 0600, 1, files) > 0);
    assert(service.pages == service.limits.shmall);
    assert(service.shmget(owner, 0, 1, 0600, 1, files) == -28);
    assert(full.charged_uid == owner.real_uid);
    for (usize i = 1; i < Limits::attachments; ++i)
    {
        service.attach(*service.reserve(full), full, &owner, i * maximum, 41, 10);
    }
    assert(!service.reserve(full) && !service.inherit(&owner, &other, 42, 1) && full.attached == Limits::attachments);
    service.unmap(&owner, 0, 0, 41, 13, files);
    assert(!service.segments.find(large));
    assert(service.shmget(owner, 0, maximum, 0600, 1, files) > 0);
    for (auto& row : service.segments.slots)
    {
        if (row.id)
        {
            assert(control(Kind::shm, row.id, 0, 0, row.cuid == owner.uid ? owner : other) == 0);
        }
    }
    assert(!files.live && !service.pages);
}

i64 run(Request& r)
{
    usize blocked_index{};
    return service.attempt(r, blocked_index, 55, true);
}

void semaphores()
{
    constexpr Kind k = Kind::sem;
    assert(service.semget(owner, 1, 0, 01000, 0) == -22);
    const i32 id = service.semget(owner, 1, 2, 01600, 0);
    Control usage{wire, k, 0, 0, 19, 0};
    assert(usage.run(service, owner, 1, files) == 0 && usage.output == 40);
    assert(wire.load(usage.data.data() + 28, 4) == 1 && wire.load(usage.data.data() + 36, 4) == 2);
    auto& s = *service.sets.find(id);
    assert(control(k, id, 16, 32768) == -34 && control(k, id, 16, 1, other) == -13);
    assert(control(k, id, 12, 0, owner, 2) == -22 && control(k, id, 12) == 0);
    assert(control(k, 0, 18) == id && control(k, 0, 20, 0, other) == id);
    Request r{.id = id, .pid = 41, .count = 2};
    r.changes[0] = {0, 1, undo_flag};
    r.changes[1] = {1, -1, nowait};
    assert(run(r) == -11 && !s.values[0]);
    r.changes[1] = {0, 2, undo_flag};
    assert(run(r) == 0 && s.values[0] == 3 && control(k, id, 11) == 41);
    service.exit(42, 1);
    assert(s.values[0] == 3);
    service.exit(41, 2);
    assert(!s.values[0]);
    assert(run(r) == 0 && control(k, id, 16, 9) == 0);
    service.exit(41, 2);
    assert(s.values[0] == 9);
    Control all{wire, k, id, 0, 17, 0};
    assert(run(r) == 0);
    wire.store(all.data.data() + 2, 32768, 2);
    assert(all.run(service, owner, 42, files) == -34 && s.values[0] == 12);
    wire.store(all.data.data() + 2, 0, 2);
    wire.store(all.data.data(), 10, 2);
    assert(all.run(service, owner, 42, files) == 0);
    service.exit(41, 3);
    assert(s.values[0] == 10);
    r.count = 1;
    r.changes[0] = {1, -1, 0};
    for (usize i = 0; i < 2; ++i)
    {
        auto& w = service.waits[i];
        w.ticket = {2 - i, 2 - i, 1};
        w.request = r;
        w.order = 2 - i;
        w.request.pid = 2 - i;
    }
    assert(control(k, id, 14, 0, owner, 1) == 2);
    s.values[1] = 1;
    usize woke{};
    auto wake = [&](sched::WaitTicket t)
    {
        assert(t.owner == ++woke);
        return true;
    };
    service.pump(1, wake);
    assert(woke == 1 && !s.values[1] && control(k, id, 14, 0, owner, 1) == 1);
    assert(control(k, id, 0) == 0);
    service.pump(1, wake);
    assert(woke == 2 && service.waits[0].result == -43 && service.waits[1].result == 0);
    service.cancel(1);
    service.cancel(2);
    r.id = service.semget(owner, 1, 1, 01600, 0);
    assert(r.id != id && control(k, id, 12) == -22);
    r.changes[0] = {0, 1, undo_flag};
    for (usize i = 1; i <= Limits::undo; ++i)
    {
        r.pid = i;
        assert(run(r) == 0);
    }
    ++r.pid;
    assert(run(r) == -12 && control(k, r.id, 12) == Limits::undo);
    assert(control(k, r.id, 0) == 0);
    for (auto& row : service.adjustments)
    {
        assert(!row.id);
    }
}

void messages()
{
    constexpr Kind k = Kind::msg;
    const i32 id = service.msgget(owner, 0, 0600, 1);
    Request send{.action = Action::send, .id = id, .pid = 41, .flags = nowait};
    Request recv{.action = Action::receive, .id = id, .pid = 42, .flags = nowait, .count = 1};
    assert(run(recv) == -42);
    for (auto type : {5, 2, 3})
    {
        send.payload = {type, 2, {static_cast<u8>(type), 9}};
        assert(run(send) == 0);
    }
    assert(run(recv) == -7);
    Control usage{wire, k, 0, 0, 12, 0};
    assert(usage.run(service, owner, 1, files) == 0 && usage.output == 32);
    assert(wire.load(usage.data.data(), 4) == 1 && wire.load(usage.data.data() + 4, 4) == 3);
    assert(wire.load(usage.data.data() + 16, 4) == Limits::msgmni && wire.load(usage.data.data() + 24, 4) == 6);
    recv.flags = copy;
    assert(run(recv) == -22);
    recv.flags = copy | except | nowait;
    assert(run(recv) == -22);
    recv.flags = nowait | noerror | copy;
    recv.payload.type = 1;
    assert(run(recv) == 1 && recv.payload.data[0] == 2);
    recv.flags = nowait | noerror;
    recv.payload.type = -4;
    assert(run(recv) == 1 && recv.payload.type == 2);
    recv.flags |= except;
    recv.payload.type = 5;
    assert(run(recv) == 1 && recv.payload.type == 3);
    recv.payload.type = 0;
    assert(run(recv) == 1 && recv.payload.type == 5);
    auto& q = *service.queues.find(id);
    assert(!q.bytes && !q.count);
    Control ctl{wire, k, id, 0, 1, 0};
    wire.store(ctl.data.data() + 4, owner.uid, 4);
    wire.store(ctl.data.data() + 20, 0600, 4);
    wire.store(ctl.data.data() + wire.qbytes(), 2, 8);
    assert(!ctl.run(service, owner, 1, files) && q.limit == 2);
    assert(run(send) == 0 && run(send) == -11);
    assert(control(k, 0, 11) == id && control(k, 0, 13, 0, other) == id);
    assert(control(k, id, 0) == 0 && run(recv) == -43);
    for (auto& m : service.messages)
    {
        assert(!m.queue);
    }
    send.id = service.msgget(owner, 0, 0600, 1);
    send.payload.size = 0;
    for (usize i = 0; i < Limits::messages; ++i)
    {
        assert(run(send) == 0);
    }
    assert(run(send) == -12 && service.queues.find(send.id)->count == Limits::messages);
    assert(control(k, send.id, 0) == 0);
}

template <P profile>
void layout(usize shm, usize sem, usize msg, usize bytes, usize atime, usize count, usize qbytes)
{
    constexpr auto w = lu::SysvWire::target<profile>();
    assert(w.size(Kind::shm) == shm && w.size(Kind::sem) == sem && w.size(Kind::msg) == msg);
    constexpr bool big = profile == P::mips || profile == P::mips64 || profile == P::ppc;
    assert(w.big == big);
    const auto id = service.shmget(owner, 0, 8193, 0600, 1, files);
    assert(id > 0);
    service.segments.find(id)->resident = 1;
    Control info{w, Kind::shm, 0, 0, 14, 0};
    assert(!info.run(service, owner, 2, files) && info.output == 6 * w.word);
    assert(w.load(info.data.data(), 4) == 1);
    assert(w.load(info.data.data() + w.word, w.word) == 3);
    assert(w.load(info.data.data() + 2 * w.word, w.word) == 1);
    assert(w.load(info.data.data() + 3 * w.word, w.word) == 0);
    assert(control(Kind::shm, id, 0) == 0);

    using Codec = lu::Codec<profile>;
    for (usize i = static_cast<usize>(Op::shmget); i <= static_cast<usize>(Op::ipc); ++i)
    {
        const auto op = static_cast<Op>(i);
        if (auto n = Codec::syscall_number(op))
        {
            assert(lu::ClassifiedCall<profile>(*n).operation() == op);
        }
    }
    constexpr bool mux = profile == P::i386 || profile == P::mips || profile == P::ppc;
    assert(Codec::syscall_number(Op::ipc).has_value() == mux);
    assert(Codec::syscall_number(Op::semop) || mux);
    assert(Codec::syscall_number(Op::semtimedop) || Codec::syscall_number(Op::semtimedop_time64));
    constexpr u64 stamp = 0x123489abcdefULL;
    u8 b[128]{};
    Segment s;
    s.id = 32768;
    s.key = 0x12345678;
    s.attach_time = stamp;
    s.bytes = 9000;
    w.encode(b, s);
    assert(b[0] == (big ? 0x12 : 0x78) && w.load(b + bytes, w.word) == 9000);
    assert(w.load(b + atime, 4) == 0x89abcdef);
    assert(profile == P::mips ? w.load(b + 64, 2) == 0x1234 : w.load(b + atime + (big ? -4 : 4), 4) == 0x1234);
    Set set;
    set.operation = stamp;
    set.count = 11;
    w.encode(b, set);
    assert(w.load(b + count, w.word) == 11);
    if (profile == P::mips)
    {
        assert(w.load(b + 36, 4) == 0x89abcdef && w.load(b + 48, 4) == 0x1234);
    }
    else
    {
        assert(w.load(b + w.perm, 8) == stamp);
    }
    Queue q;
    q.sent = stamp;
    q.limit = 123;
    w.encode(b, q);
    assert(w.load(b + w.perm, 8) == stamp && w.load(b + qbytes, w.word) == 123);
    if constexpr (mux)
    {
        uptr result{};
        auto read = [&](uptr p, u8* data, usize)
        {
            assert(p == 55);
            w.store(data, 99, 4);
            w.store(data + 4, -7, 4);
            return true;
        };
        for (auto call : {1, 2, 3, 4, 11, 12, 13, 14, 21, 22, 23, 24})
        {
            Op op = Op::ipc;
            std::array<u64, 6> a{static_cast<u64>(call), 10, 20, 30, 55, 66};
            assert(!w.multiplex(op, a, result, read) && op != Op::ipc);
            if (call == 12)
            {
                assert(a[1] == 99 && w.signed_word(a[3]) == -7 && a[4] == 30);
            }
            if (call == 21)
            {
                assert(result == 30 && a[1] == 55 && a[2] == 20);
            }
            if (call == 3)
            {
                assert(a[3] == 99);
            }
        }
    }
}
} // namespace

int main()
{
    segments();
    semaphores();
    messages();
    for (auto kind : {Kind::shm, Kind::sem, Kind::msg})
    {
        Control c{wire, kind, 0, 0, 3, 0};
        assert(c.run(service, owner, 1, files) == 0 && c.output);
        c.cmd = c.stat() + 1;
        c.output = 0;
        assert(c.run(service, owner, 1, files) == 0 && c.output);
    }
    layout<P::i386>(84, 64, 88, 36, 40, 52, 68);
    layout<P::x86_64>(112, 104, 120, 48, 56, 80, 88);
    layout<P::aarch64>(112, 88, 120, 48, 56, 64, 88);
    layout<P::arm32>(84, 64, 88, 36, 40, 52, 68);
    layout<P::rv64>(112, 88, 120, 48, 56, 64, 88);
    layout<P::rv32>(84, 64, 88, 36, 40, 52, 68);
    layout<P::loongarch64>(112, 88, 120, 48, 56, 64, 88);
    layout<P::mips>(72, 56, 88, 36, 40, 44, 68);
    layout<P::mips64>(112, 88, 120, 48, 60, 64, 88);
    layout<P::ppc>(96, 80, 104, 76, 52, 64, 80);
    std::puts("PASS Linux System V IPC objects and ten wire layouts (hosted)");
}
