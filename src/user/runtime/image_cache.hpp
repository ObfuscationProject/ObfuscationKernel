#pragma once

#include "ok/user/native_page_pool.hpp"

#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
#include "../../smp/rcu_pool.hpp"
#endif

namespace ok::user::native
{
// Only the archive bytes are permanent. A copied handle is never authority
// to read a page until retain_copy has checked its generation.
class ImageCache final : private NonCopyable
{
    using Mapping = arch::execution::PageMapping;
    using Lock = smp::FineLock<smp::LockRank::page_cache>;

    struct Entry
    {
        const std::byte* bytes{};
        u16 start{}, size{};
        memory::PhysicalFrame frame{};

        bool matches(const Mapping& page) const
        {
            return bytes == page.image && start == page.image_start && size == page.image_size;
        }
    };

    static constexpr usize slots = 512;

    static usize index(const Mapping& page)
    {
        return reinterpret_cast<uptr>(page.image) / arch::execution::page_size % slots;
    }

#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
    struct Snapshot final : smp::RcuHead
    {
        Entry entry{};
    };

    struct alignas(64) Recent
    {
        std::array<Entry, 8> pages{};
    };

    std::array<Recent, smp::max_cpus> recent_{};
    std::array<std::atomic<Snapshot*>, slots> published_{};
    using Pool = smp::RcuPool<Snapshot, slots + 64, 64 * 1024>;
    static Pool pool_;
#else
    std::array<Entry, slots> pages_{};
#endif
    Lock lock_{};

public:
    void remember(const Mapping& page, memory::PhysicalFrame frame)
    {
        const Entry entry{page.image, page.image_start, page.image_size, frame};
        const auto slot = index(page);
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
        auto& local = recent_[smp::current_cpu()].pages;
        local[slot % local.size()] = entry;
        auto reservation = pool_.reserve();
        if (!reservation.get())
        {
            return;
        }
        reservation.get()->entry = entry;
        Snapshot* old;
        {
            const Lock::Guard guard(lock_);
            auto& root = published_[slot];
            old = root.load(std::memory_order_relaxed);
            smp::rcu_publish(root, nullptr);
            reservation.publish(root);
        }
        if (old)
        {
            smp::call_rcu(*old, [](smp::RcuHead* head) { pool_.reclaim(head); });
        }
#else
        const Lock::Guard guard(lock_);
        pages_[slot] = entry;
#endif
    }

    // Copy weak handles together, then validate the prefix under the pool lock.
    template <class Visit>
    bool window(Visit visit)
    {
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
        const smp::RcuReadGuard reader;
#else
        const Lock::Guard guard(lock_);
#endif
        return visit(
            [&](const Mapping& page, memory::PhysicalFrame& frame)
            {
                const auto slot = index(page);
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
                const auto* snapshot = reader.load(published_[slot]);
                if (!snapshot)
                {
                    return false;
                }
                const auto& entry = snapshot->entry;
#else
                const auto& entry = pages_[slot];
#endif
                if (!entry.matches(page))
                {
                    return false;
                }
                frame = entry.frame;
                return true;
            }
        );
    }

    std::optional<memory::PhysicalFrame> retain(const Mapping& page, NativePagePool& pages)
    {
        const auto slot = index(page);
        Entry copy;
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
        auto& local = recent_[smp::current_cpu()].pages;
        auto& cached = local[slot % local.size()];
        if (cached.matches(page) && pages.retain_copy(cached.frame))
        {
            return cached.frame;
        }
        {
            const smp::RcuReadGuard reader;
            const auto* snapshot = reader.load(published_[slot]);
            if (!snapshot)
            {
                return {};
            }
            copy = snapshot->entry;
        }
#else
        {
            const Lock::Guard guard(lock_);
            copy = pages_[slot];
        }
#endif
        if (!copy.matches(page) || !pages.retain_copy(copy.frame))
        {
            return {};
        }
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
        cached = copy;
#endif
        return copy.frame;
    }
};
#if defined(OK_ARCH_SMP_START) || defined(OK_HOSTED_IMAGE_CACHE)
inline constinit ImageCache::Pool ImageCache::pool_{};
#endif
} // namespace ok::user::native
