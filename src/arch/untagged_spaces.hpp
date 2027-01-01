#pragma once

#include "ok/arch/execution_spaces.hpp"
#include "ok/smp/bringup.hpp"
#include "tlb_tags.hpp"

namespace ok::arch::execution
{
// Publish the initialized frame before its hardware descriptor. These
// accesses pair with a sibling CPU walking the tables for a kernel copy.
inline void store_descriptor(u32& entry, u32 next)
{
#if defined(OK_ARCH_SMP_START)
    std::atomic_ref<u32>{entry}.store(next, std::memory_order_release);
#else
    entry = next;
#endif
}

inline u32 load_descriptor(u32& entry)
{
#if defined(OK_ARCH_SMP_START)
    return std::atomic_ref<u32>{entry}.load(std::memory_order_acquire);
#else
    return entry;
#endif
}

// A return to the kernel drops all user translations. Once the windows
// close, no CPU can reuse an entry from before the change.
inline void drain_translation([[maybe_unused]] uptr root)
{
#if defined(OK_ARCH_SMP_START)
    smp::quiesce_root(root);
#endif
}

#if defined(OK_ARCH_SMP_START)
TlbTagReport tlb_tag_report(u32) noexcept
{
    return {.supported = true};
}

// Only slot ownership is serialized here. Do not hold the registry lock
// across a page-table build, a translation walk or a wait for other CPUs.
template <typename Space>
class UntaggedSpaces : public SpaceTable<Space, fixed_space_slots>
{
    using Base = SpaceTable<Space, fixed_space_slots>;
    using Lock = smp::RankedSpinLock<smp::LockRank::arch_spaces>;
    Lock lock_{};

public:
    auto acquire()
    {
        const Lock::Guard guard(lock_);
        return Base::acquire();
    }

    auto release(Space& space)
    {
        const Lock::Guard guard(lock_);
        return Base::release(space);
    }

    void publish(typename Base::Entry& entry, uptr root)
    {
        const Lock::Guard guard(lock_);
        Base::publish(entry, root);
    }

    Status retire(Space& space)
    {
        const Lock::Guard guard(lock_);
        return Base::retire(space);
    }

    auto release_idle()
    {
        const Lock::Guard guard(lock_);
        return Base::release_idle();
    }
};
#else
template <typename Space>
class UntaggedSpaces : public SpaceTable<Space>
{
public:
    // No sibling can observe a partially built space in a UP kernel.
    void publish(typename SpaceTable<Space>::Entry& entry, uptr root)
    {
        entry.root = root;
    }
};
#endif
} // namespace ok::arch::execution
