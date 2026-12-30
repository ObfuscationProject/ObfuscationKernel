#pragma once
#include "ok/abi/linux_sysv.hpp"

namespace ok::ipc::sysv
{
struct Control
{
    abi::linux_user::SysvWire wire;
    Kind kind;
    i32 id;
    u32 number, cmd;
    u64 arg;
    std::array<u8, 128> data{};
    usize output{};

    u32 stat() const
    {
        return kind == Kind::shm ? 13 : kind == Kind::sem ? 18 : 11;
    }

    bool indexed() const
    {
        return cmd == stat() || cmd == stat() + 2;
    }

    i64 info(Service& service)
    {
        using L = Limits;
        const bool usage = cmd != 3;
        const auto put = [&](usize at, u64 value, usize width = 4) { wire.store(data.data() + at, value, width); };
        if (kind == Kind::shm)
        {
            if (usage)
            {
                u32 count{};
                usize resident{};
                for (auto& s : service.segments.slots)
                {
                    count += s.id != 0;
                    resident += s.resident;
                }
                put(0, count);
                put(wire.word, service.pages, wire.word);
                put(2 * wire.word, resident, wire.word);
                output = 6 * wire.word;
            }
            else
            {
                const usize fields[]{service.limits.shmmax, 1, L::shmmni, L::attachments, service.limits.shmall};
                for (usize i = 0; i < 5; ++i)
                {
                    put(i * wire.word, fields[i], wire.word);
                }
                output = 9 * wire.word;
            }
            return service.segments.highest();
        }
        if (kind == Kind::sem)
        {
            u32 sets{}, total{};
            for (auto& s : service.sets.slots)
            {
                if (s.id)
                {
                    ++sets;
                    total += s.count;
                }
            }
            const usize fields[]{
                L::undo,
                L::semmni,
                L::semmns,
                L::undo,
                L::semmsl,
                L::semopm,
                L::undo,
                usage ? sets : sizeof(Adjustment),
                static_cast<usize>(L::semvmx),
                usage ? total : static_cast<u32>(L::semvmx)
            };
            for (usize i = 0; i < 10; ++i)
            {
                put(4 * i, fields[i]);
            }
            output = 40;
            return service.sets.highest();
        }
        usize queues{}, bytes{}, messages{};
        for (auto& q : service.queues.slots)
        {
            if (q.id)
            {
                ++queues;
                bytes += q.bytes;
                messages += q.count;
            }
        }
        const usize fields[]{
            usage ? queues : L::messages * L::msgmax / 1024,
            usage ? messages : L::messages,
            L::msgmax,
            L::msgmnb,
            L::msgmni,
            L::msgmax,
            usage ? bytes : L::messages
        };
        for (usize i = 0; i < 7; ++i)
        {
            put(4 * i, fields[i]);
        }
        put(28, L::messages, 2);
        output = 32;
        return service.queues.highest();
    }

    template <class T, usize N>
    T* lookup(Table<T, N>& table)
    {
        if (!indexed())
        {
            return table.find(id);
        }
        return static_cast<u32>(id) < N && table.slots[id].id ? &table.slots[id] : nullptr;
    }

    i64 semctl(Service& service, Set& s, Actor a, u64 time)
    {
        if (cmd < 11 || cmd > 17)
        {
            return -22;
        }
        if (!s.permits(a, cmd >= 16 ? 2 : 4))
        {
            return -13;
        }
        if (cmd != 13 && cmd != 17 && number >= s.count)
        {
            return -22;
        }
        if (cmd == 11)
        {
            return s.pids[number];
        }
        if (cmd == 12)
        {
            return s.values[number];
        }
        if (cmd == 14 || cmd == 15)
        {
            usize count{};
            for (auto& w : service.waits)
            {
                if (!w.order || w.done || w.request.action != Action::alter || w.request.id != id)
                {
                    continue;
                }
                const auto& c = w.request.changes[w.blocked];
                count += c.number == number && (c.delta == 0) == (cmd == 15);
            }
            return count;
        }
        if (cmd == 13)
        {
            output = 2 * s.count;
            for (usize i = 0; i < s.count; ++i)
            {
                wire.store(data.data() + 2 * i, s.values[i], 2);
            }
            return 0;
        }
        if (cmd == 16)
        {
            const auto value = static_cast<u32>(wire.big && wire.word == 8 ? arg >> 32 : arg);
            if (value > Limits::semvmx)
            {
                return -34;
            }
            s.values[number] = value;
            s.pids[number] = a.pid;
            service.clear_undo(id, number);
        }
        else
        {
            for (usize i = 0; i < s.count; ++i)
            {
                if (wire.load(data.data() + 2 * i, 2) > Limits::semvmx)
                {
                    return -34;
                }
            }
            for (usize i = 0; i < s.count; ++i)
            {
                s.values[i] = wire.load(data.data() + 2 * i, 2);
                s.pids[i] = a.pid;
            }
            service.clear_undo(id);
        }
        s.change = time;
        return 0;
    }

    template <class Files>
    i64 run(Service& service, Actor a, u64 time, Files& files)
    {
        if (id < 0)
        {
            return -22;
        }
        if (cmd == 3 || cmd == stat() + 1)
        {
            return info(service);
        }
        auto* shm = kind == Kind::shm ? lookup(service.segments) : nullptr;
        auto* sem = kind == Kind::sem ? lookup(service.sets) : nullptr;
        auto* msg = kind == Kind::msg ? lookup(service.queues) : nullptr;
        Permission* p = shm;
        if (sem)
        {
            p = sem;
        }
        if (msg)
        {
            p = msg;
        }
        if (!p)
        {
            return -22;
        }
        if (cmd == 2 || indexed())
        {
            if (cmd != stat() + 2 && !p->permits(a, 4))
            {
                return -13;
            }
            if (shm)
            {
                wire.encode(data.data(), *shm);
            }
            if (sem)
            {
                wire.encode(data.data(), *sem);
            }
            if (msg)
            {
                wire.encode(data.data(), *msg);
            }
            output = wire.size(kind);
            return indexed() ? p->id : 0;
        }
        if (sem && cmd > 3)
        {
            return semctl(service, *sem, a, time);
        }
        if (shm && (cmd == 11 || cmd == 12))
        {
            return -95;
        }
        if (cmd > 1)
        {
            return -22;
        }
        if (!p->owns(a))
        {
            return -1;
        }
        if (cmd == 1)
        {
            const auto uid = static_cast<u32>(wire.load(data.data() + 4, 4)),
                       gid = static_cast<u32>(wire.load(data.data() + 8, 4));
            if (uid == ~u32{} || gid == ~u32{})
            {
                return -22;
            }
            if (msg)
            {
                const auto limit = wire.load(data.data() + wire.qbytes(), wire.word);
                if (limit > Limits::msgmnb)
                {
                    return a.privileged ? -22 : -1;
                }
                msg->limit = limit;
            }
            p->uid = uid;
            p->gid = gid;
            p->mode = (p->mode & ~0777u) | (wire.load(data.data() + 20, 4) & 0777);
            p->change = time;
            return 0;
        }
        if (shm)
        {
            shm->key = 0;
            shm->mode |= 01000;
            service.reap(*shm, files);
        }
        if (sem)
        {
            service.clear_undo(id);
            *sem = {};
        }
        if (msg)
        {
            for (auto& m : service.messages)
            {
                if (m.queue == id)
                {
                    m.queue = 0;
                }
            }
            *msg = {};
        }
        return 0;
    }
};
} // namespace ok::ipc::sysv
