#pragma once

#include "ok/arch/bytes.hpp"
#include "ok/arch/kernel_entry_stack.hpp"
#include "ok/core/types.hpp"
#include "ok/memory/owner_rows.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/smp.hpp"
#include "ok/user/native_signal_config.hpp"

#include <array>
#include <span>
#include <utility>

namespace ok::arch::execution
{
struct Ppc32PrivateViewAccess;
} // namespace ok::arch::execution

namespace ok::memory
{

class KernelEntryStackPool;

struct KernelEntryStackOwner
{
    u64 pid{}, tid{};
    [[nodiscard]] constexpr bool operator==(const KernelEntryStackOwner&) const = default;
};

struct KernelEntryStackHandle
{
    const KernelEntryStackPool* pool{};
    u32 slot{};
    u64 generation{};
    [[nodiscard]] constexpr bool operator==(const KernelEntryStackHandle&) const = default;
};

struct KernelEntryStackAccounting
{
    usize leased_slots{}, active_slots{}, quarantined_slots{}, peak_slots{};
    usize backing_bytes{}, leased_usable_bytes{};
    u64 reservations{}, releases{}, activations{};
};

// Canonical ownership; each CPU has at most one active lease. Backing is
// supplied by trusted platform code and must remain supervisor-accessible for
// the pool's lifetime. Canary pages are mapped diagnostic storage, not faulting
// guard pages.
//
// Locking: the records, the per-CPU active slots and the counters change only
// under one lock (rank entry_stack). A slot is reserved under it and its
// canaries written after it, before the handle exists; a released slot keeps
// its record (no owner) while its backing is cleared outside the lock, and is
// freed under it afterwards. An active view is read lock-free by the CPU it is
// active on: nobody else may change that record until it is deactivated.
class KernelEntryStackPool final : private NonCopyable
{
public:
    static constexpr usize capacity = 8192;
    static constexpr usize fixture_slots = 256;
    using Rows = OwnerRows<capacity>;
    using Prepare = void (*)(uptr);

    // The run provider is selected once by the platform. Allocation and
    // release never run on the trap or scheduling paths.
    template <class Provider>
    Status activate_runs(Provider& provider, Prepare prepare = nullptr, Prepare stable = nullptr)
    {
        if (initialized_)
        {
            return Status::already_exists("entry stack pool is already initialized");
        }
        provider_ = &provider;
        acquire_ = [](void* p, usize pages)
        { return static_cast<Provider*>(p)->allocate_object_run(pages, 4096, false); };
        release_ = [](void* p, uptr address, usize pages)
        { return static_cast<Provider*>(p)->release_object_run(address, pages); };
        prepare_ = prepare;
        stable_ = stable;
        initialized_ = true;
        return {};
    }

    Rows& fields()
    {
        return rows_;
    }

    Rows& indexes()
    {
        return indexes_;
    }

    static constexpr usize page_size = 4096;
#ifdef OK_HOSTED_LOCK_MODEL
    static inline thread_local usize full_checks{}, guard_words{}, guard_blocks{};
#endif
    static constexpr usize usable_bytes = 65536;
    static constexpr usize canary_bytes = page_size;
    static constexpr usize slot_stride = usable_bytes + 2 * canary_bytes;
    static constexpr usize arena_bytes = fixture_slots * slot_stride;

    Status activate(std::span<std::byte> backing)
    {
        if (initialized_)
        {
            return Status::already_exists("entry stack pool is already initialized");
        }
        const uptr begin = reinterpret_cast<uptr>(backing.data());
        const uptr self = reinterpret_cast<uptr>(this);
        if (begin == 0 || backing.size() != arena_bytes || begin % page_size != 0 || arena_bytes > ~uptr{0} - begin)
        {
            return Status::invalid_argument("entry stack arena bounds or alignment are invalid");
        }
        if (begin >= self ? begin - self < sizeof(*this) : self - begin < backing.size())
        {
            return Status::invalid_argument("entry stack arena overlaps ownership metadata");
        }
        backing_ = backing;
        records_.use_fixture();
        for (auto& byte : backing_)
        {
            byte = std::byte{};
        }
        initialized_ = true;
        return Status::success();
    }

    Result<KernelEntryStackHandle> reserve(KernelEntryStackOwner owner, uptr* initial_top = nullptr)
    {
        bool clean = false;
        auto reserved = [&]() -> Result<KernelEntryStackHandle>
        {
            const Guard guard(lock_);
            if (!initialized_)
            {
                return Status::not_initialized("entry stack arena is not initialized");
            }
            if (!fault_)
            {
                return fault_;
            }
            if (owner.pid == 0 || owner.tid == 0)
            {
                return Status::invalid_argument("entry stack owner must name a process and thread");
            }
            const auto hash = bucket(owner);
            for (auto link = heads_[hash]; link; link = links_[link - 1])
            {
                const auto& record = records_[link - 1];
                if (record.pid == owner.pid && record.tid == owner.tid)
                {
                    return Status::already_exists("thread already owns an entry stack lease");
                }
            }
            if (generation_ == ~u64{})
            {
                return Status::overflow("entry stack lease generation exhausted");
            }
            const usize slot = free_ ? free_ - 1 : next_;
            if (slot < (provider_ ? capacity : fixture_slots))
            {
                uptr base{};
                if (provider_)
                {
                    clean = spare_ != 0;
                    const auto run = clean ? Result<uptr>{std::exchange(spare_, 0)} : acquire_(provider_, run_pages());
                    if (!run)
                    {
                        return run.status();
                    }
                    base = run.value();
                    if (!records_.present(slot))
                    {
                        const auto pages = 1 + (indexes_.bytes() * Records::per_page + 4095) / 4096;
                        auto page = acquire_(provider_, pages);
                        if (!page)
                        {
                            auto status = release_(provider_, base, run_pages());
                            if (!status)
                            {
                                fault_ = status;
                                return status;
                            }
                            return page.status();
                        }
                        records_.attach(slot, page.value());
                        registry_pages_ += pages;
                        if (stable_)
                        {
                            for (usize i = 0; i < Records::per_page && slot + i < capacity; ++i)
                            {
                                const auto storage = page.value() + page_size + i * indexes_.bytes();
                                stable_(storage);
                                indexes_.attach(slot + i, storage);
                            }
                        }
                    }
                }
                else
                {
                    base = reinterpret_cast<uptr>(backing_.data() + slot * slot_stride);
                }
                if (free_)
                {
                    free_ = links_[slot];
                }
                else
                {
                    ++next_;
                }
                links_[slot] = heads_[hash];
                heads_[hash] = static_cast<u32>(slot + 1);
                auto& record = records_[slot];
                record = {
                    .lower = base + canary_bytes,
                    .top = base + canary_bytes + usable_bytes,
                    .pid = owner.pid,
                    .tid = owner.tid,
                    .generation = ++generation_,
                    .state = State::reserved
                };
                if (stable_)
                {
                    indexes_.set_active(slot, true);
                }
                ++leased_;
                if (leased_ > peak_)
                {
                    peak_ = leased_;
                }
                return KernelEntryStackHandle{this, static_cast<u32>(slot), record.generation};
            }
            return Status::no_memory("entry stack lease capacity exhausted");
        }();
        // Only this caller can name the slot until the handle is returned.
        if (reserved)
        {
            const auto slot = reserved.value().slot;
            if (provider_)
            {
                auto base = records_[slot].lower - canary_bytes;
                if (!clean)
                {
                    scrub(base + canary_bytes, usable_bytes);
                }
                if (prepare_)
                {
                    prepare_(base + slot_stride);
                    const Guard guard(lock_);
                    rows_.set(slot, base + slot_stride);
                }
            }
            set_canaries(slot, reserved.value().generation);
            if (initial_top)
            {
                *initial_top = records_[slot].top;
            }
        }
        return reserved;
    }

    Result<arch::execution::KernelEntryStackView> activate_entry(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        u16 cpu,
        std::optional<uptr> expected_top = {}
    )
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        auto& record = records_[handle.slot];
        // Its CPU reads an active record without the lock: refuse, never quarantine it here.
        if (record.state != State::reserved)
        {
            return Status::busy("entry stack lease is active on another CPU");
        }
        if (auto status = check_edges(record, handle.slot); !status)
        {
            return quarantine(record, status);
        }
        if (expected_top && record.top != *expected_top)
        {
            return Status::fault("entry stack top disagrees with canonical lease");
        }
        if (!fault_)
        {
            return fault_;
        }
        if (cpu >= smp::max_cpus)
        {
            return Status::invalid_argument("entry stack activation CPU is out of range");
        }
        if (active_slot_[cpu] != capacity)
        {
            return Status::busy("another entry stack lease is active on this CPU");
        }
        if (epoch_ == ~u64{0})
        {
            return Status::overflow("entry stack activation epoch exhausted");
        }
        record.state = State::active;
        record.cpu = cpu;
        record.epoch = ++epoch_;
        ++activations_;
        active_slot_[cpu] = handle.slot;
        return arch::execution::KernelEntryStackView{record, record.generation, record.epoch};
    }

    // Detach the hardware view, keeping this CPU's exclusive activation.
    Status suspend_entry(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        u16 cpu,
        const arch::execution::KernelEntryStackView& view
    )
    {
        const Guard guard(lock_);
        if (!can_repeat(handle, owner, cpu, view))
        {
            return Status::denied("cannot retain changed entry stack");
        }
        records_[handle.slot].state = State::dispatch;
        return {};
    }

    Result<arch::execution::KernelEntryStackView> continue_entry(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        u16 cpu,
        uptr top
    )
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        auto& record = records_[handle.slot];
        if (cpu >= smp::max_cpus || record.state != State::dispatch || record.cpu != cpu
            || active_slot_[cpu] != handle.slot || record.top != top)
        {
            return Status::denied("retained entry stack changed owner");
        }
        if (!fault_ || epoch_ == ~u64{0})
        {
            return !fault_ ? fault_ : Status::overflow("entry stack view epoch exhausted");
        }
        if (auto status = check_edges(record, handle.slot); !status)
        {
            return status;
        }
        // A copied view or a claim from the preceding trap must stay dead.
        record.epoch = ++epoch_;
        record.state = State::active;
        return arch::execution::KernelEntryStackView{record, record.generation, record.epoch};
    }

    Status deactivate_entry(KernelEntryStackHandle handle, KernelEntryStackOwner owner, u16 cpu)
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        auto& record = records_[handle.slot];
        if ((record.state != State::active && record.state != State::dispatch) || record.cpu >= smp::max_cpus
            || active_slot_[record.cpu] != handle.slot)
        {
            return Status::not_found("entry stack lease is not active");
        }
        if (cpu != record.cpu)
        {
            return Status::denied("entry stack activation belongs to another CPU");
        }
        // Revoke every copied view even when a damaged canary prevents reuse.
        record.state = State::reserved;
        active_slot_[cpu] = capacity;
        if (auto status = check_edges(record, handle.slot); !status)
        {
            return quarantine(record, status);
        }
        return Status::success();
    }

    // Only the pinned owner may repeat. Failure goes through normal deactivation.
    // Reuse only the expected words. Every trap still reads both edges.
    class RepeatEdges
    {
        friend class KernelEntryStackPool;
        KernelEntryStackHandle lease_{};
        std::array<u64, 8> words_{};

        [[gnu::always_inline]] bool intact(uptr lower, uptr top) const
        {
            const auto intact = [&](usize i) __attribute__((always_inline))
            {
                u64 low, high;
                __builtin_memcpy(&low, reinterpret_cast<const void*>(lower - 32 + 8 * i), sizeof(low));
                __builtin_memcpy(&high, reinterpret_cast<const void*>(top + 8 * i), sizeof(high));
                return low == words_[i] && high == words_[i + 4];
            };
            return intact(0) && intact(1) && intact(2) && intact(3);
        }

    public:
        // Only after can_repeat on this activation. The pinned owner alone
        // can end it, change its bounds or replace the lease.
        [[nodiscard, gnu::always_inline]] bool still_active(
            const arch::execution::KernelEntryStackView& view,
            uptr capture,
            uptr top
        ) const
        {
            const auto* record = view.record_;
            return record && record->state == arch::execution::KernelEntryStackView::State::active
                   && record->epoch == view.epoch_ && record->generation == view.generation_ && record->top == top
                   && capture >= record->lower && capture < top && intact(record->lower, top);
        }
    };

    [[nodiscard]] bool can_repeat(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        u16 cpu,
        const arch::execution::KernelEntryStackView& view,
        uptr capture = 0,
        uptr top = 0,
        [[maybe_unused]] RepeatEdges* edges = nullptr
    ) const
    {
        if (handle.pool != this || cpu >= smp::max_cpus || handle.slot >= capacity || active_slot_[cpu] != handle.slot
            || !(capture ? view.contains(capture) : view.valid()))
        {
            return false;
        }
        const auto& record = records_[handle.slot];
        if (view.record_ != &record || (capture && record.top != top) || record.generation != handle.generation
            || record.cpu != cpu || record.pid != owner.pid || record.tid != owner.tid)
        {
            return false;
        }
#ifndef OK_ENABLE_TEST_POINTS
        if (edges)
        {
            if (edges->lease_ != handle)
            {
                edges->lease_ = handle;
                for (usize i = 0; i < 4; ++i)
                {
                    edges->words_[i] = canary(handle.slot, handle.generation, canary_bytes - 32 + 8 * i);
                    edges->words_[i + 4] = canary(handle.slot, handle.generation, 8 * i);
                }
            }
            return edges->intact(record.lower, record.top);
        }
#endif
        return check_edges(record, handle.slot).ok();
    }

    Status release(KernelEntryStackHandle handle, KernelEntryStackOwner owner, const uptr* expected_top = nullptr)
    {
        return release_with(handle, owner, expected_top, [] {});
    }

    // Once detached the lease cannot reactivate. Its retiring owner can
    // finish using the row outside the pool lock, before the full scrub.
    template <class Retire>
    Status release_with(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        const uptr* expected_top,
        Retire retire
    )
    {
        {
            const Guard guard(lock_);
            if (auto status = validate_inactive_locked(handle, owner); !status)
            {
                return status;
            }
            // The record stays taken, with no owner, while its backing clears.
            auto& record = records_[handle.slot];
            if (expected_top && *expected_top != record.top)
            {
                return Status::fault("entry stack top disagrees with canonical lease");
            }
            auto* link = &heads_[bucket(owner)];
            while (*link != handle.slot + 1)
            {
                link = &links_[*link - 1];
            }
            *link = links_[handle.slot];
            record.pid = record.tid = 0;
            if (stable_)
            {
                indexes_.set_active(handle.slot, false);
            }
        }
        retire();
        if (prepare_)
        {
            const Guard guard(lock_);
            rows_.set(handle.slot, 0);
        }
        const auto base = records_[handle.slot].lower - canary_bytes;
        scrub(base, provider_ ? run_pages() * page_size : slot_stride);
        const Guard guard(lock_);
        if (provider_)
        {
            // Keep one scrubbed run while there are other live leases.
            if (leased_ == 1 && spare_)
            {
                if (auto status = release_(provider_, spare_, run_pages()); !status)
                {
                    return quarantine(records_[handle.slot], status);
                }
                spare_ = 0;
            }
            if (leased_ > 1 && !spare_)
            {
                spare_ = base;
            }
            else if (auto status = release_(provider_, base, run_pages()); !status)
            {
                return quarantine(records_[handle.slot], status);
            }
        }
        links_[handle.slot] = free_;
        free_ = handle.slot + 1;
        records_[handle.slot] = {};
        --leased_;
        ++releases_;
        return Status::success();
    }

    // Exec can preflight ownership before escrowing handles across replacement;
    // this never changes healthy backing, lease generation or accounting.
    // Also a lease whose CPU suspended its entry to dispatch a call.
    Status validate_detached(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        const Guard guard(lock_);
        return validate_inactive_locked(handle, owner, true);
    }

    Status validate_inactive(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        const Guard guard(lock_);
        return validate_inactive_locked(handle, owner);
    }

    Result<uptr> top(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        const Guard guard(lock_);
        if (auto status = validate_inactive_locked(handle, owner); !status)
        {
            return status;
        }
        return records_[handle.slot].top;
    }

    // The lease's stack top whether it is reserved or active on some CPU: a
    // health check for a thread another CPU may be running. Release and
    // reactivation still require the lease to be inactive.
    Result<uptr> lease_top(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        if (auto status = check_canaries(handle.slot); !status)
        {
            return quarantine(records_[handle.slot], status);
        }
        return records_[handle.slot].top;
    }

    // Whether this exact lease is the one active on `cpu`: what deactivate_entry
    // requires, checked before an eviction commits to deactivating it.
    [[nodiscard]] Status validate_active(KernelEntryStackHandle handle, KernelEntryStackOwner owner, u16 cpu) const
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        const auto& record = records_[handle.slot];
        if (cpu >= smp::max_cpus || record.state != State::active || record.cpu != cpu
            || active_slot_[cpu] != handle.slot)
        {
            return Status::not_found("entry stack lease is not active on this CPU");
        }
        return Status::success();
    }

    Result<u64> inactive_epoch(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        // No hardware writer between detachment and the next view.
        const auto& record = records_[handle.slot];
        if (record.state == State::active)
        {
            return Status::busy("entry stack view is still active");
        }
        return record.epoch;
    }

    // Compare the private record pointer, not merely matching owner/bounds.
    // Equal leases and owners in another pool do not authorize this view.
    Result<u64> active_epoch(
        KernelEntryStackHandle handle,
        KernelEntryStackOwner owner,
        const arch::execution::KernelEntryStackView& view
    ) const
    {
        const Guard guard(lock_);
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        const auto& record = records_[handle.slot];
        if (record.state != State::active || record.cpu >= smp::max_cpus || active_slot_[record.cpu] != handle.slot
            || !view.valid() || view.record_ != &record || view.generation_ != handle.generation
            || view.epoch_ != record.epoch)
        {
            return Status::denied("entry view does not name the exact active pool lease");
        }
        return record.epoch;
    }

    [[nodiscard]] bool active_on(u16 cpu) const
    {
        const Guard guard(lock_);
        return cpu < smp::max_cpus && active_slot_[cpu] != capacity;
    }

    [[nodiscard]] KernelEntryStackAccounting accounting() const
    {
        const Guard guard(lock_);
        usize active = 0;
        for (const auto slot : active_slot_)
        {
            active += slot != capacity;
        }
        return {
            .leased_slots = leased_,
            .active_slots = active,
            .quarantined_slots = quarantined_,
            .peak_slots = peak_,
            .backing_bytes = provider_      ? (registry_pages_ + (leased_ + (spare_ != 0)) * run_pages()) * page_size
                             : initialized_ ? arena_bytes
                                            : 0,
            .leased_usable_bytes = leased_ * usable_bytes,
            .reservations = generation_,
            .releases = releases_,
            .activations = activations_
        };
    }

private:
    using Lock = smp::FineLock<smp::LockRank::entry_stack>;
    using Guard = Lock::Guard;
    using View = arch::execution::KernelEntryStackView;
    using State = View::State;
    using Record = View::Record;

    static constexpr std::array<usize, smp::max_cpus> filled_active_slots()
    {
        std::array<usize, smp::max_cpus> slots{};
        for (auto& slot : slots)
        {
            slot = capacity;
        }
        return slots;
    }

    // The caller holds lock_.
    Status validate_inactive_locked(KernelEntryStackHandle handle, KernelEntryStackOwner owner, bool dispatch = false)
    {
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        auto& record = records_[handle.slot];
        if (record.state != State::reserved && !(dispatch && record.state == State::dispatch))
        {
            return Status::busy("entry stack lease is still active");
        }
        if (auto status = check_canaries(handle.slot); !status)
        {
            return quarantine(record, status);
        }
        return Status::success();
    }

    [[nodiscard]] Status validate(KernelEntryStackHandle handle, KernelEntryStackOwner owner) const
    {
        if (!initialized_)
        {
            return Status::not_initialized("entry stack arena is not initialized");
        }
        if (handle.pool != this || handle.slot >= next_ || handle.generation == 0)
        {
            return Status::invalid_argument("entry stack handle identity is invalid");
        }
        const auto& record = records_[handle.slot];
        if (record.state == State::free || record.generation != handle.generation)
        {
            return Status::not_found("entry stack handle is stale");
        }
        if (!owner.pid || !owner.tid || owner.pid != record.pid || owner.tid != record.tid)
        {
            return Status::denied("entry stack handle belongs to another thread");
        }
        if (record.state == State::quarantined)
        {
            return Status::fault("entry stack lease is quarantined");
        }
        return Status::success();
    }

    // Each lane carries its byte offset. Both page offsets repeat modulo 256.
    static constexpr u64 canary(usize slot, u64 generation, usize offset)
    {
        return generation ^ 0xa2a3a0a1a6a7a4a5ULL ^ ((slot ^ static_cast<u8>(offset)) * 0x0101010101010101ULL);
    }

    static_assert(canary_bytes % sizeof(u64) == 0);

    void set_canaries(usize slot, u64 generation)
    {
        auto* bytes = reinterpret_cast<std::byte*>(records_[slot].lower - canary_bytes);
        constexpr usize period = 256;
        for (usize i = 0; i < period; i += sizeof(u64))
        {
            const auto word = canary(slot, generation, i);
#ifdef OK_HOSTED_LOCK_MODEL
            ++guard_words;
#endif
            __builtin_memcpy(bytes + i, &word, sizeof(word));
        }
        for (usize size = period; size < canary_bytes; size *= 2)
        {
            bulk::copy(bytes + size, bytes, size);
        }
        bulk::copy(bytes + canary_bytes + usable_bytes, bytes, canary_bytes);
    }

    [[nodiscard]] Status check_canaries(usize slot) const
    {
#ifdef OK_HOSTED_LOCK_MODEL
        ++full_checks;
#endif
        const auto& record = records_[slot];
        // The pattern repeats every 256 bytes. Derive each expected word once.
        constexpr usize period = 256;
        static_assert(canary_bytes % period == 0);
        const auto* low = reinterpret_cast<const std::byte*>(record.lower - canary_bytes);
        const auto* high = reinterpret_cast<const std::byte*>(record.top);
        std::array<u64, period / sizeof(u64)> expected;
        for (usize lane = 0; lane < expected.size(); ++lane)
        {
            expected[lane] = canary(slot, record.generation, lane * sizeof(u64));
        }
        for (usize i = 0; i < canary_bytes; i += period)
        {
#ifdef OK_HOSTED_LOCK_MODEL
            ++guard_blocks;
#endif
            if (!bulk::equal_words<period>(low + i, expected.data())
                || !bulk::equal_words<period>(high + i, expected.data()))
            {
                return Status::fault("entry stack canary corruption detected");
            }
        }
        return {};
    }

    Status check_edges([[maybe_unused]] const Record& record, usize slot) const
    {
#ifdef OK_ENABLE_TEST_POINTS
        return check_canaries(slot);
#else
        // Contiguous growth crosses an edge. Preflight and retirement cover gaps.
        constexpr usize bytes = 32;
        const auto* low = reinterpret_cast<const std::byte*>(record.lower - bytes);
        const auto* high = reinterpret_cast<const std::byte*>(record.top);
        const auto intact = [&](usize i)
        {
            u64 prefix, suffix;
            __builtin_memcpy(&prefix, low + i, sizeof(prefix));
            __builtin_memcpy(&suffix, high + i, sizeof(suffix));
            return prefix == canary(slot, record.generation, canary_bytes - bytes + i)
                   && suffix == canary(slot, record.generation, i);
        };
        return intact(0) && intact(8) && intact(16) && intact(24)
                   ? Status{}
                   : Status::fault("entry stack canary corruption detected");
#endif
    }

    Status quarantine(Record& record, Status status)
    {
        record.state = State::quarantined;
        ++quarantined_;
        if (fault_)
        {
            fault_ = status;
        }
        return status;
    }

#if (                                                                                                                  \
    defined(OK_NATIVE_SIGNAL_RUNTIME) && (defined(__powerpc__) || defined(__PPC__)) && __SIZEOF_POINTER__ == 4         \
    && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__                                                                          \
) || defined(OK_PPC32_ADMISSION_MODEL)
    friend struct arch::execution::Ppc32PrivateViewAccess;
#endif
    friend struct KernelEntryStackPoolTestAccess;
    mutable Lock lock_{};
    std::span<std::byte> backing_{};

    // A copied view can outlive retirement. Record pages stay stable even
    // when every stack on the page has been returned.
    struct Records
    {
        static constexpr usize per_page = page_size / sizeof(Record);
        std::array<Record*, (capacity + per_page - 1) / per_page> pages{};
        std::array<Record, fixture_slots> fixture{};
        bool model{};

        void use_fixture()
        {
            model = true;
        }

        bool present(usize slot) const
        {
            return model ? slot < fixture_slots : pages[slot / per_page] != nullptr;
        }

        void attach(usize slot, uptr base)
        {
            auto* p = reinterpret_cast<Record*>(base);
            for (usize i = 0; i < per_page; ++i)
            {
                ::new (p + i) Record{};
            }
            pages[slot / per_page] = p;
        }

        Record& operator[](usize slot)
        {
            return model ? fixture[slot] : pages[slot / per_page][slot % per_page];
        }

        const Record& operator[](usize slot) const
        {
            return const_cast<Records&>(*this)[slot];
        }
    } records_{};

    static void scrub(uptr base, usize bytes)
    {
        if constexpr (bulk::detail::strings)
        {
            bulk::fill(reinterpret_cast<void*>(base), 0, bytes);
            return;
        }
        using Word [[gnu::may_alias]] = uptr;
        auto* words = reinterpret_cast<volatile Word*>(base);
        for (usize i = 0; i < bytes / sizeof(Word); i += 8)
        {
            for (usize j = 0; j < 8; ++j)
            {
                words[i + j] = 0;
            }
        }
    }

    usize run_pages() const
    {
        return slot_stride / page_size + rows_.pages();
    }

    static usize bucket(KernelEntryStackOwner owner)
    {
        return (static_cast<u32>(owner.tid) * 2654435761u + static_cast<u32>(owner.pid) * 16u) % 2048;
    }

    Rows rows_{}, indexes_{};
    uptr spare_{};
    void* provider_{};
    Result<uptr> (*acquire_)(void*, usize){};
    Status (*release_)(void*, uptr, usize){};
    Prepare prepare_{}, stable_{};
    std::array<u32, 2048> heads_{};
    std::array<u32, capacity> links_{};
    u32 next_{}, free_{};
    usize leased_{}, peak_{}, quarantined_{}, registry_pages_{};
    std::array<usize, smp::max_cpus> active_slot_{filled_active_slots()};
    u64 generation_{}, releases_{}, epoch_{}, activations_{};
    Status fault_{};
    bool initialized_{};
};

// Hosted legacy models supply flat storage, including callers without leases.
#if defined(OK_KERNEL_FREESTANDING) || defined(OK_HOSTED_OWNER_ROWS)
template <class T>
using LeaseTable = OwnerColumn<T, KernelEntryStackPool::capacity>;
#else
template <class T>
using LeaseTable = std::array<T, KernelEntryStackPool::fixture_slots>;
#endif

template <class Table>
usize table_next(const Table& table, usize first)
{
    if constexpr (requires { table.next(first); })
    {
        return table.next(first);
    }
    else
    {
        return first;
    }
}
} // namespace ok::memory
