#pragma once

#include "ok/user/native_page_pool.hpp"

#include <utility>

namespace ok::user::native
{
// Metadata ownership only. User frames are retired by the native runtime after
// their last backend translation has gone away. Records live in one contiguous
// kernel-object run, followed by one retirement byte per record for the
// runtime's quarantine; exact frame tokens live in a second run. Both runs grow
// by moving, so a directory refuses insertion and growth once a view of it has
// been published to a backend. The user window bounds the record count.
class MappingPages final
{
public:
    using Mapping = arch::execution::PageMapping;
    static constexpr usize capacity = arch::execution::user_window_pages;
    static constexpr usize page_size = NativePagePool::page_size;
    static constexpr usize record_bytes = sizeof(Mapping) + 1;
    static constexpr usize records_per_page = page_size / record_bytes;
    static constexpr usize frames_per_page = page_size / sizeof(memory::PhysicalFrame);
    static_assert(records_per_page && frames_per_page);

    MappingPages() = default;
    MappingPages(const MappingPages&) = delete;
    MappingPages& operator=(const MappingPages&) = delete;

    MappingPages(MappingPages&& other) noexcept
    {
        swap(other);
    }

    MappingPages& operator=(MappingPages&& other) noexcept
    {
        if (this != &other)
        {
            swap(other);
        }
        return *this;
    }

    ~MappingPages()
    {
        // A run the pool refuses to take back stays accounted and diagnosable.
        if (!clear() && pool_)
        {
            if (frames_)
            {
                static_cast<void>(pool_->quarantine_object_run(reinterpret_cast<uptr>(frames_), frame_pages_));
            }
            if (records_)
            {
                static_cast<void>(pool_->quarantine_object_run(reinterpret_cast<uptr>(records_), record_pages_));
            }
        }
    }

    [[nodiscard]] usize size() const
    {
        return size_;
    }

    [[nodiscard]] bool empty() const
    {
        return size_ == 0;
    }

    [[nodiscard]] bool full() const
    {
        return size_ == capacity;
    }

    [[nodiscard]] usize reserved() const
    {
        return reserved_;
    }

    [[nodiscard]] usize record_pages() const
    {
        return record_pages_;
    }

    [[nodiscard]] usize frame_pages() const
    {
        return frame_pages_;
    }

    // How many mappings and other owners hold the page's frame, at least one.
    [[nodiscard]] usize users(const Mapping& page) const
    {
        const auto count = pool_ ? pool_->reference_count(page.physical_address) : 0;
        return count ? count : 1;
    }

    [[nodiscard]] bool exact_frames() const
    {
        return exact_frames_;
    }

    [[nodiscard]] bool published() const
    {
        return published_;
    }

    [[nodiscard]] const memory::PhysicalFrame* frame(usize index) const
    {
        return exact_frames_ && index < size_ ? &frames_[index] : nullptr;
    }

    [[nodiscard]] const memory::PhysicalFrame* frame(const Mapping& mapping) const
    {
        return &mapping >= records_ && &mapping < records_ + size_ ? frame(static_cast<usize>(&mapping - records_))
                                                                   : nullptr;
    }

    Status bind(NativePagePool& pool)
    {
        if (pool_ && pool_ != &pool)
        {
            return Status::invalid_argument("mapping metadata has a different page owner");
        }
        pool_ = &pool;
        return Status::success();
    }

    Status reserve(NativePagePool& pool, usize records, bool exact_frames = false)
    {
        if (auto status = bind(pool); !status)
        {
            return status;
        }
        if (records > capacity)
        {
            return Status::no_memory("native process page capacity exceeded");
        }
        if (exact_frames && !exact_frames_ && size_)
        {
            return Status::invalid_argument("unowned metadata cannot become native frame authority");
        }
        const bool require_frames = exact_frames_ || exact_frames;
        usize target = reserved_;
        if (records > reserved_)
        {
            // Whole pages for each run. With exact tokens the tighter run
            // decides how many records the pages hold.
            const usize wanted = records > reserved_ * 2 ? (records < capacity ? records : capacity)
                                                         : (reserved_ * 2 < capacity ? reserved_ * 2 : capacity);
            auto fitting = [&](usize bytes)
            { return (wanted * bytes + page_size - 1) / page_size * page_size / bytes; };
            target = fitting(record_bytes);
            if (require_frames && fitting(sizeof(memory::PhysicalFrame)) < target)
            {
                target = fitting(sizeof(memory::PhysicalFrame));
            }
            if (target > capacity)
            {
                target = capacity;
            }
        }
        if (!target)
        {
            exact_frames_ = require_frames;
            return Status::success();
        }
        const bool move_records = target != reserved_;
        const bool move_frames = require_frames && (move_records || !frames_);
        if (!move_records && !move_frames)
        {
            exact_frames_ = require_frames;
            return Status::success();
        }
        if (published_)
        {
            return Status::busy("published mapping metadata cannot grow");
        }
        const usize record_pages = (target * record_bytes + page_size - 1) / page_size;
        const usize frame_pages = (target * sizeof(memory::PhysicalFrame) + page_size - 1) / page_size;
        Mapping* records_run = records_;
        memory::PhysicalFrame* frames_run = frames_;
        if (move_records)
        {
            auto run = pool.allocate_object_run(record_pages, page_size, false);
            if (!run)
            {
                return run.status();
            }
            records_run = reinterpret_cast<Mapping*>(run.value());
        }
        if (move_frames)
        {
            auto run = pool.allocate_object_run(frame_pages, page_size, false);
            if (!run)
            {
                if (move_records)
                {
                    static_cast<void>(pool.release_object_run(reinterpret_cast<uptr>(records_run), record_pages));
                }
                return run.status();
            }
            frames_run = reinterpret_cast<memory::PhysicalFrame*>(run.value());
        }
        for (usize index = 0; index < size_; ++index)
        {
            if (move_records)
            {
                records_run[index] = records_[index];
                reinterpret_cast<u8*>(records_run + target)[index] = retirement(index);
            }
            if (move_frames && frames_)
            {
                frames_run[index] = frames_[index];
            }
        }
        const auto previous_records = std::exchange(records_, records_run);
        const auto previous_frames = move_frames ? std::exchange(frames_, frames_run) : nullptr;
        const auto previous_record_pages = std::exchange(record_pages_, record_pages);
        const auto previous_frame_pages = move_frames ? std::exchange(frame_pages_, frame_pages) : 0;
        reserved_ = target;
        exact_frames_ = require_frames;
        Status result{};
        if (move_records && previous_records)
        {
            result = retire_run(reinterpret_cast<uptr>(previous_records), previous_record_pages);
        }
        if (previous_frames)
        {
            if (auto status = retire_run(reinterpret_cast<uptr>(previous_frames), previous_frame_pages);
                !status && result)
            {
                result = status;
            }
        }
        return result;
    }

    Status push_back(Mapping mapping)
    {
        if (exact_frames_)
        {
            return Status::invalid_argument("native mapping requires its exact frame token");
        }
        return insert(mapping, {});
    }

    Status push_back(Mapping mapping, memory::PhysicalFrame frame)
    {
        if (mapping.deferred)
        {
            if (!exact_frames_ || !mapping.reservation() || frame.owner || frame.generation || frame.address
                || frame.index)
            {
                return Status::invalid_argument("invalid deferred page");
            }
            return insert(mapping, {});
        }
        if (!pool_ || !exact_frames_ || !pool_->valid(frame) || frame.address != mapping.physical_address)
        {
            return Status::invalid_argument("native mapping frame token is foreign, stale or unbound");
        }
        return insert(mapping, frame);
    }

    // Appends the records [first, last) of another directory of the same pool
    // with their exact frame tokens. They are ordered and owned there, so
    // nothing is looked up per record.
    Status append(const MappingPages& source, usize first, usize last)
    {
        if (first >= last)
        {
            return Status::success();
        }
        if (!pool_ || source.pool_ != pool_ || source.exact_frames_ != exact_frames_ || last > source.size_)
        {
            return Status::fault("native mapping records have a different page owner");
        }
        if (published_)
        {
            return Status::busy("published mapping metadata cannot gain records");
        }
        if (size_ && records_[size_ - 1].virtual_address >= source.records_[first].virtual_address)
        {
            return Status::invalid_argument("appended native mapping records are out of order");
        }
        if (auto status = reserve(*pool_, size_ + (last - first)); !status)
        {
            return status;
        }
        const Mapping* records = source.records_ + first;
        const usize count = last - first;
        for (usize index = 0; index < count; ++index)
        {
            records_[size_ + index] = records[index];
            reinterpret_cast<u8*>(records_ + reserved_)[size_ + index] = 0;
        }
        for (usize index = 0; exact_frames_ && index < count; ++index)
        {
            frames_[size_ + index] = source.frames_[first + index];
        }
        size_ += count;
        return Status::success();
    }

    // Forgets every record outside [first, last): for a directory that no
    // backend reads any more and whose other pages have another owner.
    void keep(usize first, usize last)
    {
        const usize end = last < size_ ? last : size_;
        usize count = 0;
        for (usize index = first; index < end; ++index, ++count)
        {
            records_[count] = records_[index];
            retirement(count) = retirement(index);
            if (exact_frames_)
            {
                frames_[count] = frames_[index];
            }
        }
        size_ = count;
    }

    // The mm writer excludes refill readers on UP. SMP walkers use the hardware
    // tables, never this directory. Restore the old slice on backend refusal.
    Status splice(
        const arch::execution::AddressSpace& space,
        usize first,
        usize removed,
        const MappingPages& replacement,
        const MappingPages& saved
    )
    {
        const usize inserted = replacement.size();
        if (first > size_ || removed > size_ - first || saved.size() != removed
            || inserted > reserved_ - (size_ - removed) || size_ - removed + inserted == 0 || !exact_frames_
            || (inserted && (!replacement.exact_frames_ || replacement.pool_ != pool_)))
        {
            return Status::no_memory("native slice does not fit");
        }
        auto previous = view();
        const arch::execution::MappingChange change{saved.begin(), first, removed, inserted};
        previous.change = &change;
        overwrite(first, removed, replacement);
        auto status = arch::execution::update_space(space, previous, view());
        if (!status)
        {
            overwrite(first, inserted, saved);
        }
        return status;
    }

    // Reservations own no frame tokens. The bounded caller supplies the
    // added records or the undo log, so this path needs no staging runs.
    Status splice_reservations(
        const arch::execution::AddressSpace& space,
        usize first,
        std::span<const Mapping> removed,
        std::span<const Mapping> inserted
    )
    {
        if (!exact_frames_ || first > size_ || removed.size() > size_ - first
            || inserted.size() > reserved_ - (size_ - removed.size()) || (size_ == removed.size() && inserted.empty()))
        {
            return Status::no_memory("reservation slice does not fit");
        }
        for (usize i = 0; i < removed.size(); ++i)
        {
            if (!records_[first + i].reservation() || !removed[i].reservation()
                || records_[first + i].virtual_address != removed[i].virtual_address)
            {
                return Status::fault("reservation removal lost its record");
            }
        }
        for (const auto& page : inserted)
        {
            if (!page.reservation())
            {
                return Status::fault("invalid reservation");
            }
        }
        auto previous = view();
        const arch::execution::MappingChange change{removed.data(), first, removed.size(), inserted.size()};
        previous.change = &change;
        auto apply = [&](usize replaced, std::span<const Mapping> entries)
        {
            shift_tail(first, replaced, entries.size());
            for (usize i = 0; i < entries.size(); ++i)
            {
                records_[first + i] = entries[i];
                retirement(first + i) = 0;
                frames_[first + i] = {};
            }
        };
        apply(removed.size(), inserted);
        auto status = arch::execution::update_space(space, previous, view());
        if (!status)
        {
            apply(inserted.size(), removed);
        }
        return status;
    }

    // Replace a contiguous slice of equal length. The caller holds mm, has
    // acquired the new tokens and saved the original records for rollback.
    Status publish_slice(
        const arch::execution::AddressSpace& space,
        usize first,
        std::span<const Mapping> old,
        std::span<const memory::PhysicalFrame> tokens
    )
    {
        auto previous = view();
        const arch::execution::MappingChange change{old.data(), first, old.size(), old.size()};
        previous.change = &change;
        auto status = arch::execution::update_space(space, previous, view());
        for (usize i = 0; i < old.size(); ++i)
        {
            if (!status)
            {
                records_[first + i] = old[i];
            }
            else if (!tokens.empty())
            {
                frames_[first + i] = tokens[i];
            }
        }
        return status;
    }

    // The writer already withdrew access and drained every translation user.
    void set_packed(usize index, u32 id)
    {
        auto& page = records_[index];
        page.deferred = Mapping::demand_packed | page.sampled_access;
        page.physical_address = 0;
        page.sampled_access = 0;
        page.block_id = id;
        page.aged = false;
        frames_[index] = {};
    }

    // Copy-on-write keeps the address and swaps the frame or access. The caller then
    // re-synchronizes the live translation with execution::remap.
    Status replace(usize index, Mapping mapping, memory::PhysicalFrame frame)
    {
        if (index >= size_ || !pool_ || !exact_frames_ || !pool_->valid(frame)
            || frame.address != mapping.physical_address || mapping.virtual_address != records_[index].virtual_address)
        {
            return Status::invalid_argument("native mapping replacement is foreign, stale or moved");
        }
        records_[index] = mapping;
        frames_[index] = frame;
        return Status::success();
    }

    [[nodiscard]] Mapping& operator[](usize index)
    {
        return records_[index];
    }

    [[nodiscard]] const Mapping& operator[](usize index) const
    {
        return records_[index];
    }

    [[nodiscard]] Mapping* begin()
    {
        return records_;
    }

    [[nodiscard]] Mapping* end()
    {
        return records_ + size_;
    }

    [[nodiscard]] const Mapping* begin() const
    {
        return records_;
    }

    [[nodiscard]] const Mapping* end() const
    {
        return records_ + size_;
    }

    // Taking a view publishes the directory: until clear(), records keep their
    // addresses and only replace() edits them.
    [[nodiscard]] arch::execution::MappingView view() const
    {
        published_ = true;
        return {records_, size_};
    }

    // Per-record retirement state for the runtime's quarantine; zero for every
    // record a directory gains.
    [[nodiscard]] u8& retirement(usize index)
    {
        return reinterpret_cast<u8*>(records_ + reserved_)[index];
    }

    [[nodiscard]] u8 retirement(usize index) const
    {
        return reinterpret_cast<const u8*>(records_ + reserved_)[index];
    }

    [[nodiscard]] static Result<MappingPages> clone(const MappingPages& source, NativePagePool& pool)
    {
        MappingPages result;
        if (auto status = result.reserve(pool, source.size(), source.exact_frames_); !status)
        {
            return status;
        }
        // A clone may outlive its source. Check generations before copying
        // its authority, including when an address has already been reused.
        for (usize first = 0; source.exact_frames_ && first < source.size();)
        {
            if (source[first].deferred)
            {
                const auto& token = source.frames_[first];
                if (!source[first].reservation() || token.owner || token.address || token.generation || token.index)
                {
                    return Status::fault("invalid reservation in mapping clone");
                }
                ++first;
                continue;
            }
            usize end = first;
            while (end < source.size() && end - first < 64 && !source[end].deferred)
            {
                if (source[end].physical_address != source.frames_[end].address)
                {
                    return Status::fault("mapping frame moved before clone");
                }
                ++end;
            }
            if (auto status = pool.check_user_frames({source.frames_ + first, end - first}); !status)
            {
                return status;
            }
            first = end;
        }
        if (auto status = result.append(source, 0, source.size()); !status)
        {
            return status;
        }
        return result;
    }

    // Metadata release is explicit and reports a failed run retirement. A
    // failed release leaves that run in this owner for a later retry.
    Status clear()
    {
        if (frames_)
        {
            if (auto status = pool_->release_object_run(reinterpret_cast<uptr>(frames_), frame_pages_); !status)
            {
                return status;
            }
            frames_ = nullptr;
            frame_pages_ = 0;
        }
        if (records_)
        {
            if (auto status = pool_->release_object_run(reinterpret_cast<uptr>(records_), record_pages_); !status)
            {
                return status;
            }
            records_ = nullptr;
            record_pages_ = 0;
        }
        size_ = reserved_ = 0;
        pool_ = nullptr;
        exact_frames_ = published_ = false;
        return Status::success();
    }

    void swap(MappingPages& other) noexcept
    {
        using std::swap;
        swap(pool_, other.pool_);
        swap(records_, other.records_);
        swap(frames_, other.frames_);
        swap(size_, other.size_);
        swap(reserved_, other.reserved_);
        swap(record_pages_, other.record_pages_);
        swap(frame_pages_, other.frame_pages_);
        swap(exact_frames_, other.exact_frames_);
        swap(published_, other.published_);
    }

private:
    void shift_tail(usize first, usize removed, usize added)
    {
        const auto tail = size_ - first - removed;
        auto move = [&](usize index)
        {
            const usize to = first + added + index, from = first + removed + index;
            records_[to] = records_[from];
            frames_[to] = frames_[from];
            retirement(to) = retirement(from);
        };
        if (added < removed)
        {
            for (usize i = 0; i < tail; ++i)
            {
                move(i);
            }
        }
        if (added > removed)
        {
            for (usize i = tail; i; --i)
            {
                move(i - 1);
            }
        }
        size_ = size_ - removed + added;
    }

    void overwrite(usize first, usize removed, const MappingPages& source)
    {
        const auto added = source.size();
        shift_tail(first, removed, added);
        for (usize i = 0; i < added; ++i)
        {
            records_[first + i] = source[i];
            frames_[first + i] = source.frames_[i];
            retirement(first + i) = 0;
        }
    }

#if defined(OK_ENABLE_TEST_POINTS)
    friend struct MappingPagesFaultProbe;
#endif
    // ELF segments and stack pages usually arrive in address order.
    static usize insertion_index(const auto& records, usize size, uptr address)
    {
        if (!size || records[size - 1].virtual_address < address)
        {
            return size;
        }
        usize low = 0, high = size;
        while (low < high)
        {
            const usize middle = low + (high - low) / 2;
            if (records[middle].virtual_address < address)
            {
                low = middle + 1;
            }
            else
            {
                high = middle;
            }
        }
        return low;
    }

    Status insert(Mapping mapping, memory::PhysicalFrame frame)
    {
        if (!pool_)
        {
            return Status::not_initialized("mapping metadata has no page owner");
        }
        if (published_)
        {
            return Status::busy("published mapping metadata cannot gain records");
        }
        const usize low = insertion_index(records_, size_, mapping.virtual_address);
        if (low < size_ && records_[low].virtual_address == mapping.virtual_address)
        {
            return Status::already_exists("duplicate native mapping record");
        }
        if (auto status = reserve(*pool_, size_ + 1); !status)
        {
            return status;
        }
        for (usize index = size_; index > low; --index)
        {
            records_[index] = records_[index - 1];
            retirement(index) = retirement(index - 1);
            if (exact_frames_)
            {
                frames_[index] = frames_[index - 1];
            }
        }
        records_[low] = mapping;
        retirement(low) = 0;
        if (exact_frames_)
        {
            frames_[low] = frame;
        }
        ++size_;
        return Status::success();
    }

    Status retire_run(uptr address, usize pages)
    {
        if (auto status = pool_->release_object_run(address, pages); !status)
        {
            static_cast<void>(pool_->quarantine_object_run(address, pages));
            return status;
        }
        return Status::success();
    }

    NativePagePool* pool_{};
    Mapping* records_{};
    memory::PhysicalFrame* frames_{};
    usize size_{}, reserved_{};
    usize record_pages_{}, frame_pages_{};
    bool exact_frames_{};
    mutable bool published_{};
};

// One bit field of a record's retirement byte.
template <typename Value, u8 Mask, u8 Shift>
struct RetirementField
{
    u8* byte;

    operator Value() const
    {
        return static_cast<Value>((*byte & Mask) >> Shift);
    }

    RetirementField& operator=(Value value)
    {
        *byte = static_cast<u8>((*byte & ~Mask) | ((static_cast<u8>(value) << Shift) & Mask));
        return *this;
    }
};
} // namespace ok::user::native
