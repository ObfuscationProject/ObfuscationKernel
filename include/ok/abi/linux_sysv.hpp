#pragma once
#include "ok/abi/linux_user.hpp"
#include "ok/ipc/sysv.hpp"

namespace ok::abi::linux_user
{
struct SysvWire
{
    using Kind = ipc::sysv::Kind;
    usize word{}, perm{};
    bool big{}, o32{}, ppc{}, x64{};

    template <Profile P>
    static constexpr SysvWire target()
    {
        constexpr usize w = Codec<P>::profile.word_bytes;
        return {
            w,
            w == 8 || P == Profile::ppc ? 48u : 36u,
            Codec<P>::profile.big_endian,
            P == Profile::mips,
            P == Profile::ppc,
            P == Profile::x86_64
        };
    }

    constexpr usize size(Kind kind) const
    {
        if (kind == Kind::shm)
        {
            return ppc ? 96 : o32 ? 72 : word == 8 ? 112 : 84;
        }
        if (kind == Kind::sem)
        {
            return ppc ? 80 : o32 ? 56 : x64 ? 104 : word == 8 ? 88 : 64;
        }
        return ppc ? 104 : word == 8 ? 120 : 88;
    }

    constexpr usize qbytes() const
    {
        return perm + 24 + 2 * word;
    }

    u64 load(const u8* p, usize n) const
    {
        u64 value{};
        for (usize i = 0; i < n; ++i)
        {
            value |= u64{p[i]} << (8 * (big ? n - 1 - i : i));
        }
        return value;
    }

    void store(u8* p, u64 value, usize n) const
    {
        for (usize i = 0; i < n; ++i)
        {
            p[big ? n - 1 - i : i] = static_cast<u8>(value >> (8 * i));
        }
    }

    i64 signed_word(u64 value) const
    {
        return word == 4 ? static_cast<i32>(value) : static_cast<i64>(value);
    }

    void permission(u8* out, const ipc::sysv::Permission& p) const
    {
        store(out, p.key, 4);
        store(out + 4, p.uid, 4);
        store(out + 8, p.gid, 4);
        store(out + 12, p.cuid, 4);
        store(out + 16, p.cgid, 4);
        store(out + 20, p.mode, 4);
        store(out + 24, p.id >> 15, ppc ? 4 : 2);
    }

    void encode(u8* out, const ipc::sysv::Segment& s) const
    {
        permission(out, s);
        auto* p = out + perm;
        store(p + (ppc ? 28 : 0), s.bytes, word);
        const u64 times[]{s.attach_time, s.detach_time, s.change};
        for (usize i = 0; i < 3; ++i)
        {
            if (o32)
            {
                store(p + 4 + i * 4, times[i], 4);
                store(p + 28 + i * 2, times[i] >> 32, 2);
            }
            else
            {
                store(p + (ppc ? 0 : word) + 8 * i, times[i], 8);
            }
        }
        auto* tail = p + (ppc ? 32 : o32 ? 16 : word + 24);
        store(tail, s.creator, 4);
        store(tail + 4, s.last, 4);
        store(tail + 8, s.attached, word);
    }

    void encode(u8* out, const ipc::sysv::Set& s) const
    {
        permission(out, s);
        auto* p = out + perm;
        if (o32)
        {
            store(p, s.operation, 4);
            store(p + 4, s.change, 4);
            store(p + 12, s.operation >> 32, 4);
            store(p + 16, s.change >> 32, 4);
        }
        else
        {
            store(p, s.operation, 8);
            store(p + (x64 ? 16 : 8), s.change, 8);
        }
        store(p + (o32 ? 8 : x64 ? 32 : 16), s.count, word);
    }

    void encode(u8* out, const ipc::sysv::Queue& q) const
    {
        permission(out, q);
        auto* p = out + perm;
        store(p, q.sent, 8);
        store(p + 8, q.received, 8);
        store(p + 16, q.change, 8);
        store(p + 24, q.bytes, word);
        store(p + 24 + word, q.count, word);
        store(p + 24 + 2 * word, q.limit, word);
        store(p + 24 + 3 * word, q.sender, 4);
        store(p + 28 + 3 * word, q.receiver, 4);
    }

    static constexpr usize arguments(Operation op)
    {
        switch (op)
        {
            case Operation::ipc:
                return 6;
            case Operation::msgrcv:
                return 5;
            case Operation::semctl:
            case Operation::msgsnd:
            case Operation::semtimedop:
            case Operation::semtimedop_time64:
                return 4;
            case Operation::msgget:
                return 2;
            case Operation::shmdt:
                return 1;
            default:
                return 3;
        }
    }

    // Normalize the old ipc(2) argument permutation before interpreting words.
    template <class Read>
    int multiplex(Operation& op, std::array<u64, 6>& args, uptr& result, Read read) const
    {
        const auto [selector, first, second, third, ptr, fifth] = args;
        const auto version = selector >> 16;
        std::array<u8, 16> pair{};
        switch (selector & 0xffff)
        {
            case 1:
                op = Operation::semop;
                args = {first, ptr, second};
                break;
            case 2:
                op = Operation::semget;
                args = {first, second, third};
                break;
            case 3:
                if (!ptr)
                {
                    return -22;
                }
                if (!read(ptr, pair.data(), word))
                {
                    return -14;
                }
                op = Operation::semctl;
                args = {first, second, third, load(pair.data(), word)};
                break;
            case 4:
                op = Operation::semtimedop;
                args = {first, ptr, second, fifth};
                break;
            case 11:
                op = Operation::msgsnd;
                args = {first, ptr, second, third};
                break;
            case 12:
                op = Operation::msgrcv;
                if (!version)
                {
                    if (!ptr)
                    {
                        return -22;
                    }
                    if (!read(ptr, pair.data(), 2 * word))
                    {
                        return -14;
                    }
                    args = {first, load(pair.data(), word), second, load(pair.data() + word, word), third};
                }
                else
                {
                    args = {first, ptr, second, fifth, third};
                }
                break;
            case 13:
                op = Operation::msgget;
                args = {first, second};
                break;
            case 14:
                op = Operation::msgctl;
                args = {first, second, ptr};
                break;
            case 21:
                if (version == 1)
                {
                    return -22;
                }
                if (!third)
                {
                    return -14;
                }
                result = third;
                op = Operation::shmat;
                args = {first, ptr, second};
                break;
            case 22:
                op = Operation::shmdt;
                args = {ptr};
                break;
            case 23:
                op = Operation::shmget;
                args = {first, second, third};
                break;
            case 24:
                op = Operation::shmctl;
                args = {first, second, ptr};
                break;
            default:
                return -38;
        }
        return 0;
    }
};
} // namespace ok::abi::linux_user
