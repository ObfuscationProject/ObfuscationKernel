#pragma once

#include "ok/arch/kernel_entry_stack.hpp"
#include "ok/core/types.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/smp.hpp"
#include "ok/user/native_signal_config.hpp"

#include <array>
#include <span>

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
    static constexpr usize capacity = 128;
    static constexpr usize page_size = 4096;
    static constexpr usize usable_bytes = 65536;
    static constexpr usize canary_bytes = page_size;
    static constexpr usize slot_stride = usable_bytes + 2 * canary_bytes;
    static constexpr usize arena_bytes = capacity * slot_stride;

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
        for (auto& byte : backing_)
        {
            byte = std::byte{};
        }
        initialized_ = true;
        return Status::success();
    }

    Result<KernelEntryStackHandle> reserve(KernelEntryStackOwner owner)
    {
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
            for (const auto& record : records_)
            {
                if (record.state != State::free && record.pid == owner.pid && record.tid == owner.tid)
                {
                    return Status::already_exists("thread already owns an entry stack lease");
                }
            }
            if (generation_ == ~u64{0})
            {
                return Status::overflow("entry stack lease generation exhausted");
            }
            for (usize slot = 0; slot < capacity; ++slot)
            {
                auto& record = records_[slot];
                if (record.state != State::free)
                {
                    continue;
                }
                const uptr lower = reinterpret_cast<uptr>(backing_.data() + slot * slot_stride + canary_bytes);
                record = {
                    .lower = lower,
                    .top = lower + usable_bytes,
                    .pid = owner.pid,
                    .tid = owner.tid,
                    .generation = ++generation_,
                    .state = State::reserved
                };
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
            set_canaries(reserved.value().slot, reserved.value().generation);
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
        if (record.state == State::active)
        {
            return Status::busy("entry stack lease is active on another CPU");
        }
        if (auto status = check_canaries(handle.slot); !status)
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
        active_slot_[cpu] = handle.slot;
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
        if (record.state != State::active || record.cpu >= smp::max_cpus || active_slot_[record.cpu] != handle.slot)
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
        if (auto status = check_canaries(handle.slot); !status)
        {
            return quarantine(record, status);
        }
        return Status::success();
    }

    Status release(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        {
            const Guard guard(lock_);
            if (auto status = validate_inactive_locked(handle, owner); !status)
            {
                return status;
            }
            // The record stays taken, with no owner, while its backing clears.
            auto& record = records_[handle.slot];
            record.pid = record.tid = 0;
        }
        auto bytes = backing_.subspan(handle.slot * slot_stride, slot_stride);
        for (auto& byte : bytes)
        {
            byte = std::byte{};
        }
        const Guard guard(lock_);
        records_[handle.slot] = {};
        --leased_;
        ++releases_;
        return Status::success();
    }

    // Exec can preflight ownership before escrowing handles across replacement;
    // this never changes healthy backing, lease generation or accounting.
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
        if (auto status = validate_inactive_locked(handle, owner); !status)
        {
            return status;
        }
        return records_[handle.slot].epoch;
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
            .backing_bytes = initialized_ ? arena_bytes : 0,
            .leased_usable_bytes = leased_ * usable_bytes,
            .reservations = generation_,
            .releases = releases_,
            .activations = epoch_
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
    Status validate_inactive_locked(KernelEntryStackHandle handle, KernelEntryStackOwner owner)
    {
        if (auto status = validate(handle, owner); !status)
        {
            return status;
        }
        auto& record = records_[handle.slot];
        if (record.state == State::active)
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
        if (handle.pool != this || handle.slot >= capacity || handle.generation == 0)
        {
            return Status::invalid_argument("entry stack handle identity is invalid");
        }
        const auto& record = records_[handle.slot];
        if (record.state == State::free || record.generation != handle.generation)
        {
            return Status::not_found("entry stack handle is stale");
        }
        if (owner.pid != record.pid || owner.tid != record.tid)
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
        auto* bytes = backing_.data() + slot * slot_stride;
        for (usize i = 0; i < canary_bytes; i += sizeof(u64))
        {
            const auto word = canary(slot, generation, i);
            __builtin_memcpy(bytes + i, &word, sizeof(word));
            __builtin_memcpy(bytes + canary_bytes + usable_bytes + i, &word, sizeof(word));
        }
    }

    [[nodiscard]] Status check_canaries(usize slot) const
    {
        const auto* bytes = backing_.data() + slot * slot_stride;
        const u64 generation = records_[slot].generation;
        for (usize i = 0; i < canary_bytes; i += sizeof(u64))
        {
            const auto expected = canary(slot, generation, i);
            u64 prefix, suffix;
            __builtin_memcpy(&prefix, bytes + i, sizeof(prefix));
            __builtin_memcpy(&suffix, bytes + canary_bytes + usable_bytes + i, sizeof(suffix));
            if (prefix != expected || suffix != expected)
            {
                return Status::fault("entry stack canary corruption detected");
            }
        }
        return Status::success();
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
    std::array<Record, capacity> records_{};
    usize leased_{}, peak_{}, quarantined_{};
    std::array<usize, smp::max_cpus> active_slot_{filled_active_slots()};
    u64 generation_{}, releases_{}, epoch_{};
    Status fault_{};
    bool initialized_{};
};

} // namespace ok::memory
