#pragma once
#include "ok/arch/bytes.hpp"
#include "ok/core/fixed.hpp"
#include "ok/core/lowest_bit.hpp"
#include "ok/fs/attributes.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/lock.hpp"
#include "ok/user/native_page_pool.hpp"
#include "ok/user/native_shared_file_handle.hpp"

#include <atomic>
#include <new>
#include <utility>

namespace ok::user::native
{
// File pages and each alias have distinct pool references; allocator
// generations remain authoritative throughout retirement. The file table
// and each file's index draw from the pool's kernel-object reserve.
//
// Locking: shared_files covers the file table and published entries; the
// page pool nests inside. A sizing owner alone can extend the index beyond
// EOF. Writes, resizes and seals wait for it. Readers and mappings can use
// the old extent until the size and index root are published together.
//
// Sizes are bytes (Linux memfd): a file indexes ceil(size / page) slots. It may
// be resized any number of times unless sealed, by ftruncate or by a write past
// its end. Shrink refuses aliases and pins. The named mount revokes affected
// mappings before requesting a shrink. A memfd simply returns busy.
class SharedMemoryFiles final : private NonCopyable
{
    using Lock = smp::FineLock<smp::LockRank::shared_files>;
#if defined(OK_HOSTED_SHARED_FILE_TEST)
    using Guard = SharedFileWork::Guard;
#else
    using Guard = Lock::Guard;
#endif
    struct File;
    struct Index;

    // Runs `work` under the lock on the live file (null if it is gone), once no
    // resize of it is in flight. Reads can still use the old extent while staging.
    template <typename Work>
    static auto settled(auto& store, SharedFileHandle handle, Work work, bool reading = false)
    {
        auto busy = [reading](const File* file) { return file && (reading ? file->writing : file->sizing); };
        for (;;)
        {
            {
                const Guard guard(store.lock_);
                auto* file = store.live(handle);
                if (!busy(file))
                {
                    return work(file);
                }
            }
            const smp::SpinningScope spinning;
            smp::detail::gate_wait(
                [&]
                {
                    const Guard guard(store.lock_);
                    return busy(store.live(handle));
                }
            );
        }
    }

public:
    static constexpr usize max_files = usize{1} << 16;
    static constexpr usize page_size = NativePagePool::page_size;
    static constexpr u32 seal_seal = 1, seal_shrink = 2, seal_grow = 4, seal_write = 8, seal_future_write = 16;
    static constexpr u32 supported_seals = seal_seal | seal_shrink | seal_grow | seal_write;

    class Reservation final
    {
    public:
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        Reservation& operator=(Reservation&&) = delete;

        Reservation(Reservation&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , handle_(other.handle_)
        {
        }

        ~Reservation()
        {
            cancel();
        }

        [[nodiscard]] SharedFileHandle handle() const
        {
            return handle_;
        }

        [[nodiscard]] Result<SharedFileHandle> publish(bool named = false)
        {
            if (!owner_)
            {
                return Status::bad_descriptor("shared file reservation completed");
            }
            const Guard guard(owner_->lock_);
            auto* file = owner_->reserved(handle_);
            if (!file)
            {
                return Status::bad_descriptor("shared file reservation is stale");
            }
            file->state = State::live;
            file->description = true;
            file->named = named;
            file->seals = named ? seal_seal : 0;
            owner_ = nullptr;
            return handle_;
        }

        void cancel()
        {
            if (!owner_)
            {
                return;
            }
            const Guard guard(owner_->lock_);
            if (auto* file = owner_->reserved(handle_))
            {
                owner_->free_slot(*file);
                owner_->trim_files();
            }
            owner_ = nullptr;
        }

    private:
        friend class SharedMemoryFiles;

        Reservation(SharedMemoryFiles& owner, SharedFileHandle handle)
            : owner_(&owner)
            , handle_(handle)
        {
        }

        SharedMemoryFiles* owner_{};
        SharedFileHandle handle_{};
    };

    struct FileInfo
    {
        usize size{}, pages{}, aliases{};
        u32 seals{};
        bool description{};
        u32 uid{}, gid{};
        u64 inode{};
        bool named{};
        usize allocated{};
    };

    struct LedgerInfo
    {
        usize files{}, aliases{}, retiring_files{}, retained_frames{}, reserved_cells{};
        Status first_cleanup_failure{};
    };

    Status bind(NativePagePool& pool)
    {
        const Guard guard(lock_);
        if (pool_ && pool_ != &pool)
        {
            return Status::busy("shared file page owner cannot change");
        }
        if (pool.source() == NativePagePool::Source::inactive)
        {
            return Status::not_initialized("shared file page owner is inactive");
        }
        pool_ = &pool;
        return {};
    }

    [[nodiscard]] bool ready() const
    {
        return pool_ && pool_->source() != NativePagePool::Source::inactive;
    }

    [[nodiscard]] Result<Reservation> reserve(std::string_view name, u32 uid = 0, u32 gid = 0, bool named = false)
    {
        const Guard guard(lock_);
        auto result = reserve_locked(name, uid, gid, named);
        if (!result)
        {
            return result.status();
        }
        return Reservation{*this, result.value()};
    }

private:
    Result<SharedFileHandle> reserve_locked(std::string_view name, u32 uid, u32 gid, bool named)
    {
        if (!pool_)
        {
            return Status::not_initialized("shared file page owner is unavailable");
        }
        if (name.size() > (named ? 255u : 249u))
        {
            return Status::name_too_long("shared file name exceeds bound");
        }
        // A lone named file need not allocate a table on every create/unlink.
        if (!file_capacity_ && named)
        {
            files_ = &first_;
            file_capacity_ = 1;
        }
        const usize index = free_ == no_file ? unused_ : free_;
        if (index == file_capacity_)
        {
            if (file_capacity_ >= max_files)
            {
                return Status::system_file_limit("shared file object table is full");
            }
            if (auto status = grow(files_, file_capacity_, file_pages_, file_capacity_ + 1, max_files); !status)
            {
                return status;
            }
        }
        if (next_generation_ == ~u64{0})
        {
            trim_files();
            return Status::overflow("shared file generation sequence exhausted");
        }
        auto& file = files_[index];
        auto inode = inode_sequence_.next();
        if (!inode)
        {
            trim_files();
            return inode.status();
        }
        if (free_ == no_file)
        {
            ++unused_;
        }
        else
        {
            free_ = file.next_free;
        }
        ++occupied_;
        static_cast<void>(file.name.assign(name));
        file.state = State::reserved;
        file.uid = uid;
        file.gid = gid;
        file.inode = inode.value();
        file.generation = next_generation_++;
        const SharedFileHandle handle{
            static_cast<u64>(reinterpret_cast<uptr>(this)),
            file.generation,
            static_cast<u16>(index)
        };
        return handle;
    }

    Result<SharedFileHandle> create_named(std::string_view name, u32 uid, u32 gid)
    {
        const Guard guard(lock_);
        auto handle = reserve_locked(name, uid, gid, true);
        if (handle)
        {
            auto& file = files_[handle.value().slot];
            file.state = State::live;
            file.named = file.description = true;
            file.seals = seal_seal;
        }
        return handle;
    }

public:
    [[nodiscard]] bool valid(SharedFileHandle handle) const
    {
        const Guard guard(lock_);
        return live(handle) != nullptr;
    }

    [[nodiscard]] Status describe(SharedFileHandle handle, FixedString<256>& name, u64& inode) const
    {
        const Guard guard(lock_);
        const auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file retired");
        }
        name = file->name;
        inode = file->inode;
        return {};
    }

    [[nodiscard]] Result<FileInfo> info(SharedFileHandle handle) const
    {
        const Guard guard(lock_);
        const auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file handle is foreign or stale");
        }
        return FileInfo{
            file->size,
            file->pages,
            file->aliases,
            file->seals,
            file->description,
            file->uid,
            file->gid,
            file->inode,
            file->named,
            file->pages - file->holes
        };
    }

    [[nodiscard]] ShmStorage storage()
    {
        return {
            this,
            [](SharedMemoryFiles& files, std::string_view name, u32 uid, u32 gid) -> Result<SharedFileHandle>
            { return files.create_named(name, uid, gid); },
            [](SharedMemoryFiles& files, SharedFileHandle handle) { return files.release_description(handle); },
            [](SharedMemoryFiles& files, SharedFileHandle handle)
            {
                auto info = files.info(handle);
                return info ? ShmStorage::Extent{info.value().size, info.value().allocated} : ShmStorage::Extent{};
            },
            [](SharedMemoryFiles& files) { return files.mount_usage(); },
            [](SharedMemoryFiles& files, SharedFileHandle handle, usize offset, std::span<std::byte> out)
            { return files.read(handle, offset, out); },
            [](SharedMemoryFiles& files, SharedFileHandle handle, usize offset, std::span<const std::byte> data)
            {
                auto written = files.write(handle, offset, data);
                return written ? Status{} : written.status();
            },
            [](SharedMemoryFiles& files, SharedFileHandle handle, std::span<const std::byte> data)
            {
                auto appended = files.append(handle, data);
                return appended ? Result<usize>{appended.value().offset} : Result<usize>{appended.status()};
            },
            [](SharedMemoryFiles& files, SharedFileHandle handle, usize size) { return files.resize(handle, size); },
            [](SharedMemoryFiles& files) -> void*
            { return sched::acquire_file_page<std::array<std::byte, page_size>>(files.pool_); },
            [](SharedMemoryFiles& files, void* page)
            { sched::release_file_page(files.pool_, static_cast<std::array<std::byte, page_size>*>(page)); }
        };
    }

    [[nodiscard]] ShmStorage::Usage mount_usage() const
    {
        const Guard guard(lock_);
        return pool_ ? ShmStorage::Usage{pool_->total_count() / 2, charged_pages()} : ShmStorage::Usage{};
    }

    [[nodiscard]] Status check_shrink_pins(SharedFileHandle handle, usize first) const
    {
        const Guard guard(lock_);
        const auto* file = live(handle);
        return file ? check_pins(*file, first) : Status::bad_descriptor("shared file handle is foreign or stale");
    }

    // A mapping record keeps its slot live even for a private snapshot or
    // a revoked translation. Its frame reference retires separately.
    Status retain_mapping(SharedFileHandle handle, usize pages)
    {
        const Guard guard(lock_);
        auto* file = live(handle);
        if (!file || !file->named)
        {
            return Status::bad_descriptor("named mapping lost its file");
        }
        if (pages > ~usize{0} - file->mappings)
        {
            return Status::overflow("named mapping count exhausted");
        }
        file->mappings += pages;
        return {};
    }

    [[nodiscard]] SharedFileHandle mapped_file(u16 slot) const
    {
        const Guard guard(lock_);
        if (slot >= file_capacity_ || !files_[slot].mappings)
        {
            return {};
        }
        return {static_cast<u64>(reinterpret_cast<uptr>(this)), files_[slot].generation, slot};
    }

    Status release_mapping(u16 slot, usize pages = 1)
    {
        const Guard guard(lock_);
        if (slot >= file_capacity_ || !pages || pages > files_[slot].mappings)
        {
            return Status::bad_descriptor("named mapping has no file reference");
        }
        auto& file = files_[slot];
        file.mappings -= pages;
        if (file.mappings || file.aliases || file.description)
        {
            return {};
        }
        const auto retired = retire(file);
        trim_files();
        return retired;
    }

    Status add_seals(SharedFileHandle handle, u32 seals)
    {
        if (seals & ~supported_seals)
        {
            return Status::unsupported("native seal is not admitted");
        }
        return add_linux_seals(handle, seals);
    }

    Status add_linux_seals(SharedFileHandle handle, u32 seals)
    {
        return settled(
            *this,
            handle,
            [&](File* file) -> Status
            {
                if (!file)
                {
                    return Status::bad_descriptor("shared file handle is foreign or stale");
                }
                if (seals & ~(supported_seals | seal_future_write))
                {
                    return Status::unsupported("shared file seal is not admitted");
                }
                if (file->seals & seal_seal)
                {
                    return Status::permission("shared file seals are final");
                }
                // Every pre-WRITE alias was admitted through an O_RDWR description and
                // can regain write permission, including current READ/NONE mappings.
                // Alias discharge can precede table retirement once exact-frame pins
                // are complete; those independent holds must also retire first.
                // An existing WRITE bit is idempotent with sealed read-only aliases.
                if ((seals & seal_write) && !(file->seals & seal_write))
                {
                    if (file->aliases)
                    {
                        return Status::busy("shared file write seal requires complete alias retirement");
                    }
                    for (usize index = 0; index < file->pages; ++index)
                    {
                        if (file->holes && hole(file->frames[index]))
                        {
                            continue;
                        }
                        auto pins = pool_->pin_count(file->frames[index]);
                        if (!pins)
                        {
                            return pins.status();
                        }
                        if (pins.value())
                        {
                            return Status::busy("shared file write seal requires exact-frame pin retirement");
                        }
                    }
                }
                // All refusal predicates precede this single combined-mask publication.
                file->seals |= seals;
                return {};
            }
        );
    }

    [[nodiscard]] Status check_write(SharedFileHandle handle, usize count) const
    {
        const Guard guard(lock_);
        return check_write_locked(handle, count);
    }

    [[nodiscard]] Status check_mapping_write(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        const auto location = locate(frame);
        if (location.file == no_file)
        {
            return Status::bad_descriptor("shared mapping lost its canonical file owner");
        }
        if (files_[location.file].seals & seal_write)
        {
            return Status::denied("shared file mapping cannot gain write permission");
        }
        return {};
    }

    // A segment owns the promises, independently of its attachment count.
    // The caller holds the unpublished file's only description.
    Status initialize_segment(SharedFileHandle handle, usize pages)
    {
        const Guard guard(lock_);
        auto* file = live(handle);
        if (!file || file->named || file->size || !pages || pages > ~usize{} / page_size)
        {
            return Status::invalid_argument("invalid shared segment");
        }
        if (auto status = pool_->reserve_user(pages); !status)
        {
            return status;
        }
        for (usize i = 0; i < pages; ++i)
        {
            Status status{};
            if (i % leaf_pages == 0)
            {
                status = file->frames.extend(*pool_);
            }
#if defined(OK_ENABLE_TEST_POINTS)
            if (i == refuse_allocation_after_)
            {
                status = Status::no_memory("injected segment reservation refusal");
            }
#endif
            if (!status)
            {
                const auto cancelled = pool_->cancel_user(pages);
                const auto trimmed = file->frames.trim(*pool_, 0);
                return !cancelled ? cancelled : !trimmed ? trimmed : status;
            }
            file->frames[i] = {.generation = hole_marker};
        }
        file->segment = true;
        file->pages = file->holes = pages;
        file->size = pages * page_size;
        return {};
    }

    Status initialize_size(SharedFileHandle handle, usize size)
    {
        return resize(handle, size);
    }

    Status punch(SharedFileHandle handle, usize start, usize end)
    {
        return settled(
            *this,
            handle,
            [&](File* file) -> Status
            {
                if (auto allowed = check_write_locked(handle, end - start); !allowed)
                {
                    return allowed;
                }
                if (file->segment)
                {
                    return Status::denied("cannot punch a System V segment");
                }
                // Aliases and pins keep their canonical frame and see zeros in place.
                if (end > file->size)
                {
                    end = file->size;
                }
                if (start >= end)
                {
                    return {};
                }
                if (auto valid = check_frames(file->frames, start, end - start); !valid)
                {
                    return valid;
                }
                while (start < end)
                {
                    const usize offset = start % page_size;
                    const usize n = end - start < page_size - offset ? end - start : page_size - offset;
                    const usize page = start / page_size;
                    auto& frame = file->frames[page];
                    if (!hole(frame))
                    {
                        if (n == page_size && !file->frames.aliases(page) && pool_->discard_file_page(frame))
                        {
                            frame = {.generation = hole_marker};
                            ++file->holes;
                            mount_pages_ -= file->named;
                        }
                        else
                        {
                            bulk::zero_shared(reinterpret_cast<std::byte*>(frame.address) + offset, n);
                        }
                    }
                    start += n;
                }
                return {};
            }
        );
    }

    Status allocate_to(SharedFileHandle handle, usize end, bool keep, usize start = 0)
    {
        return change_size(
            handle,
            [=](const File& file) -> Result<usize>
            {
                if ((file.seals & (seal_write | seal_future_write))
                    || (!keep && end > file.size && (file.seals & seal_grow)))
                {
                    return Status::permission("shared file is sealed");
                }
                if (keep && end > file.pages * page_size)
                {
                    return Status::unsupported("no reservation beyond shared pages");
                }
                return keep || end < file.size ? file.size : end;
            },
            {},
            {},
            start,
            end
        );
    }

    // ftruncate: grows with zeroed pages, shrinks by releasing pages nobody
    // maps (busy otherwise) and zeroing the cut part of the last page.
    Status resize(SharedFileHandle handle, usize size)
    {
        return change_size(
            handle,
            [size](const File& file) -> Result<usize>
            {
                if ((size < file.size && (file.seals & seal_shrink)) || (size > file.size && (file.seals & seal_grow)))
                {
                    return Status::permission("shared file size is sealed");
                }
                return size;
            },
            {},
            {}
        );
    }

    [[nodiscard]] Result<memory::PhysicalFrame> page(SharedFileHandle handle, usize index, usize* resident = nullptr)
    {
        const Guard guard(lock_);
        auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file handle is foreign or stale");
        }
        if (index >= file->pages)
        {
            return Status::invalid_argument("shared file mapping is beyond EOF");
        }
        if (file->holes && hole(file->frames[index]))
        {
            if (file->segment)
            {
                auto fresh = pool_->commit_user();
                if (!fresh)
                {
                    return fresh.status();
                }
                if (auto marked = pool_->mark_file(fresh.value(), handle.slot, index); !marked)
                {
                    const auto undone = pool_->undo_commit(fresh.value());
                    return undone ? marked : undone;
                }
                zero_new(reinterpret_cast<std::byte*>(fresh.value().address), page_size);
                file->frames[index] = fresh.value();
                --file->holes;
            }
            else if (auto status = fill_holes(*file, handle, index * page_size, (index + 1) * page_size); !status)
            {
                return status;
            }
        }
        if (!valid_frame(file->frames[index]))
        {
            return Status::fault("shared file lost its canonical page");
        }
        if (resident)
        {
            *resident = file->pages - file->holes;
        }
        return file->frames[index];
    }

    [[nodiscard]] bool owns(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        return locate(frame).file != no_file;
    }

    // The file and page index whose canonical frame `frame` is (mremap).
    struct FilePage
    {
        SharedFileHandle handle{};
        usize page{}, size{};
    };

    [[nodiscard]] Result<FilePage> file_page(const memory::PhysicalFrame& frame) const
    {
        const Guard guard(lock_);
        const auto location = locate(frame);
        if (location.file == no_file)
        {
            return Status::not_found("frame is no shared file page");
        }
        const auto& file = files_[location.file];
        return FilePage{
            {static_cast<u64>(reinterpret_cast<uptr>(this)), file.generation, static_cast<u16>(location.file)},
            location.page,
            file.size
        };
    }

    Status retain_alias(const memory::PhysicalFrame& frame)
    {
        const Guard guard(lock_);
        const auto location = locate(frame);
        if (location.file == no_file)
        {
            return Status::bad_descriptor("shared alias has no canonical file owner");
        }
        auto& file = files_[location.file];
        if (file.aliases == ~usize{0} || file.frames.aliases(location.page) == 65534)
        {
            return Status::overflow("shared file alias references are exhausted");
        }
        if (auto status = pool_->retain_shared(frame); !status)
        {
            return status;
        }
        ++file.aliases;
        ++file.frames.aliases(location.page);
        return {};
    }

    Status release_alias(const memory::PhysicalFrame& frame)
    {
        bool consumed{};
        return release_alias(frame, consumed);
    }

    // Retiring canonical base pages can fail after the alias was discharged.
    // Callers retaining a retry ledger must distinguish these two outcomes.
    Status release_alias(const memory::PhysicalFrame& frame, bool& consumed)
    {
        const Guard guard(lock_);
        consumed = false;
        const auto location = locate(frame);
        if (location.file == no_file)
        {
            return Status::bad_descriptor("shared alias has no canonical file owner");
        }
        auto& file = files_[location.file];
        if (!file.aliases || !file.frames.aliases(location.page))
        {
            return Status::bad_descriptor("shared file page has no alias reference");
        }
        if (auto status = pool_->release_reference(frame); !status)
        {
            return status;
        }
        --file.aliases;
        --file.frames.aliases(location.page);
        consumed = true;
        if (file.mappings || file.aliases || file.description)
        {
            return {};
        }
        const auto retired = retire(file);
        trim_files();
        return retired;
    }

    Status release_description(SharedFileHandle handle)
    {
        const Guard guard(lock_);
        auto* file = live(handle);
        if (!file || !file->description)
        {
            return Status::bad_descriptor("shared file provider hold is stale");
        }
        file->description = false;
        if (file->aliases || file->mappings)
        {
            return {};
        }
        const auto retired = retire(*file);
        trim_files();
        return retired;
    }

    [[nodiscard]] Result<usize> read(SharedFileHandle handle, usize offset, std::span<std::byte> output) const
    {
        return settled(
            *this,
            handle,
            [&](const File* file) -> Result<usize>
            {
                if (!file)
                {
                    return Status::bad_descriptor("shared file handle is foreign or stale");
                }
                const usize count = offset < file->size
                                        ? (output.size() < file->size - offset ? output.size() : file->size - offset)
                                        : 0;
                if (count && !file->holes && count <= range_limit)
                {
                    if (auto status = transfer<false>(*file, offset, output.first(count)); !status)
                    {
                        return status;
                    }
                    return count;
                }
                // Validate the full range before changing any destination byte.
                if (count)
                {
                    for (usize index = offset / page_size; index <= (offset + count - 1) / page_size; ++index)
                    {
                        const auto& frame = file->frames[index];
                        if (!hole(frame) && !valid_frame(frame))
                        {
                            return Status::fault("shared file read lost its canonical page");
                        }
                    }
                }
                for (usize done = 0; done < count;)
                {
                    const auto& frame = file->frames[(offset + done) / page_size];
                    const auto* bytes = reinterpret_cast<const std::byte*>(frame.address);
                    const usize within = (offset + done) % page_size;
                    const usize length = count - done < page_size - within ? count - done : page_size - within;
                    // settled excludes file writes. A mapped writer may still change
                    // bytes, so sample aligned words without widening either edge.
                    if (hole(frame))
                    {
                        bulk::fill(output.data() + done, 0, length);
                    }
                    else
                    {
                        bulk::read_shared(output.data() + done, bytes + within, length);
                    }
                    done += length;
                }
                return count;
            },
            true
        );
    }

    // A write past the end grows the file, with zeros between (Linux
    // shmem_write_begin); one that a size seal stops at a page keeps the pages
    // before it. All the pages or none: a quota refusal writes nothing.
    [[nodiscard]] Result<usize> write(SharedFileHandle handle, usize offset, std::span<const std::byte> input)
    {
        auto appended = write_at(handle, input, [offset](const File&) { return offset; }, ~usize{0});
        return appended ? Result<usize>{appended.value().count} : Result<usize>{appended.status()};
    }

    // O_APPEND: the end of the file and the write there are one step. An
    // extent past `limit` is refused.
    struct Appended
    {
        usize offset{}, count{};
    };

    [[nodiscard]] Result<Appended> append(
        SharedFileHandle handle,
        std::span<const std::byte> input,
        usize limit = ~usize{0}
    )
    {
        return write_at(handle, input, [](const File& file) { return file.size; }, limit);
    }

    [[nodiscard]] bool retirement_pending() const
    {
        return pending_files_.load(std::memory_order_acquire) != 0;
    }

    Status retry_retirement()
    {
        const Guard guard(lock_);
        if (!retirement_pending())
        {
            return {};
        }
        Status result{};
        for (usize index = 0; index < file_capacity_; ++index)
        {
#if defined(OK_HOSTED_SHARED_FILE_TEST)
            ++SharedFileWork::scans;
#endif
            auto& file = files_[index];
            if (file.state == State::live && file.pending_end)
            {
                if (auto status = release_tail(file); !status && result)
                {
                    result = status;
                }
            }
            if (file.state == State::retiring)
            {
                if (auto status = retire(file); !status && result)
                {
                    result = status;
                }
            }
        }
        trim_files();
        return result;
    }

    [[nodiscard]] LedgerInfo ledger() const
    {
        const Guard guard(lock_);
        LedgerInfo result{};
        result.first_cleanup_failure = first_cleanup_failure_;
        result.reserved_cells = reserved_cells_;
        result.retained_frames = retained_frames_;
        for (usize index = 0; index < file_capacity_; ++index)
        {
            const auto& file = files_[index];
            result.files += file.state != State::free;
            result.retiring_files += file.state == State::retiring;
            result.aliases += file.aliases;
        }
        return result;
    }

    [[nodiscard]] usize ledger_capacity() const
    {
        const Guard guard(lock_);
        return retained_frames_ + reserved_cells_;
    }

    // A diagnostic view of refused rollback releases, valid until the ledger changes.
    [[nodiscard]] const memory::PhysicalFrame* retained_frame(usize index) const
    {
        const Guard guard(lock_);
        for (usize slot = 0; slot < file_capacity_; ++slot)
        {
            const auto& file = files_[slot];
            if (index >= file.retained)
            {
                index -= file.retained;
                continue;
            }
            for (usize page = file.pages; page < file.pending_end; ++page)
            {
                if (file.frames[page].owner)
                {
                    if (!index)
                    {
                        return &file.frames[page];
                    }
                    --index;
                }
            }
        }
        return nullptr;
    }

private:
    [[nodiscard]] usize charged_pages() const
    {
        return mount_pages_ + pool_->pending_mount_pages();
    }

    // A shared mapping can dirty the rest of the old partial page past EOF.
    static void clear_extension(File& file, usize size, const Appended& write)
    {
        if (write.count && write.offset < size)
        {
            size = write.offset;
        }
        if (!file.named || size <= file.size || !(file.size % page_size) || hole(file.frames[file.pages - 1]))
        {
            return;
        }
        auto* bytes = reinterpret_cast<std::byte*>(file.frames[file.pages - 1].address);
        const usize end = size < file.pages * page_size ? size % page_size : page_size;
        bulk::zero_shared(bytes + file.size % page_size, end - file.size % page_size);
    }

    static constexpr usize range_limit = 65536;

    template <bool writing, typename Bytes>
    Status transfer(const File& file, usize offset, Bytes buffer) const
    {
        const usize count = (offset % page_size + buffer.size() + page_size - 1) / page_size;
        const auto copy = [&](std::span<const memory::PhysicalFrame> frames) -> Status
        {
            auto checked = pool_->file_range(frames);
            if (!checked)
            {
                return checked.status();
            }
            const bool exclusive = checked.value() && !file.aliases && !file.mappings;
            usize within = offset % page_size;
            for (usize i = 0; i < count;)
            {
                const auto first = frames[i++].address;
                usize length = page_size;
                while (i < count && frames[i].address == first + length)
                {
                    ++i;
                    length += page_size;
                }
                auto* memory = reinterpret_cast<std::byte*>(first + within);
                const auto n = length - within < buffer.size() ? length - within : buffer.size();
                if constexpr (writing)
                {
                    if (exclusive)
                    {
#if defined(OK_HOSTED_SHARED_FILE_TEST)
                        ++SharedFileWork::private_copies;
#endif
                        bulk::copy(memory, buffer.data(), n);
                    }
                    else
                    {
                        bulk::write_shared(memory, buffer.data(), n);
                    }
                }
                else
                {
                    if (exclusive)
                    {
                        bulk::copy(buffer.data(), memory, n);
                    }
                    else
                    {
                        bulk::read_shared(buffer.data(), memory, n);
                    }
                }
                buffer = buffer.subspan(n);
                within = 0;
            }
            return {};
        };
        if (count == 1)
        {
            return copy({&file.frames[offset / page_size], 1});
        }
        std::array<memory::PhysicalFrame, 1 + range_limit / page_size> frames;
        for (usize i = 0; i < count; ++i)
        {
            frames[i] = file.frames[offset / page_size + i];
        }
        return copy({frames.data(), count});
    }

    static void zero_new(std::byte* bytes, usize length)
    {
#if defined(OK_HOSTED_SHARED_FILE_TEST)
        SharedFileWork::cleared += length;
#endif
        bulk::fill(bytes, 0, length);
    }

    static void copy_write(const Index& index, usize offset, std::span<const std::byte> input)
    {
        while (!input.empty())
        {
            const usize start = offset % page_size;
            const usize amount = input.size() < page_size - start ? input.size() : page_size - start;
            auto* bytes = reinterpret_cast<std::byte*>(index[offset / page_size].address);
            bulk::write_shared(bytes + start, input.data(), amount);
            offset += amount;
            input = input.subspan(amount);
        }
    }

    Status check_frames(const Index& index, usize offset, usize count) const
    {
        if (count)
        {
            for (usize page = offset / page_size; page <= (offset + count - 1) / page_size; ++page)
            {
                const auto& frame = index[page];
                if (!hole(frame) && !valid_frame(frame))
                {
                    return Status::fault("shared file write lost its canonical page");
                }
            }
        }
        return {};
    }

    // A missing canonical frame is a fault unless a punch explicitly marked it.
    static constexpr u64 hole_marker = ~u64{0};

    static bool hole(const memory::PhysicalFrame& frame)
    {
        return !frame.owner && frame.generation == hole_marker;
    }

    Status fill_holes(File& file, SharedFileHandle handle, usize start, usize end)
    {
        if (!file.holes || start >= end)
        {
            return {};
        }
        const usize first = start / page_size;
        usize page = first;
        Status status{};
        // 65535 is outside the alias counter's range. Only this lock holder
        // sees the provisional pages until the entire reservation succeeds.
        constexpr u16 staged = 65535;
        for (; page < file.pages && page <= (end - 1) / page_size; ++page)
        {
            auto& frame = file.frames[page];
            if (!hole(frame))
            {
                continue;
            }
            if (file.named && charged_pages() >= pool_->total_count() / 2)
            {
                status = Status::no_space("shared memory mount is full");
                break;
            }
            auto fresh = pool_->allocate_frame();
            if (!fresh)
            {
                status = fresh.status();
                break;
            }
            if (auto marked = pool_->mark_file(fresh.value(), handle.slot, page); !marked)
            {
                static_cast<void>(pool_->release_reference(fresh.value()));
                status = marked;
                break;
            }
            frame = fresh.value();
            zero_new(reinterpret_cast<std::byte*>(frame.address), page_size);
            file.frames.aliases(page) = staged;
            --file.holes;
            mount_pages_ += file.named;
        }
        for (usize i = first; i < page; ++i)
        {
            auto& aliases = file.frames.aliases(i);
            if (aliases != staged)
            {
                continue;
            }
            aliases = 0;
            if (!status && pool_->discard_file_page(file.frames[i]))
            {
                file.frames[i] = {.generation = hole_marker};
                ++file.holes;
                mount_pages_ -= file.named;
            }
        }
        return status;
    }

    // The plan fixes both the append position and the extent under one hold.
    template <typename Plan>
    Status change_size(
        SharedFileHandle handle,
        Plan plan,
        const Appended& write,
        std::span<const std::byte> input,
        usize start = 0,
        usize end = 0
    )
    {
        usize count{}, base{};
        usize size{};
        bool sparse{};
        auto reserved = settled(
            *this,
            handle,
            [&](File* file) -> Result<Index>
            {
                if (!file)
                {
                    return Status::bad_descriptor("shared file handle is foreign or stale");
                }
                if (file->segment)
                {
                    return Status::denied("System V segments have a fixed extent");
                }
                if (file->pending_end)
                {
                    if (auto status = release_tail(*file); !status)
                    {
                        return status;
                    }
                }
                auto planned = plan(*file);
                if (!planned)
                {
                    return planned.status();
                }
                size = planned.value();
                if (size > ~usize{0} - (page_size - 1))
                {
                    return Status::overflow("shared file size overflows its pages");
                }
                const usize pages = (size + page_size - 1) / page_size;
                if (write.count)
                {
                    start = write.offset;
                    end = start + write.count;
                }
                if (pages <= file->pages && file->holes)
                {
                    if (auto status = fill_holes(*file, handle, start, end); !status)
                    {
                        return status;
                    }
                }
                if (write.count && size == file->size && write.count <= range_limit)
                {
                    if (auto status = transfer<true>(*file, write.offset, input.first(write.count)); !status)
                    {
                        return status;
                    }
                    return Status::already_exists();
                }
                const bool long_write = write.count > page_size;
                if (pages < file->pages || (pages == file->pages && !long_write))
                {
                    if (auto status = check_frames(file->frames, write.offset, write.count); !status)
                    {
                        return status;
                    }
                    if (size > file->size)
                    {
                        clear_extension(*file, size, write);
                        file->size = size;
                    }
                    else if (size < file->size)
                    {
                        if (auto status = shrink(*file, size, pages); !status)
                        {
                            return status;
                        }
                    }
                    copy_write(file->frames, write.offset, input.first(write.count));
                    return Status::already_exists();
                }
                if (file->named && pages - file->pages > pool_->total_count() / 2 - charged_pages())
                {
                    return Status::no_space("shared memory mount is full");
                }
                // A file can never hold more pages than the pool lets users own.
                if (pages > pool_->user_capacity_count())
                {
                    return Status::no_memory("shared file size exceeds the user page quota");
                }
                sparse = file->holes != 0;
                base = file->pages;
                count = pages;
                if (file->named)
                {
                    mount_pages_ += count - base;
                }
                reserved_cells_ += count - base;
                file->sizing = true;
                return file->frames;
            }
        );
        if (!reserved)
        {
            return reserved.status().code() == StatusCode::already_exists ? Status{} : reserved.status();
        }

        // The file table can move. Only the index pages stay put while sizing.
        auto& index = reserved.value();
        usize acquired = base;
        Status status{};
        while (acquired < count)
        {
            if (acquired % leaf_pages == 0)
            {
                if (auto extended = index.extend(*pool_); !extended)
                {
                    status = extended;
                    break;
                }
            }
#if defined(OK_ENABLE_TEST_POINTS)
            if (acquired == refuse_allocation_after_)
            {
                status = Status::no_memory("injected shared file allocation refusal");
                break;
            }
#endif
            auto allocated = pool_->allocate_frame();
            if (!allocated)
            {
                status = allocated.status();
                break;
            }
            const auto frame = allocated.value();
            index[acquired] = frame;
            status = pool_->mark_file(frame, handle.slot, acquired++);
            if (!status)
            {
                break;
            }
            // The staged page is private until publish. Initialize each byte once.
            auto* bytes = reinterpret_cast<std::byte*>(frame.address);
            const usize start = (acquired - 1) * page_size;
            const usize begin = write.offset > start ? write.offset - start : 0;
            const usize end = write.offset + write.count;
            if (begin >= page_size || end <= start || !write.count)
            {
                zero_new(bytes, page_size);
            }
            else
            {
                const usize stop = end > start + page_size ? page_size : end - start;
                zero_new(bytes, begin);
                bulk::copy(bytes + begin, input.data() + (start + begin - write.offset), stop - begin);
                zero_new(bytes + stop, page_size - stop);
            }
        }
#if defined(OK_HOSTED_SHARED_FILE_TEST)
        if (auto staged = std::exchange(SharedFileWork::staged, nullptr))
        {
            staged();
        }
#endif
        const usize overlap = write.offset < base * page_size ? base * page_size - write.offset : 0;
        const usize prefix = write.count < overlap ? write.count : overlap;
        if (status && !sparse)
        {
            status = check_frames(index, write.offset, prefix);
        }
        if (status)
        {
            const Guard guard(lock_);
            auto& file = files_[handle.slot];
            if (!file.owned())
            {
                status = Status::bad_descriptor("shared file retired while sized");
            }
            else if (auto checked = sparse ? check_frames(index, write.offset, prefix) : Status{}; !checked)
            {
                status = checked;
            }
            else if (auto restored = fill_holes(file, handle, start, end); !restored)
            {
                status = restored;
            }
            else
            {
                clear_extension(file, size, write);
                if (prefix <= page_size)
                {
                    copy_write(index, write.offset, input.first(prefix));
                    publish(file, index, size, count);
                    return {};
                }
                // All fallible work is done. Exclude reads during a long overwrite.
                file.writing = true;
            }
        }
        if (status)
        {
            copy_write(index, write.offset, input.first(prefix));
            const Guard guard(lock_);
            auto& file = files_[handle.slot];
            publish(file, index, size, count);
            if (!file.owned())
            {
                static_cast<void>(retire(file));
                trim_files();
            }
            return {};
        }

        // Unpublished slots double as rollback storage. Keep refused frames
        // charged and unreachable beyond EOF until the next retirement pass.
        usize retained{}, retained_end = base;
        Status cleanup{};
        for (usize page = base; page < acquired; ++page)
        {
            auto& frame = index[page];
            pool_->detach_file(frame);
            if (auto released = release_staged(frame); !released)
            {
                cleanup = released;
                retained_end = page + 1;
                ++retained;
            }
            else
            {
                frame = {};
            }
        }
        if (auto trimmed = index.trim(*pool_, retained_end); !trimmed && cleanup)
        {
            cleanup = trimmed;
        }
        const Guard guard(lock_);
        auto& file = files_[handle.slot];
        file.frames = index;
        file.sizing = false;
        reserved_cells_ -= count - base;
        if (file.named)
        {
            mount_pages_ -= count - base - retained;
        }
        if (!cleanup && first_cleanup_failure_)
        {
            first_cleanup_failure_ = cleanup;
        }
        if (retained)
        {
            file.retained = retained;
            retained_frames_ += retained;
            set_pending(file, retained_end);
        }
        if (!file.owned())
        {
            static_cast<void>(retire(file));
            trim_files();
        }
        return status;
    }

    void publish(File& file, const Index& index, usize size, usize count)
    {
        reserved_cells_ -= count - file.pages;
        file.frames = index;
        file.pages = count;
        file.size = size;
        file.writing = file.sizing = false;
    }

    template <typename Position>
    [[nodiscard]] Result<Appended> write_at(
        SharedFileHandle handle,
        std::span<const std::byte> input,
        Position position,
        usize limit
    )
    {
        Appended done{};
        const auto status = change_size(
            handle,
            [&](const File& file) -> Result<usize>
            {
                done = {position(file), input.size()};
                if (!done.count)
                {
                    return file.size;
                }
                if (file.seals & seal_write)
                {
                    return Status::permission("shared file contents are write sealed");
                }
                if (done.offset > limit || done.count > limit - done.offset)
                {
                    return Status::overflow("shared file write exceeds the offset range");
                }
                if ((file.seals & seal_grow) && done.offset + done.count > file.size)
                {
                    // Linux checks the seal page by page.
                    const usize kept = file.size - file.size % page_size;
                    if (done.offset >= kept)
                    {
                        return Status::permission("shared file write cannot grow sealed size");
                    }
                    done.count = kept - done.offset;
                }
                const usize end = done.offset + done.count;
                return end > file.size ? end : file.size;
            },
            done,
            input
        );
        if (!status)
        {
            return status;
        }
        return done;
    }

    [[nodiscard]] Status check_write_locked(SharedFileHandle handle, usize count) const
    {
        const auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file handle is foreign or stale");
        }
        // Linux zero-length writes are no-ops even with WRITE sealing; preserve
        // the canonical open-description offset as well as every file byte.
        if (count && (file->seals & (seal_write | seal_future_write)))
        {
            return Status::permission("shared file contents are write sealed");
        }
        return {};
    }
#if defined(OK_ENABLE_TEST_POINTS)
    friend struct SharedMemoryFilesFaultProbe;
#endif
    enum class State : u8
    {
        free,
        reserved,
        live,
        retiring
    };
    static constexpr usize no_file = ~usize{0};
    static constexpr usize leaf_pages = page_size / (sizeof(memory::PhysicalFrame) + sizeof(u16));

    struct Leaf
    {
        memory::PhysicalFrame frames[leaf_pages]{};
        u16 aliases[leaf_pages]{};
    };

    static_assert(sizeof(Leaf) <= page_size);

    // A small file needs just one leaf. Each extra level indexes a page
    // of pointers, so even the largest byte offset has bounded depth.
    struct Index
    {
        static constexpr usize bits = lowest_bit(page_size / sizeof(void*));
        static constexpr usize fanout = usize{1} << bits;

        struct Branch
        {
            void* children[fanout]{};
        };

        static_assert(sizeof(Branch) == page_size);

        void* root{};
        usize depth{}, leaves{};

        static usize digit(usize number, usize level)
        {
            return (number >> ((level - 1) * bits)) & (fanout - 1);
        }

        Leaf& leaf(usize page) const
        {
#if defined(OK_HOSTED_SHARED_FILE_TEST)
            SharedFileWork::visit(page);
#endif
            auto* node = root;
            for (usize level = depth; level; --level)
            {
                node = static_cast<Branch*>(node)->children[digit(page / leaf_pages, level)];
            }
            return *static_cast<Leaf*>(node);
        }

        memory::PhysicalFrame& operator[](usize page) const
        {
            return leaf(page).frames[page % leaf_pages];
        }

        u16& aliases(usize page) const
        {
            return leaf(page).aliases[page % leaf_pages];
        }

        // Only the sizing owner can reach slots past the published end.
        Status extend(NativePagePool& pool)
        {
            if (leaves == (usize{1} << (depth * bits)))
            {
                auto run = pool.allocate_object_run(1, page_size, false);
                if (!run)
                {
                    return run.status();
                }
                auto* parent = new (reinterpret_cast<void*>(run.value())) Branch{};
                parent->children[0] = root;
                root = parent;
                ++depth;
            }
            // Count even an incomplete path so trim can unwind it.
            const usize number = leaves++;
            auto** link = &root;
            for (usize level = depth; level; --level)
            {
                if (!*link)
                {
                    auto run = pool.allocate_object_run(1, page_size, false);
                    if (!run)
                    {
                        return run.status();
                    }
                    *link = new (reinterpret_cast<void*>(run.value())) Branch{};
                }
                link = &static_cast<Branch*>(*link)->children[digit(number, level)];
            }
            auto run = pool.allocate_object_run(1, page_size, false);
            if (!run)
            {
                return run.status();
            }
            *link = new (reinterpret_cast<void*>(run.value())) Leaf{};
            return {};
        }

        Status trim(NativePagePool& pool, usize pages)
        {
            Status result{};
            auto drop = [&](void*& node)
            {
                const auto address = reinterpret_cast<uptr>(std::exchange(node, nullptr));
                if (auto status = pool.release_object_run(address, 1); !status)
                {
                    static_cast<void>(pool.quarantine_object_run(address, 1));
                    result = status;
                }
            };
            while (leaves > (pages + leaf_pages - 1) / leaf_pages)
            {
                const usize number = --leaves;
                void** path[sizeof(usize) * 8 / bits + 1];
                usize level = depth;
                path[level] = &root;
                while (level && *path[level])
                {
                    auto* node = static_cast<Branch*>(*path[level]);
                    path[level - 1] = &node->children[digit(number, level)];
                    --level;
                }
                // A zero digit means that this was the parent's last child.
                for (;;)
                {
                    if (*path[level])
                    {
                        drop(*path[level]);
                    }
                    if (level == depth || digit(number, level + 1))
                    {
                        break;
                    }
                    ++level;
                }
                if (depth && leaves == (usize{1} << ((depth - 1) * bits)))
                {
                    auto* child = static_cast<Branch*>(root)->children[0];
                    drop(root);
                    root = child;
                    --depth;
                }
            }
            return result;
        }
    };

    struct File
    {
        State state{};
        bool description{};
        bool named{};
        bool sizing{}, writing{}, segment{};
        usize size{}, pages{}, aliases{}, mappings{}, pending_end{}, retained{}, holes{};
        u32 seals{};
        u32 uid{}, gid{};
        u64 inode{}, generation{};
        usize next_free{};
        FixedString<256> name{};
        Index frames{};

        bool owned() const
        {
            return description || aliases || mappings;
        }
    };

    // Doubles the file table into a fresh run, keeping every entry.
    template <typename T>
    Status grow(T*& items, usize& capacity, usize& pages, usize minimum, usize limit)
    {
        usize wanted = capacity * 2 > minimum ? capacity * 2 : minimum;
        if (wanted > limit)
        {
            wanted = limit;
        }
        const usize grown_pages = (wanted * sizeof(T) + page_size - 1) / page_size;
        auto run = pool_->allocate_object_run(grown_pages, page_size, false);
        if (!run)
        {
            return run.status();
        }
        auto* grown = reinterpret_cast<T*>(run.value());
        usize grown_capacity = grown_pages * page_size / sizeof(T);
        if (grown_capacity > limit)
        {
            grown_capacity = limit;
        }
        for (usize index = 0; index < grown_capacity; ++index)
        {
            new (&grown[index]) T{index < capacity ? items[index] : T{}};
        }
        const auto previous = reinterpret_cast<uptr>(items);
        const auto previous_pages = std::exchange(pages, grown_pages);
        items = grown;
        capacity = grown_capacity;
        return previous_pages ? retire_run(previous, previous_pages) : Status{};
    }

    void free_slot(File& file)
    {
        const auto index = static_cast<usize>(&file - files_);
        file = {};
        file.next_free = std::exchange(free_, index);
        --occupied_;
    }

    // Reservations and refused retirements also keep the table alive.
    void trim_files()
    {
        if (occupied_)
        {
            return;
        }
        free_ = no_file;
        unused_ = 0;
        if (file_pages_)
        {
            first_ = {};
            static_cast<void>(retire_run(reinterpret_cast<uptr>(files_), file_pages_));
        }
        files_ = nullptr;
        file_capacity_ = file_pages_ = 0;
    }

    Status retire_run(uptr address, usize pages)
    {
        if (auto status = pool_->release_object_run(address, pages); !status)
        {
            static_cast<void>(pool_->quarantine_object_run(address, pages));
            if (first_cleanup_failure_)
            {
                first_cleanup_failure_ = status;
            }
            return status;
        }
        return {};
    }

    struct Location
    {
        usize file{no_file}, page{};
    };

    [[nodiscard]] bool matches(SharedFileHandle handle) const
    {
        return handle.owner == static_cast<u64>(reinterpret_cast<uptr>(this)) && handle.generation
               && handle.slot < file_capacity_ && files_[handle.slot].generation == handle.generation;
    }

    [[nodiscard]] File* reserved(SharedFileHandle handle)
    {
        return matches(handle) && files_[handle.slot].state == State::reserved ? &files_[handle.slot] : nullptr;
    }

    [[nodiscard]] File* live(SharedFileHandle handle)
    {
        return matches(handle) && files_[handle.slot].state == State::live && files_[handle.slot].owned()
                   ? &files_[handle.slot]
                   : nullptr;
    }

    [[nodiscard]] const File* live(SharedFileHandle handle) const
    {
        return matches(handle) && files_[handle.slot].state == State::live && files_[handle.slot].owned()
                   ? &files_[handle.slot]
                   : nullptr;
    }

    [[nodiscard]] static bool same_frame(const memory::PhysicalFrame& left, const memory::PhysicalFrame& right)
    {
        return left.owner == right.owner && left.index == right.index && left.address == right.address
               && left.generation && left.generation == right.generation;
    }

    [[nodiscard]] bool valid_frame(const memory::PhysicalFrame& frame) const
    {
        return pool_->referenced(frame);
    }

    [[nodiscard]] Location locate(const memory::PhysicalFrame& frame) const
    {
        const auto where = pool_ ? pool_->file_location(frame) : std::nullopt;
        if (!where || where->slot >= file_capacity_)
        {
            return {};
        }
        const auto& file = files_[where->slot];
        // The descriptor can name an unpublished page or another store's slot.
        if (file.state != State::live || !file.owned() || where->page >= file.pages
            || !same_frame(frame, file.frames[where->page]))
        {
            return {};
        }
        return {where->slot, where->page};
    }

    // Writers are serialized by lock_. Housekeeping only samples the count.
    void set_pending(File& file, usize end)
    {
        if (bool(file.pending_end) != bool(end))
        {
            const auto count = pending_files_.load(std::memory_order_relaxed);
            pending_files_.store(end ? count + 1 : count - 1, std::memory_order_release);
        }
        file.pending_end = end;
    }

    Status release_tail(File& file)
    {
        Status result{};
        for (usize index = file.pages; index < file.pending_end; ++index)
        {
            auto& frame = file.frames[index];
            if (!frame.owner)
            {
                continue;
            }
            pool_->detach_file(frame);
#if defined(OK_ENABLE_TEST_POINTS)
            const auto released = file.state == State::retiring && refuse_final_release_
                                      ? Status::fault("injected shared file final release refusal")
                                      : pool_->release_reference(frame, file.named);
#else
            const auto released = pool_->release_reference(frame, file.named);
#endif
            if (!released)
            {
                if (first_cleanup_failure_)
                {
                    first_cleanup_failure_ = released;
                }
                result = released;
                continue;
            }
            if (file.retained)
            {
                --file.retained;
                --retained_frames_;
            }
            mount_pages_ -= file.named;
            frame = {};
        }
        if (result)
        {
            set_pending(file, 0);
            if (auto trimmed = file.frames.trim(*pool_, file.pages); !trimmed)
            {
                if (first_cleanup_failure_)
                {
                    first_cleanup_failure_ = trimmed;
                }
                return trimmed;
            }
        }
        return result;
    }

    Status check_pins(const File& file, usize pages) const
    {
        for (usize index = pages; index < file.pages; ++index)
        {
            if (file.holes && hole(file.frames[index]))
            {
                continue;
            }
            auto pins = pool_->pin_count(file.frames[index]);
            if (!pins)
            {
                return pins.status();
            }
            if (pins.value())
            {
                return Status::busy("shared file shrink would drop a pinned page");
            }
        }
        return {};
    }

    Status shrink(File& file, usize size, usize pages)
    {
        for (usize index = pages; index < file.pages; ++index)
        {
            if (file.frames.aliases(index))
            {
                return Status::busy("shared file shrink would drop a mapped page");
            }
        }
        // A pin may have arrived while the named mappings were being revoked.
        if (auto status = check_pins(file, pages); !status)
        {
            return status;
        }
        for (usize i = pages; file.holes && i < file.pages; ++i)
        {
            file.holes -= hole(file.frames[i]);
        }
        set_pending(file, file.pages);
        file.pages = pages;
        static_cast<void>(release_tail(file));
        if (pages && size % page_size && size < file.size && !hole(file.frames[pages - 1]))
        {
            auto* bytes = reinterpret_cast<std::byte*>(file.frames[pages - 1].address);
            const usize end =
                !file.named && file.size < pages * page_size ? file.size - (pages - 1) * page_size : page_size;
            bulk::zero_shared(bytes + size % page_size, end - size % page_size);
        }
        file.size = size;
        return {};
    }

    Status retire(File& file)
    {
        // The sizing owner finishes retirement if the last reference goes away.
        if (file.sizing)
        {
            return {};
        }
        file.state = State::retiring;
        if (file.segment && file.holes)
        {
            if (auto status = pool_->cancel_user(file.holes); !status)
            {
                return status;
            }
            file.holes = 0;
        }
        if (!file.pending_end)
        {
            set_pending(file, file.pages);
        }
        retained_frames_ -= file.retained;
        file.retained = 0;
        file.pages = 0;
        const auto result = release_tail(file);
        if (!file.pending_end)
        {
            free_slot(file);
        }
        return result;
    }

    Status release_staged(const memory::PhysicalFrame& frame)
    {
#if defined(OK_ENABLE_TEST_POINTS)
        if (refuse_staged_release_)
        {
            return Status::fault("injected shared file staged release refusal");
        }
#endif
        return pool_->release_reference(frame);
    }

    mutable Lock lock_{};
    NativePagePool* pool_{};
    File first_{};
    File* files_{};
    usize occupied_{}, unused_{}, free_{no_file};
    usize mount_pages_{};
    usize file_capacity_{}, file_pages_{};
    usize reserved_cells_{}, retained_frames_{};
    std::atomic<usize> pending_files_{};
    u64 next_generation_{1};
    fs::IdentitySequence<> inode_sequence_{};
    Status first_cleanup_failure_{};
#if defined(OK_ENABLE_TEST_POINTS)
    usize refuse_allocation_after_{~usize{0}};
    bool refuse_staged_release_{}, refuse_final_release_{};
#endif
};
} // namespace ok::user::native
