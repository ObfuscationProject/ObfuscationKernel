#pragma once
#include "ok/ipc/sysv_control.hpp"
#include "private.hpp"

namespace ok::user::native
{
inline namespace runtime_detail
{
namespace sv = ::ok::ipc::sysv;
// Each kind of descriptor wait has a tag of its own; 0x53 and 0x54 are the file requests'.
static_assert(
    !sv::wait_key(sched::mqueue_wait_key({}, false)) && !sv::wait_key(sched::mqueue_block_key)
    && !sv::wait_key(sched::mqueue_timed_key) && !sv::wait_key(sched::inotify_wait_key({}))
    && !sv::wait_key(sched::route_wait_key(0)) && !sv::wait_key(u64{0x53} << 56) && !sv::wait_key(u64{0x54} << 56)
);
static_assert(
    smp::LockRank::mm < smp::LockRank::sysv && smp::LockRank::sysv < smp::LockRank::task
    && smp::LockRank::sysv < smp::LockRank::shared_files
);
using SysvGuard = sv::Service::Lock::Guard;

u64 sysv_time()
{
    const auto now = arch::realtime();
    return now ? now.value().seconds : 0;
}

void sysv_pump(Kernel& kernel, u64 time)
{
    sv::objects.pump(
        time,
        [&](sched::WaitTicket ticket) { return kernel.scheduler().complete_wait(ticket, sched::WaitCompletion::ready); }
    );
}

bool sysv_completed(sched::WaitTicket ticket)
{
    const SysvGuard guard(sv::objects.lock);
    const auto* w = sv::objects.waiter(ticket.owner, ticket.thread);
    return w && w->ticket == ticket && w->done;
}

void sysv_cancel(u64 pid, u64 tid)
{
    const SysvGuard guard(sv::objects.lock);
    sv::objects.cancel(
        pid,
        tid,
        [](sched::WaitTicket ticket)
        {
            if (runtime_kernel)
            {
                static_cast<void>(runtime_kernel->scheduler().complete_wait(ticket, sched::WaitCompletion::cancelled));
            }
        }
    );
}

void sysv_release(sched::ProcessControlBlock& process, bool exiting)
{
    const auto time = sysv_time();
    const SysvGuard guard(sv::objects.lock);
    sv::objects.unmap(&process.resources(), 0, 0, process.pid(), time, shared_files);
    if (exiting)
    {
        sv::objects.exit(process.pid(), time);
        if (runtime_kernel)
        {
            sysv_pump(*runtime_kernel, time);
        }
    }
    else
    {
        sv::objects.cancel(process.pid());
    }
}

void sysv_shutdown()
{
    const SysvGuard guard(sv::objects.lock);
    for (auto& segment : sv::objects.segments.slots)
    {
        if (segment.id)
        {
            segment.mode |= 01000;
            sv::objects.reap(segment, shared_files);
        }
    }
    for (auto& set : sv::objects.sets.slots)
    {
        set = {};
    }
    for (auto& q : sv::objects.queues.slots)
    {
        q = {};
    }
    for (auto& m : sv::objects.messages)
    {
        m.queue = 0;
    }
    for (auto& w : sv::objects.waits)
    {
        w.order = 0;
    }
    for (auto& row : sv::objects.adjustments)
    {
        row = {};
    }
}

bool sysv_fork(sched::ProcessResources& parent, sched::ProcessResources& child, u64 pid)
{
    const auto time = sysv_time();
    const SysvGuard guard(sv::objects.lock);
    return sv::objects.inherit(&parent, &child, pid, time);
}

void sysv_unmap(sched::ProcessResources& resources, uptr address, usize size)
{
    const auto time = sysv_time();
    const SysvGuard guard(sv::objects.lock);
    sv::objects.unmap(&resources, address, size, 0, time, shared_files);
}

void sysv_mapped(sched::ProcessResources& resources, sv::Attachment& m, uptr address)
{
    const auto time = sysv_time();
    const SysvGuard guard(sv::objects.lock);
    sv::objects.attach(m, *sv::objects.segments.find(m.id), &resources, address, m.pid, time);
}

i64 sysv_attach(
    sched::ProcessResources& resources,
    sv::Actor actor,
    i32 id,
    uptr hint,
    u32 flags,
    lu::SysvWire wire,
    uptr result
)
{
    constexpr usize page = sv::Limits::page;
    const bool readonly = flags & 010000, remap = flags & 040000;
    if (flags & ~070000u)
    {
        return -95;
    }
    if (flags & 020000)
    {
        hint &= ~uptr(page - 1);
    }
    if ((hint & (page - 1)) || (!hint && remap))
    {
        return -22;
    }
    if (result && !uaccess::user_range(resources.native_space, result, wire.word, true))
    {
        return -14;
    }
    sv::Attachment* slot;
    SharedFileHandle file;
    usize length;
    {
        const SysvGuard guard(sv::objects.lock);
        auto* s = sv::objects.segments.find(id);
        if (!s)
        {
            return -22;
        }
        if (!s->permits(actor, readonly ? 4 : 6))
        {
            return -13;
        }
        slot = sv::objects.reserve(*s);
        if (!slot)
        {
            return -12;
        }
        slot->pid = actor.pid;
        length = s->pages() * page;
        file = s->file;
    }
    auto mapped = native_mmap(
        resources,
        hint,
        length,
        posix::prot_READ | (readonly ? 0 : posix::prot_WRITE),
        posix::map_SHARED | (hint ? (remap ? posix::map_FIXED : linux_map_fixed_noreplace) : 0),
        0,
        0,
        nullptr,
        length,
        file,
        !readonly,
        {},
        false,
        slot
    );
    if (!mapped)
    {
        const SysvGuard guard(sv::objects.lock);
        *slot = {};
        auto& s = *sv::objects.segments.find(id);
        --s.pending;
        sv::objects.reap(s, shared_files);
        return mapped.status().code() == StatusCode::no_memory ? -12 : -22;
    }
    if (!result)
    {
        return mapped.value();
    }
    u8 out[8]{};
    wire.store(out, mapped.value(), wire.word);
    if (!uaccess::copy_to_user(resources.native_space, result, out, wire.word))
    {
        static_cast<void>(native_munmap(resources, mapped.value(), length));
        return -14;
    }
    return 0;
}

i64 sysv_control(Kernel& kernel, sched::ProcessResources& resources, sv::Actor actor, sv::Control& ctl, u64 time)
{
    usize input = ctl.cmd == 1 ? ctl.wire.size(ctl.kind) : 0;
    if (ctl.kind == sv::Kind::sem && ctl.cmd == 17)
    {
        const SysvGuard guard(sv::objects.lock);
        const auto* s = sv::objects.sets.find(ctl.id);
        if (!s)
        {
            return -22;
        }
        if (!s->permits(actor, 2))
        {
            return -13;
        }
        input = 2 * s->count;
    }
    auto& space = resources.native_space;
    if (input && !uaccess::copy_from_user(space, ctl.data.data(), ctl.arg, input))
    {
        return -14;
    }
    i64 result;
    {
        const SignalHold signals;
        const SysvGuard guard(sv::objects.lock);
        result = ctl.run(sv::objects, actor, time, shared_files);
        if (result >= 0 && (ctl.cmd <= 1 || ctl.cmd == 16 || ctl.cmd == 17))
        {
            sysv_pump(kernel, time);
        }
    }
    if (ctl.output && !uaccess::copy_to_user(space, ctl.arg, ctl.data.data(), ctl.output))
    {
        return -14;
    }
    return result;
}

i64 sysv_output(sched::ProcessResources& resources, lu::SysvWire wire, const sv::Request& r, i64 result)
{
    if (result >= 0 && r.action == sv::Action::receive)
    {
        auto& space = resources.native_space;
        u8 type[8]{};
        wire.store(type, r.payload.type, wire.word);
        if (!uaccess::copy_to_user(space, r.output, type, wire.word)
            || (result && !uaccess::copy_to_user(space, r.output + wire.word, r.payload.data.data(), result)))
        {
            return -14;
        }
    }
    return result;
}

std::optional<i64> sysv_resume(Kernel& kernel, sched::ProcessControlBlock& process, lu::SysvWire wire)
{
    auto* thread = kernel.scheduler().current_thread();
    if (!thread)
    {
        return {};
    }
    sv::Request r;
    i64 result;
    {
        const SysvGuard guard(sv::objects.lock);
        auto* w = sv::objects.waiter(process.pid(), thread->tid);
        if (!w)
        {
            return {};
        }
        const auto wait = kernel.scheduler().wait_snapshot(process, *thread);
        if (wait.ticket != w->ticket || wait.completion != sched::WaitCompletion::ready)
        {
            w->order = 0;
            return -4;
        }
        result = w->done ? w->result : w->request.deadline ? -11 : -4;
        r = w->request;
        w->order = 0;
    }
    return sysv_output(process.resources(), wire, r, result);
}

i64 sysv_transfer(
    Kernel& kernel,
    sched::ProcessResources& resources,
    sv::Actor actor,
    lu::SysvWire wire,
    lu::Operation op,
    const std::array<u64, 6>& a,
    u64 time,
    bool& complete
)
{
    using Op = lu::Operation;
    sv::Request r{};
    r.id = a[0];
    r.pid = actor.pid;
    r.count = a[2];
    if (r.id < 0)
    {
        return -22;
    }
    auto& space = resources.native_space;
    const auto read = [&](uptr addr, void* out, usize size)
    { return uaccess::copy_from_user(space, out, addr, size).ok(); };
    u32 access = 4;
    bool expired = false;
    if (op == Op::msgsnd || op == Op::msgrcv)
    {
        if (wire.signed_word(r.count) < 0)
        {
            return -22;
        }
        if (op == Op::msgsnd)
        {
            if (r.count > sv::Limits::msgmax)
            {
                return -22;
            }
            r.action = sv::Action::send;
            r.flags = a[3];
            access = 2;
            u8 type[8]{};
            if (!read(a[1], type, wire.word))
            {
                return -14;
            }
            r.payload.type = wire.signed_word(wire.load(type, wire.word));
            if (r.payload.type <= 0)
            {
                return -22;
            }
            r.payload.size = r.count;
            if (r.count && !read(a[1] + wire.word, r.payload.data.data(), r.count))
            {
                return -14;
            }
        }
        else
        {
            r.action = sv::Action::receive;
            r.payload.type = wire.signed_word(a[3]);
            r.flags = a[4];
            r.output = a[1];
        }
    }
    else
    {
        if (!r.count)
        {
            return -22;
        }
        if (r.count > sv::Limits::semopm)
        {
            return -7;
        }
        if (op != Op::semop && a[3])
        {
            const usize width = op == Op::semtimedop_time64 ? 8 : wire.word;
            u8 ts[16]{};
            if (!read(a[3], ts, 2 * width))
            {
                return -14;
            }
            const u64 sec = wire.load(ts, width);
            const u64 ns = wire.load(ts + width, width) & (wire.word == 4 ? 0xffffffffULL : ~u64{});
            if (sec >> (8 * width - 1) || ns >= 1000000000)
            {
                return -22;
            }
            const auto now = arch::monotonic_nanoseconds();
            if (!now)
            {
                return -95;
            }
            expired = !sec && !ns;
            const u64 maximum = ~u64{};
            r.deadline = sec > (maximum - ns) / 1000000000 || sec * 1000000000 + ns > maximum - now.value()
                             ? maximum
                             : now.value() + sec * 1000000000 + ns;
        }
        std::array<u8, 6 * sv::Limits::semopm> buf{};
        if (!read(a[1], buf.data(), 6 * r.count))
        {
            return -14;
        }
        for (usize i = 0; i < r.count; ++i)
        {
            auto* p = buf.data() + i * 6;
            r.changes[i] = {
                static_cast<u16>(wire.load(p, 2)),
                static_cast<i16>(wire.load(p + 2, 2)),
                static_cast<u16>(wire.load(p + 4, 2))
            };
            if (r.changes[i].delta)
            {
                access = 2;
            }
        }
    }
    i64 result;
    {
        // Serialize the ticket claim and commit with terminal signal selection.
        const SignalHold signals;
        auto& service = sv::objects;
        const SysvGuard guard(service.lock);
        if (r.action == sv::Action::alter)
        {
            auto* s = service.sets.find(r.id);
            if (!s)
            {
                return -22;
            }
            for (usize i = 0; i < r.count; ++i)
            {
                if (r.changes[i].number >= s->count)
                {
                    return -27;
                }
            }
            if (!s->permits(actor, access))
            {
                return -13;
            }
        }
        else
        {
            auto* q = service.queues.find(r.id);
            if (!q)
            {
                return -22;
            }
            if (!q->permits(actor, access))
            {
                return -13;
            }
        }
        usize index{};
        result = service.attempt(r, index, time, true);
        if (result == sv::blocked)
        {
            if (expired)
            {
                return -11;
            }
            auto& scheduler = kernel.scheduler();
            for (usize i = 0; i < service.waits.size(); ++i)
            {
                auto& w = service.waits[i];
                if (w.order)
                {
                    continue;
                }
                const auto ticket =
                    scheduler.register_current_wait(sched::ThreadWaitReason::device_read, sv::wait_prefix | (i + 1));
                if (!ticket)
                {
                    return -12;
                }
                if (r.deadline
                    && !scheduler.arm_wait_deadline(ticket.value(), r.deadline, sched::DeadlineAction::retry))
                {
                    scheduler.cancel_current_wait(ticket.value());
                    return -12;
                }
                w.ticket = ticket.value();
                w.order = ++service.order;
                w.request = r;
                w.blocked = index;
                w.done = false;
                complete = false;
                return -11;
            }
            return -12;
        }
        if (result >= 0)
        {
            sysv_pump(kernel, time);
        }
    }
    return sysv_output(resources, wire, r, result);
}

i64 sysv_call(
    Kernel& kernel,
    sched::ProcessControlBlock& process,
    lu::SysvWire wire,
    lu::Operation op,
    std::array<u64, 6> a,
    bool& complete
)
{
    using Op = lu::Operation;
    auto& resources = process.resources();
    uptr result{};
    if (op == Op::ipc)
    {
        if (auto error = wire.multiplex(
                op,
                a,
                result,
                [&](uptr p, void* data, usize n)
                { return uaccess::copy_from_user(resources.native_space, data, p, n).ok(); }
            ))
        {
            return error;
        }
    }
    const auto credentials = process.credentials();
    const sv::Actor actor{
        process.pid(),
        credentials.euid,
        credentials.egid,
        &process.groups(),
        is_privileged(credentials),
        credentials.uid
    };
    const auto time = sysv_time();
    if (op == Op::shmat)
    {
        return sysv_attach(resources, actor, a[0], a[1], a[2], wire, result);
    }
    if (op == Op::shmdt)
    {
        return sysv_detach(resources, a[0]);
    }
    if (op == Op::semget || op == Op::msgget || op == Op::shmget)
    {
        const SysvGuard guard(sv::objects.lock);
        if (op == Op::semget)
        {
            return sv::objects.semget(actor, a[0], a[1], a[2], time);
        }
        if (op == Op::msgget)
        {
            return sv::objects.msgget(actor, a[0], a[1], time);
        }
        return sv::objects.shmget(actor, a[0], a[1], a[2], time, shared_files);
    }
    if (op == Op::semctl || op == Op::msgctl || op == Op::shmctl)
    {
        const auto kind = op == Op::semctl ? sv::Kind::sem : op == Op::msgctl ? sv::Kind::msg : sv::Kind::shm;
        const usize i = op == Op::semctl ? 2 : 1;
        sv::Control
            ctl{wire, kind, static_cast<i32>(a[0]), static_cast<u32>(a[1]), static_cast<u32>(a[i]) & ~0x100u, a[i + 1]};
        return sysv_control(kernel, resources, actor, ctl, time);
    }
    return sysv_transfer(kernel, resources, actor, wire, op, a, time, complete);
}
} // namespace runtime_detail
} // namespace ok::user::native
