#pragma once
#include "ok/core/lowest_bit.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/sched/process_charges.hpp"
#include "ok/sched/resources.hpp"

namespace ok::sched
{
inline constexpr usize descriptions_per_uid = max_open_descriptions / 2;

class DescriptionPositionLock final
{
public:
    void lock()
    {
        // Socket table reads need the service before the position lock.
        const bool acquired = control && control->network && net::service_gate.enter_scope();
        lock_.lock();
        entered_ = acquired;
    }

    void unlock()
    {
        const bool acquired = entered_;
        lock_.unlock();
        if (acquired)
        {
            net::service_gate.leave();
        }
    }

    bool owned_by_current_cpu() const
    {
        return lock_.owned_by_current_cpu();
    }

    const fs::ControlNode* control{};

private:
    smp::RankedSpinLock<smp::LockRank::ofd_position> lock_{};
    bool entered_{};
};

// Mutations under ofd_table. A descriptor or pin keeps its page and lock stable.
class DescriptionStore final : private NonCopyable
{
    static constexpr u16 none = invalid_description;
    static constexpr usize width = 4;
    static constexpr u32 all_free = (1u << width) - 1;
    static constexpr usize ordinary = max_open_descriptions - system_open_descriptions;
    static_assert(ordinary % width == 0 && system_open_descriptions % width == 0 && max_open_descriptions < none);

    struct Page
    {
        std::array<OpenFileDescription, width> records{};
        std::array<fs::notify::Alias, width> aliases{};
        std::array<DescriptionPositionLock, width> positions{};
        std::array<u32, width> owners{};
        std::array<u16, width> provider_next{};
        std::array<EpollRegistration*, width> watches{};
        std::array<EpollSource, width> sources{};
        std::array<u16, width> pending{};
        u32 marked{};
        FilePages* pool{};
        u16 previous{none}, next{none};
        u32 free{all_free};
    };

    struct List
    {
        u16 partial{none}, empty{none};
        usize available{};
    };

    UidCharges<max_open_descriptions> charges_{};
    std::array<Page, 2> boot_{};
    std::array<Page*, max_open_descriptions / width> pages_{};
    std::array<u16, max_open_descriptions / width> next_{};
    // The system callers' entries are always backed: ordinary callers may hold
    // every frame an open description page could come from.
    std::array<Page, system_open_descriptions / width> kept_{};
    List normal_{0, static_cast<u16>(boot_.size()), ordinary - 3},
        reserve_{ordinary / width, none, system_open_descriptions};
    std::array<u16, 64> providers_{};

    static usize bucket(const OpenFileDescription& open)
    {
        return (open.native_tcp_handle ? open.native_tcp_handle.slot : open.native_shared_file.slot) % 64;
    }

    u16& provider_next(u16 id)
    {
        return pages_[id / width]->provider_next[id % width];
    }

    void unlink(List& list, Page& page)
    {
        if (page.previous == none)
        {
            list.partial = page.next;
        }
        else
        {
            pages_[page.previous]->next = page.next;
        }
        if (page.next != none)
        {
            pages_[page.next]->previous = page.previous;
        }
        page.previous = page.next = none;
    }

public:
    struct RouteMonitor
    {
        // Images are serialized by the network service. Final close can
        // release a subscription independently under the description lock.
        std::atomic<u32> listeners{};

        // Returns the count before. i386 has no XADD, and one CPU that keeps
        // interrupts masked here.
        u32 count_listener(bool added)
        {
            const u32 step = added ? 1 : ~u32{0};
            if constexpr (!smp::concurrent_locks && !__STDC_HOSTED__)
            {
                const u32 before = listeners.load(std::memory_order_relaxed);
                listeners.store(before + step, std::memory_order_relaxed);
                return before;
            }
            else
            {
                return listeners.fetch_add(step, std::memory_order_acq_rel);
            }
        }

        struct Image
        {
            RouteDump::Buffer bytes{};
            usize size{};
        };

        Image images[2]{};
        u8 current{};
        u64 epoch{};
    } routes{};

    DescriptionStore()
    {
        providers_.fill(none);
        pages_[0] = &boot_[0];
        pages_[1] = &boot_[1];
        boot_[0].free = all_free & ~7u;
        boot_[0].next = 1;
        boot_[1].previous = 0;
        for (u16 i = 1; i < pages_.size(); ++i)
        {
            next_[i] = (i + 1u == ordinary / width || i + 1u == pages_.size()) ? none : i + 1;
        }
        for (u16 i = 0; i < kept_.size(); ++i)
        {
            const u16 index = ordinary / width + i;
            pages_[index] = &kept_[i];
            kept_[i].previous = i ? index - 1 : none;
            kept_[i].next = next_[index];
        }
    }

    ~DescriptionStore()
    {
        visit(
            [](auto& open)
            {
                release_file_page(open.path_pool, open.long_path);
                auto route = open.route;
                route.clear();
            }
        );
        for (usize i = boot_.size(); i < ordinary / width; ++i)
        {
            if (auto* page = pages_[i])
            {
                release_file_page(page->pool, page);
            }
        }
    }

    OpenFileDescription* get(u16 id) const
    {
#if defined(OK_HOSTED_LOCK_MODEL)
        ++lookup_counts.descriptions;
#endif
        auto* page = id < max_open_descriptions ? pages_[id / width] : nullptr;
        if (!page)
        {
            return nullptr;
        }
        auto& open = page->records[id % width];
        return open.used ? &open : nullptr;
    }

    DescriptionPositionLock* position(const OpenFileDescription* open)
    {
        if (!open || get(open->slot_id) != open)
        {
            return nullptr;
        }
        return &pages_[open->slot_id / width]->positions[open->slot_id % width];
    }

    template <class Visit>
    void visit(Visit&& visit) const
    {
        for (auto* page : pages_)
        {
            if (page)
            {
                for (const auto& open : page->records)
                {
                    if (open.used)
                    {
                        visit(open);
                    }
                }
            }
        }
    }

    // Intrusive worklist: cycle collection must progress even with no free frames.
    void trace(auto&& edges, auto&& unreachable)
    {
        u16 head = none;
        auto mark = [&](u16 id)
        {
            if (!get(id))
            {
                return;
            }
            auto& page = *pages_[id / width];
            const auto bit = 1u << (id % width);
            if (!(page.marked & bit))
            {
                page.marked |= bit;
                page.pending[id % width] = head;
                head = id;
            }
        };
        for (auto* page : pages_)
        {
            if (page)
            {
                page->marked = 0;
            }
        }
        visit(
            [&](const auto& open)
            {
                if (open.references > open.unix_queue_references)
                {
                    mark(open.slot_id);
                }
            }
        );
        while (head != none)
        {
            const auto id = head;
            head = pages_[id / width]->pending[id % width];
            edges(id, mark);
        }
        visit(
            [&](const auto& open)
            {
                const auto id = open.slot_id;
                if (!(pages_[id / width]->marked & (1u << (id % width))))
                {
                    unreachable(id);
                }
            }
        );
    }

    usize available(bool system) const
    {
        return normal_.available + (system ? reserve_.available : 0);
    }

    usize used() const
    {
        return max_open_descriptions - available(true);
    }

    void publish(u16 id, const OpenFileDescription& initial)
    {
        auto& open = pages_[id / width]->records[id % width];
        open = initial;
        open.used = true;
        open.slot_id = id;
        pages_[id / width]->positions[id % width].control = &open.control;
        if (open.native_tcp_handle || open.native_shared_file)
        {
            auto& head = providers_[bucket(open)];
            provider_next(id) = head;
            head = id;
        }
    }

    Result<u16> claim(FilePages* pool, bool system, const OpenFileDescription& open, u32 uid = 0, bool pinned = false)
    {
        if (uid && charges_.count(uid) >= descriptions_per_uid)
        {
            return Status::process_file_limit("per-user open file limit");
        }
        if (open.native_tcp_handle || open.native_shared_file)
        {
            for (u16 id = providers_[bucket(open)]; id != none; id = provider_next(id))
            {
                const auto& other = *get(id);
                if ((open.native_tcp_handle && open.native_tcp_handle == other.native_tcp_handle)
                    || (open.native_shared_file && open.native_shared_file == other.native_shared_file))
                {
                    return Status::already_exists("provider already owns an open description");
                }
            }
        }
        if (!available(system))
        {
            return Status::system_file_limit("open file description table full");
        }
        if (normal_.available && normal_.partial == none)
        {
            if (auto* page = acquire_file_page<Page>(pool))
            {
                page->pool = pool;
                normal_.partial = normal_.empty;
                normal_.empty = next_[normal_.empty];
                pages_[normal_.partial] = page;
            }
            else if (!system || !reserve_.available)
            {
                return Status::no_memory("open description page unavailable");
            }
        }
        auto& list = normal_.partial != none ? normal_ : reserve_;
        const auto index = list.partial;
        auto& page = *pages_[index];
        const u16 id = index * width + lowest_bit(page.free);
        page.free &= page.free - 1;
        if (!page.free)
        {
            unlink(list, page);
        }
        --list.available;
        // Keep the charge across publication of a prepared description.
        page.owners[id % width] = uid;
        if (uid)
        {
            charges_.acquire(uid);
        }
        publish(id, open);
        page.records[id % width].references = pinned;
        return id;
    }

    u16 stream_description(net::TcpStreamHandle stream)
    {
        for (u16 id = providers_[stream.slot % providers_.size()]; id != none; id = provider_next(id))
        {
            if (get(id)->native_tcp_handle == stream)
            {
                return id;
            }
        }
        return none;
    }

    auto& alias(u16 id)
    {
        return pages_[id / width]->aliases[id % width];
    }

    auto& watches(u16 id)
    {
        return pages_[id / width]->watches[id % width];
    }

    EpollSource& source(u16 id)
    {
        return pages_[id / width]->sources[id % width];
    }

    void retire(u16 id)
    {
        auto& open = pages_[id / width]->records[id % width];
        if (open.native_tcp_handle || open.native_shared_file)
        {
            auto* link = &providers_[bucket(open)];
            while (*link != none && *link != id)
            {
                link = &provider_next(*link);
            }
            if (*link == id)
            {
                *link = provider_next(id);
            }
        }
        if (const auto uid = pages_[id / width]->owners[id % width])
        {
            charges_.release(uid);
        }
        release_file_page(open.path_pool, open.long_path);
        open.long_path = nullptr;
        if (open.route.groups)
        {
            routes.count_listener(false);
        }
        open.route.clear();
        // Publication overwrites every field before the next lookup.
        open.used = false;
        auto& list = id < ordinary ? normal_ : reserve_;
        ++list.available;
        const u16 index = id / width;
        auto& page = *pages_[index];
        if (!page.free)
        {
            page.next = list.partial;
            if (page.next != none)
            {
                pages_[page.next]->previous = index;
            }
            list.partial = index;
        }
        page.free |= 1u << (id % width);
        if (page.free == all_free && index >= boot_.size() && id < ordinary)
        {
            unlink(list, page);
            pages_[index] = nullptr;
            next_[index] = list.empty;
            list.empty = index;
            release_file_page(page.pool, &page);
        }
    }
};
} // namespace ok::sched
