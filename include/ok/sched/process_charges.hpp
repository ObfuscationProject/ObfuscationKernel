#pragma once
#include "ok/sched/task_table.hpp"

namespace ok::sched
{
// Credentials move under the kernel lock. A final unpin can release a
// charge on another CPU long after the process disappeared from lookups.
class ProcessCharges
{
    struct Account
    {
        u32 uid{};
        u16 references{}, next{};
    };

    smp::SpinLock lock_{};
    std::array<u16, max_processes> heads_{};
    std::array<Account, max_processes> accounts_{};
    u16 free_{}, created_{};
    usize limit_{max_processes};

    u16& locate(u32 uid)
    {
        auto* link = &heads_[uid % heads_.size()];
        while (*link && accounts_[*link - 1].uid != uid)
        {
            link = &accounts_[*link - 1].next;
        }
        return *link;
    }

    void remove(u32 uid)
    {
        auto& link = locate(uid);
        auto& account = accounts_[link - 1];
        if (!--account.references)
        {
            auto index = link;
            link = account.next;
            account.next = free_;
            free_ = index;
        }
    }

    void add(u32 uid)
    {
        auto& link = locate(uid);
        if (!link)
        {
            // At most one account per occupied or reserved process slot.
            if (free_)
            {
                link = free_;
                free_ = accounts_[link - 1].next;
            }
            else
            {
                link = ++created_;
            }
            accounts_[link - 1] = {uid, 0, 0};
        }
        ++accounts_[link - 1].references;
    }

public:
    void set_limit(usize limit)
    {
        const smp::ScopedSpinLock guard(lock_);
        limit_ = limit;
    }

    bool admits(u32 uid)
    {
        const smp::ScopedSpinLock guard(lock_);
        if (!uid || limit_ >= max_processes)
        {
            return true;
        }
        auto index = locate(uid);
        return index && accounts_[index - 1].references < limit_;
    }

    void acquire(u32 uid)
    {
        const smp::ScopedSpinLock guard(lock_);
        add(uid);
    }

    void transfer(u32 from, u32 to)
    {
        const smp::ScopedSpinLock guard(lock_);
        remove(from);
        add(to);
    }

    void release(u32 uid)
    {
        const smp::ScopedSpinLock guard(lock_);
        remove(uid);
    }
};
} // namespace ok::sched
