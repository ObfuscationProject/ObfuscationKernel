#pragma once
#include "ok/arch/bytes.hpp"
#include "ok/arch/execution.hpp"
#include "ok/memory/memory.hpp"
#include "ok/smp/lock.hpp"

#include <optional>
#include <utility>

namespace ok::user::native
{
// Canonical ownership of native user and kernel-object frames. PageMapping
// remains an architecture interface, not an allocation handle. Only this
// registry may return retained owner/generation tokens to the allocator.
// Activation requires already established supervisor access to every supplied
// frame address. Per-frame state lives in the allocator's PageDescriptor of
// each owned frame, so the registry grows with the allocator instead of a
// fixed table. The allocator may be shared: frames of other kinds are never
// touched.
//
// Locking: one lock (rank page_pool) covers the quotas, the counters and the
// reference, pin, file and flag fields of every descriptor of a native kind; the
// frame lock nests inside it. Any CPU may call it with interrupts masked,
// outside interrupt top halves. Work proportional to a run's size (zeroing)
// happens after the run is reserved, outside the lock.
class NativePagePool final : private NonCopyable
{
    using Lock = smp::FineLock<smp::LockRank::page_pool>;
    using Guard = Lock::Guard;

public:
    static constexpr usize page_size = arch::execution::page_size;
    enum class Source : u8
    {
        inactive,
        linker_reserved,
        qualified_firmware
    };

    class Lease final
    {
    public:
        Lease() = default;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;

        Lease(Lease&& other) noexcept
        {
            *this = std::move(other);
        }

        Lease& operator=(Lease&& other) noexcept
        {
            if (this != &other)
            {
                // A discarded active token must remain discoverable in the
                // pool, even if a caller accidentally overwrites its lease.
                if (pool_)
                {
                    static_cast<void>(pool_->quarantine_kernel_page(*this));
                }
                bytes = other.bytes;
                pool_ = other.pool_;
                frame_ = other.frame_;
                other.bytes = {};
                other.pool_ = nullptr;
                other.frame_ = {};
            }
            return *this;
        }

        constexpr ~Lease()
        {
            if (pool_)
            {
                static_cast<void>(pool_->quarantine_kernel_page(*this));
            }
        }

        std::span<std::byte> bytes{};

    private:
        friend class NativePagePool;

        Lease(NativePagePool* pool, memory::PhysicalFrame frame)
            : bytes(reinterpret_cast<std::byte*>(frame.address), page_size)
            , pool_(pool)
            , frame_(frame)
        {
        }

        NativePagePool* pool_{};
        memory::PhysicalFrame frame_{};
    };

    // Exclusive form: the pool owns every frame of a dedicated allocator; user
    // pages may use all frames outside the kernel-object reserve.
    Status activate(memory::FrameAllocator& frames, Source source, usize kernel_reserve_pages = 0)
    {
        if (frames.free_frames() != frames.total_frames())
        {
            return Status::invalid_argument("native frame pool contract mismatch");
        }
        return activate(
            frames,
            source,
            kernel_reserve_pages,
            kernel_reserve_pages > frames.total_frames() ? 0 : frames.total_frames() - kernel_reserve_pages
        );
    }

    // Shared form: explicit object reserve and user-page quota over an
    // allocator other owners also draw from.
    Status activate(
        memory::FrameAllocator& frames,
        Source source,
        usize kernel_reserve_pages,
        usize user_limit_pages,
        bool share_unused = false
    )
    {
        const Guard guard(lock_);
        if (frames_)
        {
            return Status::already_exists("native page pool already active");
        }
        if ((source != Source::linker_reserved && source != Source::qualified_firmware)
            || frames.page_size() != page_size || !frames.total_frames() || kernel_reserve_pages > frames.total_frames()
            || user_limit_pages > frames.total_frames() - kernel_reserve_pages)
        {
            return Status::invalid_argument("native frame pool contract mismatch");
        }
        frames_ = &frames;
        source_ = source;
        kernel_reserve_ = kernel_reserve_pages;
        // The shared allocator can lend unused user capacity to kernel objects.
        object_limit_ = share_unused ? frames.total_frames() : kernel_reserve_pages;
        user_limit_ = user_limit_pages;
        credit_ready_.store(true, std::memory_order_release);
        return Status::success();
    }

    Result<uptr> allocate()
    {
        auto acquired = allocate_frame();
        return acquired ? Result<uptr>(acquired.value().address) : Result<uptr>(acquired.status());
    }

    Result<memory::PhysicalFrame> allocate_frame()
    {
        const Guard guard(lock_);
        return acquire(memory::PageKind::native_user);
    }

    [[nodiscard]] memory::FrameAllocator* backing() const
    {
        return frames_;
    }

    // After quiescence: exclude a racing pin or retain before touching the bytes.
    bool isolate(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        auto* page = state(frame, memory::PageKind::native_user);
        if (!page || page->references != 1 || page->pins || page->flags)
        {
            return false;
        }
        page->kind = static_cast<u8>(memory::PageKind::compressed);
        return true;
    }

    Status finish_isolated(const memory::PhysicalFrame& frame, bool release)
    {
        const Guard guard(lock_);
        auto* page = state(frame, memory::PageKind::compressed);
        if (!page)
        {
            return Status::fault("compressed backing lost its owner");
        }
        page->kind = static_cast<u8>(memory::PageKind::native_user);
        if (!release)
        {
            return {};
        }
        auto status = release_frame(frame, *page);
        if (!status)
        {
            page->kind = static_cast<u8>(memory::PageKind::compressed);
        }
        return status;
    }

    Status reserve_user(usize count)
    {
        if constexpr (smp::shared_smp_state)
        {
            if (credit_ready_.load(std::memory_order_acquire) && frames_->exchange_credit(this, count, true))
            {
                return {};
            }
        }
        const Guard guard(lock_);
        if (!frames_)
        {
            return Status::not_initialized("native page pool inactive");
        }
        if (!admits_user(count))
        {
            return Status::no_memory("native user reservation exceeds quota");
        }
        if (auto status = frames_->promise(count); !status)
        {
            return status;
        }
        reserved_ += count;
        return {};
    }

    Status cancel_user(usize count)
    {
        if constexpr (smp::shared_smp_state)
        {
            if (credit_ready_.load(std::memory_order_acquire) && frames_->exchange_credit(this, count, false))
            {
                return {};
            }
        }
        const Guard guard(lock_);
        if (count > reserved_)
        {
            collect_credits();
        }
        if (count > reserved_)
        {
            return Status::fault("native user reservation underflow");
        }
        if (count)
        {
            if constexpr (smp::shared_smp_state)
            {
                if (frames_->cache_cancelled(this, count))
                {
                    reserved_ -= count;
                    local_bound_ += count;
                    return {};
                }
            }
            if (auto status = frames_->cancel(count); !status)
            {
                return status;
            }
            reserved_ -= count;
        }
        return {};
    }

    [[nodiscard]] usize charged() const
    {
        const Guard guard(lock_);
        collect_credits();
        return user_count_ + reserved_;
    }

    [[nodiscard]] usize reserved_count() const
    {
        const Guard guard(lock_);
        collect_credits();
        return reserved_;
    }

    static constexpr usize commit_limit = 16;

    // Return the committed prefix. Only the faulting page is required.
    Result<usize> commit_user(std::span<memory::PhysicalFrame> out, bool shared = false)
    {
        if (out.empty() || out.size() > commit_limit)
        {
            return Status::invalid_argument("invalid native commit batch");
        }
        const Guard guard(lock_);
        if (reserved_ < out.size())
        {
            collect_credits();
        }
        if (!reserved_)
        {
            return Status::fault("missing native user reservation");
        }
        const memory::FrameAllocator::Guard frames(frames_->lock_);
        // Keep the faulting page funded when either reserve is tight.
        if (out.size() > 1
            && (frames_->free_frames() - frames_->promised_ < out.size()
                || user_limit_ - user_count_ - reserved_ - local_bound_ < out.size()))
        {
            out = out.first(1);
        }
        usize count = 0;
        while (count < out.size() && reserved_)
        {
            auto result = frames_->commit_locked();
            if (!result)
            {
                if (!count)
                {
                    return result.status();
                }
                break;
            }
            const auto frame = result.value();
            auto& descriptor = frames_->descriptors_[frame.index];
            descriptor.kind = static_cast<u8>(memory::PageKind::native_user);
            descriptor.references = 1;
            descriptor.flags = shared ? shared_flag : 0;
            out[count++] = frame;
            --reserved_;
        }
        user_count_ += count;
        record_allocations(count);
        return count;
    }

    Result<memory::PhysicalFrame> commit_user()
    {
        memory::PhysicalFrame frame;
        auto result = commit_user({&frame, 1});
        return result ? Result<memory::PhysicalFrame>(frame) : Result<memory::PhysicalFrame>(result.status());
    }

    Status undo_commit(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        // Only unpublished commits can be rolled back into promises.
        auto* page = state(frame, memory::PageKind::native_user);
        if (!page || page->references != 1 || page->pins)
        {
            return Status::fault("cannot restore a shared or pinned commit");
        }
        if (auto status = release_frame(frame, *page, true); !status)
        {
            return status;
        }
        ++reserved_;
        return {};
    }

    Status check_user_frames(std::span<const memory::PhysicalFrame> frames) const
    {
        const Guard guard(lock_);
        if (!frames_)
        {
            return Status::not_initialized("native page pool inactive");
        }
        return frames_->visit_descriptors(
            frames,
            [](const memory::PageDescriptor& page)
            {
                return page.kind == static_cast<u8>(memory::PageKind::native_user) && page.references
                           ? Status{}
                           : Status::fault("mapping frame has no live user reference");
            }
        );
    }

    // Allocation and fork both serialize with this snapshot. The caller
    // holds mm, so an exclusive anonymous frame cannot gain another owner.
    Status inspect_private(std::span<const memory::PhysicalFrame> frames, std::span<u8> exclusive) const
    {
        const Guard guard(lock_);
        if (!frames_ || exclusive.size() < frames.size())
        {
            return Status::invalid_argument("missing private frame snapshot");
        }
        usize index = 0;
        return frames_->visit_descriptors(
            frames,
            [&](const memory::PageDescriptor& page)
            {
                if (page.kind != static_cast<u8>(memory::PageKind::native_user) || !page.references
                    || (page.flags & (pending_flag | shared_flag | file_flag)))
                {
                    return Status::fault("invalid private frame");
                }
                exclusive[index++] = page.references == 1;
                return Status{};
            }
        );
    }

    // Stop at the first special alias. Its provider owns the retain protocol.
    Result<usize> fork_private(std::span<const memory::PhysicalFrame> frames)
    {
        const Guard guard(lock_);
        usize count = 0;
        if (!frames_)
        {
            return Status::not_initialized("native page pool inactive");
        }
        auto status = frames_->visit_descriptors(
            frames,
            [&](memory::PageDescriptor& page)
            {
                if (page.kind != static_cast<u8>(memory::PageKind::native_user) || !page.references
                    || (page.flags & pending_flag))
                {
                    return Status::fault("fork lost a private frame");
                }
                if (page.flags & (shared_flag | file_flag))
                {
                    return Status::unsupported("special alias");
                }
                if (page.references == max_count)
                {
                    return Status::overflow("fork reference count exhausted");
                }
                ++page.references;
                ++count;
                return Status{};
            }
        );
        // The caller publishes exactly this prefix to the embryo. Its next
        // iteration handles the alias or reports the failure.
        if (!count && !status && status.code() != StatusCode::unsupported)
        {
            return status;
        }
        return count;
    }

    Result<Lease> allocate_kernel_page()
    {
        const Guard guard(lock_);
        auto acquired = acquire(memory::PageKind::native_object);
        if (!acquired)
        {
            return acquired.status();
        }
        const auto& frame = acquired.value();
        if (!frame.address || frame.address % page_size || frame.address > ~uptr{0} - (page_size - 1))
        {
            if (auto status = release_frame(frame); !status)
            {
                return status;
            }
            return Status::fault("kernel page backing address is not a complete aligned page");
        }
        // Preserve the established supervisor address verbatim. In particular,
        // MIPS linker backing is a KSEG alias, not a low physical bus address.
        return Lease{this, frame};
    }

    Status release_kernel_page(Lease& lease)
    {
        const Guard guard(lock_);
        const auto& frame = lease.frame_;
        if (lease.pool_ != this || !live(frame, memory::PageKind::native_object)
            || lease.bytes.data() != reinterpret_cast<std::byte*>(frame.address) || lease.bytes.size() != page_size)
        {
            return Status::invalid_argument("kernel page lease is foreign, modified or stale");
        }
        if (auto status = release_frame(frame); !status)
        {
            return status;
        }
        lease.bytes = {};
        lease.pool_ = nullptr;
        lease.frame_ = {};
        return Status::success();
    }

    // This is a last-resort ownership transfer, not a retry of a failed
    // release. The canonical frame handle remains in this pool and cannot be
    // reallocated; diagnostics can identify the exact retained generation.
    Status quarantine_kernel_page(Lease& lease)
    {
        const Guard guard(lock_);
        const auto& frame = lease.frame_;
        auto* descriptor = lease.pool_ == this ? state(frame, memory::PageKind::native_object) : nullptr;
        if (!descriptor)
        {
            return Status::invalid_argument("kernel page lease cannot be quarantined");
        }
        if (!(descriptor->flags & quarantined_flag))
        {
            ++quarantined_count_;
        }
        descriptor->flags |= quarantined_flag;
        lease.bytes = {};
        lease.pool_ = nullptr;
        lease.frame_ = {};
        return Status::success();
    }

    // Whole aligned pages, including the hardware tables, start clean.
    static void clear_pages(uptr address, usize pages)
    {
        bulk::fill(reinterpret_cast<std::byte*>(address), 0, pages * page_size);
    }

    // `pages` zero-filled frames whose first address is aligned to
    // `alignment`. They count against the object reserve like leased pages
    // and are released as the same run. The run is reserved under the lock
    // and zeroed after it, since only the caller can reach it yet.
    // `zeroed` is false for a caller that writes every byte before it reads it.
    Result<uptr> allocate_object_run(usize pages, usize alignment = page_size, bool zeroed = true)
    {
        auto reserved = reserve_object_run(pages, alignment);
        if (!reserved || !zeroed)
        {
            return reserved;
        }
        clear_pages(reserved.value(), pages);
        return reserved;
    }

    Status release_object_run(uptr address, usize pages)
    {
        const Guard guard(lock_);
        auto index =
            frames_ ? frames_->index_of(address) : Result<usize>(Status::not_initialized("native page pool inactive"));
        if (!index)
        {
            return index.status();
        }
        const memory::FrameAllocator::Guard physical(frames_->lock_);
        auto first = frames_->handle_at_locked(index.value());
        if (!first || first.value().address != address || !pages)
        {
            return Status::invalid_argument("kernel-object run is foreign or stale");
        }
        for (usize offset = 0; offset < pages; ++offset)
        {
            auto frame = offset ? frames_->handle_at_locked(index.value() + offset) : first;
            const auto* descriptor = frame ? &frames_->descriptors_[frame.value().index] : nullptr;
            if (!descriptor || descriptor->kind != static_cast<u8>(memory::PageKind::native_object)
                || (descriptor->flags & quarantined_flag) || frame.value().address != address + offset * page_size)
            {
                return Status::invalid_argument("kernel-object run is foreign, stale or not wholly owned");
            }
        }
        if (auto status = frames_->release_contiguous_locked(first.value(), pages, runs_); !status)
        {
            return status;
        }
        object_count_ -= pages;
        releases_ += pages;
        return Status::success();
    }

    // Last resort for a run its owner could not release: every live object
    // frame of the run stays allocated and is reported as quarantined.
    Status quarantine_object_run(uptr address, usize pages)
    {
        const Guard guard(lock_);
        auto index =
            frames_ ? frames_->index_of(address) : Result<usize>(Status::not_initialized("native page pool inactive"));
        if (!index)
        {
            return index.status();
        }
        Status result{};
        for (usize offset = 0; offset < pages; ++offset)
        {
            auto frame = frames_->handle_at(index.value() + offset);
            auto* descriptor = frame ? state(frame.value(), memory::PageKind::native_object) : nullptr;
            if (!descriptor)
            {
                if (result)
                {
                    result = Status::invalid_argument("kernel-object run frame is foreign or free");
                }
                continue;
            }
            if (!(descriptor->flags & quarantined_flag))
            {
                ++quarantined_count_;
            }
            descriptor->flags |= quarantined_flag;
        }
        return result;
    }

    [[nodiscard]] usize quarantined_kernel_page_count() const
    {
        return read(quarantined_count_);
    }

    // Allocator index of a quarantined kernel page.
    [[nodiscard]] std::optional<memory::PhysicalFrame> quarantined_kernel_page(usize index) const
    {
        const Guard guard(lock_);
        if (!frames_)
        {
            return std::nullopt;
        }
        auto frame = frames_->handle_at(index);
        if (!frame)
        {
            return std::nullopt;
        }
        const auto* descriptor = state(frame.value(), memory::PageKind::native_object);
        return descriptor && (descriptor->flags & quarantined_flag) ? std::optional{frame.value()} : std::nullopt;
    }

    [[nodiscard]] bool owns(uptr address) const
    {
        return handle(address).has_value();
    }

    [[nodiscard]] bool valid(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        return live(frame, memory::PageKind::native_user);
    }

    // The canonical file owner excludes new aliases while copying a private range.
    [[nodiscard]] Result<bool> file_range(std::span<const memory::PhysicalFrame> frames) const
    {
        const Guard guard(lock_);
        bool exclusive = true;
        for (const auto& frame : frames)
        {
            const auto* descriptor = state(frame, memory::PageKind::native_user);
            if (!descriptor || !descriptor->references)
            {
                return Status::fault("shared file lost a canonical frame");
            }
            exclusive &= descriptor->references == 1 && !descriptor->pins;
        }
        return exclusive;
    }

    [[nodiscard]] bool referenced(const memory::PhysicalFrame& frame, bool* exclusive = nullptr) const
    {
        const Guard guard(lock_);
        const auto* descriptor = state(frame, memory::PageKind::native_user);
        if (exclusive)
        {
            *exclusive = descriptor && descriptor->references == 1 && !descriptor->pins;
        }
        return descriptor && descriptor->references;
    }

    // Independent table/waiter holds are visible only for an exact canonical
    // allocator generation. An address may already name a different owner.
    [[nodiscard]] Result<usize> pin_count(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        const auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor)
        {
            return Status::invalid_argument("native frame pin query is foreign or stale");
        }
        return usize{descriptor->pins};
    }

    Status mark_shared(const memory::PhysicalFrame& frame, bool placeholder = false)
    {
        const Guard guard(lock_);
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || descriptor->references != 1 || (descriptor->flags & pending_flag))
        {
            return Status::invalid_argument("shared frame classification requires one live owner");
        }
        descriptor->flags |= shared_flag;
        if (placeholder)
        {
            descriptor->flags |= placeholder_flag;
        }
        return Status::success();
    }

    struct FileLocation
    {
        u16 slot;
        usize page;
    };

    [[nodiscard]] std::optional<FileLocation> file_location(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        const auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || !descriptor->references || !(descriptor->flags & file_flag))
        {
            return std::nullopt;
        }
        const auto location = descriptor->file_location;
        return FileLocation{static_cast<u16>(location), static_cast<usize>(location >> 16)};
    }

    Status retain_shared(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || !(descriptor->flags & shared_flag) || !descriptor->references
            || (descriptor->flags & pending_flag))
        {
            return Status::invalid_argument("shared frame is foreign, stale or pending release");
        }
        // One inaccessible frame can stand for an entire user window, including fork copies.
        const u32 limit = descriptor->flags & placeholder_flag ? ~u32{0} : max_count;
        if (descriptor->references == limit)
        {
            return Status::overflow("shared frame reference count exhausted");
        }
        ++descriptor->references;
        return Status::success();
    }

    // Copy-on-write fork: each address space sharing a private frame holds one
    // reference. The shared classification stays clear, so writes copy.
    Status retain_copy(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || (descriptor->flags & (shared_flag | pending_flag)) || !descriptor->references)
        {
            return Status::invalid_argument("copy-on-write frame is foreign, shared, stale or pending release");
        }
        if (descriptor->references == max_count)
        {
            return Status::overflow("copy-on-write frame reference count exhausted");
        }
        ++descriptor->references;
        return Status::success();
    }

    Status release_reference(const memory::PhysicalFrame& frame, bool named = false)
    {
        const Guard guard(lock_);
        if (!frames_)
        {
            return Status::invalid_argument("native user frame is foreign");
        }
        const memory::FrameAllocator::Guard frames(frames_->lock_);
        return release_reference_locked(frame, named);
    }

    // Report the consumed prefix even on failure. File aliases have their own lock order.
    Status release_unmapped(std::span<const memory::PhysicalFrame> frames, usize& consumed)
    {
        const Guard guard(lock_);
        consumed = 0;
        if (!frames_ && !frames.empty())
        {
            return Status::invalid_argument("native user frame is foreign");
        }
        while (consumed < frames.size())
        {
            const memory::FrameAllocator::Guard held(frames_->lock_);
            for (usize i = 0; i < 64 && consumed < frames.size(); ++i)
            {
                if (auto status = release_reference_locked(frames[consumed], false, true); !status)
                {
                    return status.code() == StatusCode::unsupported ? Status{} : status;
                }
                ++consumed;
            }
        }
        return {};
    }

    Status release(uptr address)
    {
        const Guard guard(lock_);
        const auto frame = find_user(address);
        if (!frame)
        {
            return Status::not_found("native user frame has no retained owner");
        }
        const memory::FrameAllocator::Guard frames(frames_->lock_);
        return release_reference_locked(*frame);
    }

    Status pin(uptr address)
    {
        const Guard guard(lock_);
        const auto frame = find_user(address);
        return frame ? pin_locked(*frame) : Status::fault("invalid native frame quarantine pin");
    }

    // A waiter retains the exact allocator generation, never a mutable VM
    // record or an address that may later name a MAP_FIXED replacement.
    Status pin(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        return pin_locked(frame);
    }

    Status unpin(uptr address)
    {
        const Guard guard(lock_);
        const auto frame = find_user(address);
        return frame ? unpin_locked(*frame) : Status::fault("invalid native frame quarantine release");
    }

    Status unpin(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        return unpin_locked(frame);
    }

    [[nodiscard]] Source source() const
    {
        return source_;
    }

    // used_count is all registry-owned pages; pins and pending are user subsets.
    [[nodiscard]] usize used_count() const
    {
        const Guard guard(lock_);
        return user_count_ + object_count_;
    }

    [[nodiscard]] usize user_count() const
    {
        return read(user_count_);
    }

    [[nodiscard]] usize object_count() const
    {
        return read(object_count_);
    }

    [[nodiscard]] usize total_count() const
    {
        return frames_ ? frames_->total_frames() : 0;
    }

    // Do not miss a provider that finishes while an unsuccessful edit rolls back.
    [[nodiscard]] u32 cache_pressure() const
    {
        return frames_ ? frames_->pressure_.load(std::memory_order_acquire) : 0;
    }

    [[nodiscard]] bool reclaim_pending() const
    {
        return frames_ && frames_->deferred_.load(std::memory_order_acquire);
    }

    [[nodiscard]] usize free_count() const
    {
        return frames_ ? frames_->free_frames() : 0;
    }

    [[nodiscard]] usize kernel_reserve_count() const
    {
        return kernel_reserve_;
    }

    [[nodiscard]] usize user_capacity_count() const
    {
        return user_limit_;
    }

    [[nodiscard]] usize pinned_count() const
    {
        return read(pinned_count_);
    }

    [[nodiscard]] usize pending_count() const
    {
        return read(pending_count_);
    }

    [[nodiscard]] usize pending_mount_pages() const
    {
        return read(pending_mount_pages_);
    }

    [[nodiscard]] usize reference_count(uptr address) const
    {
        const Guard guard(lock_);
        const auto frame = find_user(address);
        return frame ? state(*frame, memory::PageKind::native_user)->references : 0;
    }

    [[nodiscard]] bool is_shared(uptr address) const
    {
        const Guard guard(lock_);
        const auto frame = find_user(address);
        return frame && (state(*frame, memory::PageKind::native_user)->flags & shared_flag);
    }

    [[nodiscard]] usize peak_count() const
    {
        return read(peak_);
    }

    [[nodiscard]] u64 allocations() const
    {
        return read(allocations_);
    }

    [[nodiscard]] u64 releases() const
    {
        return read(releases_);
    }

    [[nodiscard]] std::optional<memory::PhysicalFrame> handle(uptr address) const
    {
        const Guard guard(lock_);
        return find_user(address);
    }

private:
#if defined(OK_ENABLE_TEST_POINTS)
    friend struct NativePagePoolFaultProbe;
#endif
    friend class SharedMemoryFiles;

    static constexpr u8 quarantined_flag = 1, pending_flag = 2, shared_flag = 4;
    static constexpr u8 mount_flag = 8, placeholder_flag = 16, file_flag = 32;
    // Pins and ordinary frame references keep the established 16-bit bound.
    static constexpr u32 max_count = 65535;

    // Anonymous shared frames and revocation placeholders have no file.
    Status mark_file(const memory::PhysicalFrame& frame, u16 slot, usize page)
    {
        const Guard guard(lock_);
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || descriptor->references != 1 || descriptor->flags)
        {
            return Status::invalid_argument("file frame requires a new owner");
        }
        if (static_cast<u64>(page) > (~u64{0} >> 16))
        {
            return Status::overflow("file page exceeds descriptor range");
        }
        descriptor->file_location = (static_cast<u64>(page) << 16) | slot;
        descriptor->flags |= shared_flag | file_flag;
        return {};
    }

    // Test exclusive ownership and retire under the same lock as pinning.
    bool discard_file_page(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || !(descriptor->flags & file_flag) || descriptor->references != 1 || descriptor->pins)
        {
            return false;
        }
        const memory::FrameAllocator::Guard frames(frames_->lock_);
        return release_reference_locked(frame).ok();
    }

    // A pin or a refused release can keep a detached frame alive.
    void detach_file(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        if (auto* descriptor = state(frame, memory::PageKind::native_user))
        {
            descriptor->flags &= ~file_flag;
            descriptor->file_location = 0;
        }
    }

    template <typename T>
    [[nodiscard]] T read(const T& field) const
    {
        const Guard guard(lock_);
        return field;
    }

    [[nodiscard]] static bool same_frame(const memory::PhysicalFrame& left, const memory::PhysicalFrame& right)
    {
        return left.owner == right.owner && left.index == right.index && left.generation == right.generation
               && left.address == right.address;
    }

    [[nodiscard]] memory::PageDescriptor* state(const memory::PhysicalFrame& frame, memory::PageKind kind)
    {
        auto* descriptor = frames_ && frame.owner == frames_ ? frames_->descriptor(frame) : nullptr;
        return descriptor && descriptor->kind == static_cast<u8>(kind) ? descriptor : nullptr;
    }

    [[nodiscard]] const memory::PageDescriptor* state(const memory::PhysicalFrame& frame, memory::PageKind kind) const
    {
        const auto* descriptor = frames_ && frame.owner == frames_ ? frames_->descriptor(frame) : nullptr;
        return descriptor && descriptor->kind == static_cast<u8>(kind) ? descriptor : nullptr;
    }

    [[nodiscard]] bool live(const memory::PhysicalFrame& frame, memory::PageKind kind) const
    {
        return state(frame, kind) != nullptr;
    }

    // The caller holds lock_ for every helper below.
    void collect_credits() const
    {
        if (local_bound_)
        {
            reserved_ += frames_->collect_credits(this);
            local_bound_ = 0;
        }
    }

    bool admits_user(usize count) const
    {
        if (count > user_limit_ - user_count_ - reserved_ - local_bound_)
        {
            collect_credits();
        }
        return count <= user_limit_ - user_count_ - reserved_;
    }

    Result<memory::PhysicalFrame> acquire(memory::PageKind kind)
    {
        if (!frames_)
        {
            return Status::not_initialized("native page pool inactive");
        }
        const bool user = kind == memory::PageKind::native_user;
        if ((user && !admits_user(1)) || (!user && object_count_ >= object_limit_))
        {
            return Status::no_memory("native page purpose quota exhausted");
        }
        auto frame = frames_->allocate();
        if (!frame)
        {
            return frame.status();
        }
        auto* descriptor = frames_->descriptor(frame.value());
        if (!descriptor || descriptor->kind != static_cast<u8>(memory::PageKind::unowned))
        {
            static_cast<void>(frames_->release(frame.value()));
            return Status::fault("native frame registry collision");
        }
        descriptor->kind = static_cast<u8>(kind);
        if (user)
        {
            descriptor->references = 1;
            ++user_count_;
        }
        else
        {
            ++object_count_;
        }
        record_allocations(1);
        return frame;
    }

    void record_allocations(usize count)
    {
        allocations_ += count;
        const auto used = user_count_ + object_count_;
        if (used > peak_)
        {
            peak_ = used;
        }
    }

    // A run of `pages` object frames, owned by the caller and not yet zeroed.
    Result<uptr> reserve_object_run(usize pages, usize alignment)
    {
        const Guard guard(lock_);
        if (!frames_)
        {
            return Status::not_initialized("native page pool inactive");
        }
        if (!pages || pages > object_limit_ - object_count_)
        {
            return pages ? Status::no_memory("native page purpose quota exhausted")
                         : Status::invalid_argument("empty kernel-object run");
        }
        auto first = pages == 1 && alignment <= page_size ? frames_->allocate(runs_)
                                                          : frames_->allocate_contiguous(pages, runs_, alignment);
        if (!first)
        {
            return first.status();
        }
        const memory::FrameAllocator::Guard physical(frames_->lock_);
        for (usize index = 0; index < pages; ++index)
        {
            const auto frame = index ? frames_->handle_at_locked(first.value().index + index) : first;
            auto* descriptor =
                frame && frames_->exact(frame.value()) ? &frames_->descriptors_[frame.value().index] : nullptr;
            if (!descriptor || descriptor->kind != static_cast<u8>(memory::PageKind::unowned))
            {
                static_cast<void>(frames_->release_contiguous_locked(first.value(), pages, runs_));
                return Status::fault("native frame registry collision");
            }
            // The run is private. A failed reservation releases and resets the entire run.
            descriptor->kind = static_cast<u8>(memory::PageKind::native_object);
        }
        object_count_ += pages;
        record_allocations(pages);
        return first.value().address;
    }

    [[nodiscard]] std::optional<memory::PhysicalFrame> find_user(uptr address) const
    {
        if (!frames_)
        {
            return std::nullopt;
        }
        auto index = frames_->index_of(address);
        if (!index)
        {
            return std::nullopt;
        }
        auto frame = frames_->handle_at(index.value());
        if (!frame || !live(frame.value(), memory::PageKind::native_user))
        {
            return std::nullopt;
        }
        return frame.value();
    }

    Status release_reference_locked(const memory::PhysicalFrame& frame, bool named = false, bool stop_at_file = false)
    {
        smp::check_held(frames_->lock_, "NativePagePool::release_reference_locked");
        auto* descriptor = frames_->exact(frame) ? &frames_->descriptors_[frame.index] : nullptr;
        if (!descriptor || descriptor->kind != static_cast<u8>(memory::PageKind::native_user)
            || !descriptor->references)
        {
            return Status::invalid_argument("native user frame reference is foreign or stale");
        }
        if (stop_at_file && (descriptor->flags & file_flag))
        {
            return Status::unsupported("file alias requires provider retirement");
        }
#if defined(OK_ENABLE_TEST_POINTS)
        if (refuse_all_reference_releases_ || (refuse_reference_releases_ && same_frame(refused_reference_, frame)))
        {
            if (refuse_reference_releases_)
            {
                --refuse_reference_releases_;
            }
            return Status::fault("injected native pool reference release refusal");
        }
#endif
        if (descriptor->references > 1)
        {
            --descriptor->references;
            return Status::success();
        }
        // A retired table can still borrow this page after the last process
        // reference is gone. The pin is independent of the process count.
        if (descriptor->pins)
        {
            descriptor->references = 0;
            descriptor->flags |= pending_flag;
            ++pending_count_;
            if (named)
            {
                descriptor->flags |= mount_flag;
                ++pending_mount_pages_;
            }
            return Status::success();
        }
        // Keep the last reference intact if the allocator rejects its
        // canonical handle, so the failed release remains diagnosable.
        const auto saved = *descriptor;
        if (auto status = frames_->release_locked(frame); !status)
        {
            return status;
        }
        return record_release(saved);
    }

    Status pin_locked(const memory::PhysicalFrame& frame)
    {
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || descriptor->pins == max_count || !descriptor->references
            || (descriptor->flags & pending_flag))
        {
            return Status::fault("invalid native frame quarantine pin");
        }
        if (!descriptor->pins++)
        {
            ++pinned_count_;
        }
        return Status::success();
    }

    Status unpin_locked(const memory::PhysicalFrame& frame)
    {
        auto* descriptor = state(frame, memory::PageKind::native_user);
        if (!descriptor || !descriptor->pins)
        {
            return Status::fault("invalid native frame quarantine release");
        }
#if defined(OK_ENABLE_TEST_POINTS)
        if (refuse_unpins_ && same_frame(refused_unpin_, frame))
        {
            --refuse_unpins_;
            return Status::fault("injected native pool unpin refusal");
        }
#endif
        if (descriptor->pins == 1 && (descriptor->flags & pending_flag) && !descriptor->references)
        {
            return release_frame(frame, *descriptor);
        }
        if (!--descriptor->pins)
        {
            --pinned_count_;
        }
        return Status::success();
    }

    Status release_frame(const memory::PhysicalFrame& frame)
    {
        return release_frame(frame, *frames_->descriptor(frame));
    }

    Status release_frame(const memory::PhysicalFrame& frame, memory::PageDescriptor descriptor, bool restore = false)
    {
        smp::check_held(lock_, "NativePagePool::release_frame");
        if (auto status = restore ? frames_->restore(frame) : frames_->release(frame); !status)
        {
            return status;
        }
        return record_release(descriptor);
    }

    Status record_release(const memory::PageDescriptor& descriptor)
    {
        if (descriptor.kind == static_cast<u8>(memory::PageKind::native_user))
        {
            --user_count_;
        }
        else
        {
            --object_count_;
        }
        if (descriptor.flags & quarantined_flag)
        {
            --quarantined_count_;
        }
        if (descriptor.flags & pending_flag)
        {
            --pending_count_;
        }
        if (descriptor.flags & mount_flag)
        {
            --pending_mount_pages_;
        }
        if (descriptor.pins)
        {
            --pinned_count_;
        }
        ++releases_;
        return Status::success();
    }

    mutable Lock lock_{};
    memory::FrameAllocator* frames_{};
    std::atomic<bool> credit_ready_{};
    memory::ChargeAccount runs_{};
    Source source_{Source::inactive};
#if defined(OK_ENABLE_TEST_POINTS)
    memory::PhysicalFrame refused_reference_{};
    usize refuse_reference_releases_{};
    bool refuse_all_reference_releases_{};
    memory::PhysicalFrame refused_unpin_{};
    usize refuse_unpins_{};
#endif
    usize kernel_reserve_{}, object_limit_{}, user_limit_{}, user_count_{}, object_count_{}, peak_{};
    mutable usize reserved_{}, local_bound_{};
    usize pinned_count_{}, pending_count_{}, pending_mount_pages_{}, quarantined_count_{};
    u64 allocations_{}, releases_{};
};
} // namespace ok::user::native
