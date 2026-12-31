#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/memory/kernel_entry_stack_pool.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::native::rseq
{
namespace lu = abi::linux_user;
namespace hw = arch::execution;

template <lu::Profile P>
inline constexpr u32 number = P == lu::Profile::x86_64   ? 334
                              : P == lu::Profile::i386   ? 386
                              : P == lu::Profile::arm32  ? 398
                              : P == lu::Profile::ppc    ? 387
                              : P == lu::Profile::mips   ? 4367
                              : P == lu::Profile::mips64 ? 5327
                                                         : 293;

// The critical section uses native-endian 64-bit addresses even on ILP32.
struct CriticalSection
{
    u32 version, flags;
    u64 start, post_commit_offset, abort;
};

static_assert(sizeof(CriticalSection) == 32 && offsetof(CriticalSection, start) == 8);

struct Registration
{
    uptr address{};
    u32 length{}, signature{}, cpu{};

    bool publish(const hw::AddressSpace& space, u32 current, bool removing) const
    {
        const u32 ids[]{removing ? 0u : current, removing ? ~0u : current};
        // One NUMA node. A CPU number is unique among concurrent threads of an mm.
        const u32 locality[]{0, removing ? 0u : current};
        return uaccess::copy_to_user(space, address + 20, locality, sizeof(locality))
               && uaccess::copy_to_user(space, address, ids, sizeof(ids));
    }

    i64 update(const hw::AddressSpace& space, uptr pointer, u32 size, u32 flags, u32 sig, u32 current)
    {
        if (flags > 1)
        {
            return -22;
        }
        if (address)
        {
            if (pointer != address || size != length)
            {
                return -22;
            }
            if (sig != signature)
            {
                return -1;
            }
            if (!flags)
            {
                return -16;
            }
            if (!publish(space, current, true))
            {
                return -14;
            }
            *this = {};
            return 0;
        }
        if (flags || size < 32 || pointer % 32)
        {
            return -22;
        }
        if (pointer < hw::user_begin || pointer >= hw::user_end || size > hw::user_end - pointer
            || !uaccess::user_range(space, pointer, 32, true))
        {
            return -14;
        }
        const Registration requested{pointer, size, sig, current};
        if (!requested.publish(space, current, false))
        {
            return -14;
        }
        *this = requested;
        return 0;
    }

    // A descheduled thread may have lost its CPU even if it resumes on the same one.
    bool resume(const hw::AddressSpace& space, uptr& pc, u32 current)
    {
        u64 descriptor{};
        if (!uaccess::copy_from_user(space, &descriptor, address + 8, sizeof(descriptor)))
        {
            return false;
        }
        if (descriptor)
        {
            CriticalSection cs{};
            u32 marker{};
            if (descriptor > hw::user_end - sizeof(cs)
                || !uaccess::copy_from_user(space, &cs, static_cast<uptr>(descriptor), sizeof(cs)) || cs.version
                || cs.start >= hw::user_end || cs.post_commit_offset > hw::user_end - cs.start
                || cs.abort < hw::user_begin + sizeof(marker) || cs.abort >= hw::user_end
                || cs.abort - cs.start < cs.post_commit_offset
                || !uaccess::copy_from_user(
                    space,
                    &marker,
                    static_cast<uptr>(cs.abort) - sizeof(marker),
                    sizeof(marker)
                )
                || marker != signature)
            {
                return false;
            }
            descriptor = 0;
            if (!uaccess::copy_to_user(space, address + 8, &descriptor, sizeof(descriptor)))
            {
                return false;
            }
            if (pc - cs.start < cs.post_commit_offset)
            {
                pc = static_cast<uptr>(cs.abort);
            }
        }
        if (cpu != current)
        {
            if (!publish(space, current, false))
            {
                return false;
            }
            cpu = current;
        }
        return true;
    }
};

inline memory::LeaseTable<Registration> registrations{};
} // namespace ok::user::native::rseq
