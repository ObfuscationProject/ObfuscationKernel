#pragma once
#include "ok/core/fixed.hpp"
#include "ok/fs/attributes.hpp"
#include "ok/sched/file_pages.hpp"
#include "ok/smp/gate.hpp"
#include "ok/smp/lock.hpp"
#include "ok/user/native_page_pool.hpp"
#include "ok/user/native_shared_file_handle.hpp"

#include <new>
#include <utility>

namespace ok::user::native
{
// File pages and each alias have distinct pool references; allocator
// generations remain authoritative throughout retirement. The file table, each
// file's page index and the retirement ledger are kernel-object runs of the
// page pool: they grow on demand and are released once empty. The 16-bit
// handle slot bounds the file count; the pool's quotas bound file sizes.
//
// Locking: one lock (rank shared_files) covers the file table, every file
// record and page index, and the ledger; the page pool's lock nests inside.
// Growing a file reserves a new index and ledger cells under the lock,
// allocates and zeroes the added frames outside it (the file is marked sizing
// meanwhile) and publishes them under it again, copying the existing pages'
// tokens and alias counts into the new index at that moment. Writes, resizes
// and seals of a file being sized wait until it settles, like callers of
// Linux's inode lock; the resizer never sleeps, so they spin.
//
// Sizes are bytes (Linux memfd): a file holds ceil(size / page) pages. It may
// be resized any number of times unless sealed, by ftruncate or by a write past
// its end. Shrink refuses aliases and pins. The named mount revokes affected
// mappings before requesting a shrink. A memfd simply returns busy.
class SharedMemoryFiles final : private NonCopyable
{
    using Lock = smp::FineLock<smp::LockRank::shared_files>;
    using Guard = Lock::Guard;
    struct File;

    // Runs `work` under the lock on the live file (null if it is gone), once no
    // resize of it is in flight.
    template <typename Work>
    auto settled(SharedFileHandle handle, Work work)
    {
        for (;;)
        {
            {
                const Guard guard(lock_);
                auto* file = live(handle);
                if (!file || !file->sizing)
                {
                    return work(file);
                }
            }
            const smp::SpinningScope spinning;
            smp::detail::gate_wait(
                [&]
                {
                    const Guard guard(lock_);
                    const auto* file = live(handle);
                    return file && file->sizing;
                }
            );
        }
    }

public:
    static constexpr usize max_files = usize{1} << 16;
    static constexpr usize page_size = NativePagePool::page_size;
    static constexpr u32 seal_seal = 1, seal_shrink = 2, seal_grow = 4, seal_write = 8;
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
                *file = {};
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

    [[nodiscard]] Result<Reservation> reserve(std::string_view name, u32 uid = 0, u32 gid = 0)
    {
        const Guard guard(lock_);
        if (!pool_)
        {
            return Status::not_initialized("shared file page owner is unavailable");
        }
        if (name.size() > 249)
        {
            return Status::name_too_long("shared file name exceeds bound");
        }
        usize index = 0;
        while (index < file_capacity_ && files_[index].state != State::free)
        {
            ++index;
        }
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
            return Status::overflow("shared file generation sequence exhausted");
        }
        auto& file = files_[index];
        if (auto status = file.name.assign(name); !status)
        {
            file = {};
            trim_files();
            return status;
        }
        auto inode = inode_sequence_.next();
        if (!inode)
        {
            file = {};
            trim_files();
            return inode.status();
        }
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
        return Reservation{*this, handle};
    }

    [[nodiscard]] bool valid(SharedFileHandle handle) const
    {
        const Guard guard(lock_);
        return live(handle) != nullptr;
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
            file->named
        };
    }

    [[nodiscard]] ShmStorage storage()
    {
        return {
            this,
            [](SharedMemoryFiles& files, std::string_view name, u32 uid, u32 gid) -> Result<SharedFileHandle>
            {
                auto reserved = files.reserve(name, uid, gid);
                if (!reserved)
                {
                    return reserved.status();
                }
                return reserved.value().publish(true);
            },
            [](SharedMemoryFiles& files, SharedFileHandle handle) { return files.release_description(handle); },
            [](SharedMemoryFiles& files, SharedFileHandle handle)
            {
                auto info = files.info(handle);
                return info ? ShmStorage::Extent{info.value().size, info.value().pages} : ShmStorage::Extent{};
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
        return settled(
            handle,
            [&](File* file) -> Status
            {
                if (!file)
                {
                    return Status::bad_descriptor("shared file handle is foreign or stale");
                }
                if (seals & ~supported_seals)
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

    Status initialize_size(SharedFileHandle handle, usize size)
    {
        return resize(handle, size);
    }

    // ftruncate: grows with zeroed pages, shrinks by releasing pages nobody
    // maps (busy otherwise) and zeroing the cut part of the last page.
    Status allocate_to(SharedFileHandle handle, usize end, bool keep)
    {
        return change_size(
            handle,
            [=](const File& file) -> Result<usize>
            {
                if ((file.seals & seal_write) || (!keep && end > file.size && (file.seals & seal_grow)))
                {
                    return Status::permission("shared file is sealed");
                }
                if (keep && end > file.pages * page_size)
                {
                    return Status::unsupported("no reservation beyond shared pages");
                }
                return keep || end < file.size ? file.size : end;
            },
            [](File&) {}
        );
    }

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
            [](File&) {}
        );
    }

    [[nodiscard]] Result<memory::PhysicalFrame> page(SharedFileHandle handle, usize index) const
    {
        const Guard guard(lock_);
        const auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file handle is foreign or stale");
        }
        if (index >= file->pages)
        {
            return Status::invalid_argument("shared file mapping is beyond EOF");
        }
        if (!valid_frame(file->frames[index]))
        {
            return Status::fault("shared file lost its canonical page");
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
        if (file.aliases == ~usize{0} || file.page_aliases[location.page] == 65534)
        {
            return Status::overflow("shared file alias references are exhausted");
        }
        if (auto status = pool_->retain_shared(frame); !status)
        {
            return status;
        }
        ++file.aliases;
        ++file.page_aliases[location.page];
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
        if (!file.aliases || !file.page_aliases[location.page])
        {
            return Status::bad_descriptor("shared file page has no alias reference");
        }
        if (auto status = pool_->release_reference(frame); !status)
        {
            return status;
        }
        --file.aliases;
        --file.page_aliases[location.page];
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
        const Guard guard(lock_);
        const auto* file = live(handle);
        if (!file)
        {
            return Status::bad_descriptor("shared file handle is foreign or stale");
        }
        const usize count =
            offset < file->size ? (output.size() < file->size - offset ? output.size() : file->size - offset) : 0;
        if (count)
        {
            for (usize index = offset / page_size; index <= (offset + count - 1) / page_size; ++index)
            {
                if (!valid_frame(file->frames[index]))
                {
                    return Status::fault("shared file read lost its canonical page");
                }
            }
        }
        for (usize index = 0; index < count; ++index)
        {
            const auto& frame = file->frames[(offset + index) / page_size];
            output[index] = reinterpret_cast<const std::byte*>(frame.address)[(offset + index) % page_size];
        }
        return count;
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

    Status retry_retirement()
    {
        const Guard guard(lock_);
        Status result{};
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            if (auto& cell = cells_[index]; cell.state == LedgerState::retained)
            {
                const auto status = pool_->release_reference(cell.frame);
                if (status)
                {
                    mount_pages_ -= cell.named;
                    cell = {};
                }
                else if (result)
                {
                    result = status;
                }
            }
        }
        for (usize index = 0; index < file_capacity_; ++index)
        {
            if (files_[index].state == State::live && files_[index].pending_end)
            {
                if (auto status = release_tail(files_[index]); !status && result)
                {
                    result = status;
                }
            }
            if (files_[index].state == State::retiring)
            {
                if (auto status = retire(files_[index]); !status && result)
                {
                    result = status;
                }
            }
        }
        trim_cells();
        trim_files();
        return result;
    }

    [[nodiscard]] LedgerInfo ledger() const
    {
        const Guard guard(lock_);
        LedgerInfo result{};
        result.first_cleanup_failure = first_cleanup_failure_;
        for (usize index = 0; index < file_capacity_; ++index)
        {
            const auto& file = files_[index];
            result.files += file.state != State::free;
            result.retiring_files += file.state == State::retiring;
            result.aliases += file.aliases;
        }
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            result.retained_frames += cells_[index].state == LedgerState::retained;
            result.reserved_cells += cells_[index].state == LedgerState::reserved;
        }
        return result;
    }

    [[nodiscard]] usize ledger_capacity() const
    {
        const Guard guard(lock_);
        return cell_capacity_;
    }

    // A diagnostic view of ledger cell `index`, valid until the ledger changes.
    [[nodiscard]] const memory::PhysicalFrame* retained_frame(usize index) const
    {
        const Guard guard(lock_);
        return index < cell_capacity_ && cells_[index].state == LedgerState::retained ? &cells_[index].frame : nullptr;
    }

private:
    [[nodiscard]] usize charged_pages() const
    {
        return mount_pages_ + pool_->pending_mount_pages();
    }

    // A shared mapping can dirty the rest of the old partial page past EOF.
    static void clear_extension(File& file, usize size)
    {
        if (!file.named || size <= file.size || !(file.size % page_size))
        {
            return;
        }
        auto* bytes = reinterpret_cast<std::byte*>(file.frames[file.pages - 1].address);
        const usize end = size < file.pages * page_size ? size % page_size : page_size;
        for (usize offset = file.size % page_size; offset < end; ++offset)
        {
            bytes[offset] = std::byte{};
        }
    }

    // One size change. `plan` checks the file and gives the new size (possibly
    // the old one); `commit` runs with the size in effect, under the same hold
    // of the lock that published it. Added pages are zero.
    template <typename Plan, typename Commit>
    Status change_size(SharedFileHandle handle, Plan plan, Commit commit)
    {
        usize count{}, base{};
        usize size{};
        auto reserved = settled(
            handle,
            [&](File* file) -> Result<SizeReservation>
            {
                if (!file)
                {
                    return Status::bad_descriptor("shared file handle is foreign or stale");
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
                if (pages <= file->pages)
                {
                    if (size > file->size)
                    {
                        clear_extension(*file, size);
                        file->size = size;
                    }
                    else if (size < file->size)
                    {
                        if (auto status = shrink(*file, size, pages); !status)
                        {
                            return status;
                        }
                    }
                    commit(*file);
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
                base = file->pages;
                count = pages;
                auto reservation = reserve_size(count, base);
                if (reservation)
                {
                    // Include concurrent growth before dropping shared_files.
                    if (file->named)
                    {
                        mount_pages_ += count - base;
                        reservation.value().charge_mount();
                    }
                    file->sizing = true;
                }
                return reservation;
            }
        );
        if (!reserved)
        {
            return reserved.status().code() == StatusCode::already_exists ? Status{} : reserved.status();
        }
        auto reservation = std::move(reserved.value());
        // Only this caller reaches the staged index until it is published.
        usize acquired{base};
        Status failure{};
        for (; acquired < count; ++acquired)
        {
#if defined(OK_ENABLE_TEST_POINTS)
            if (acquired == refuse_allocation_after_)
            {
                failure = Status::no_memory("injected shared file allocation refusal");
                break;
            }
#endif
            auto allocated = pool_->allocate_frame();
            if (!allocated)
            {
                failure = allocated.status();
                break;
            }
            const auto frame = allocated.value();
            reservation.stage(acquired, frame);
            if (auto status = pool_->mark_shared(frame); !status)
            {
                ++acquired;
                failure = status;
                break;
            }
            auto* bytes = reinterpret_cast<std::byte*>(frame.address);
            for (usize offset = 0; offset < page_size; ++offset)
            {
                bytes[offset] = std::byte{};
            }
        }
        const Guard guard(lock_);
        auto* file = live(handle);
        if (file)
        {
            file->sizing = false;
        }
        if (failure && !file)
        {
            failure = Status::bad_descriptor("shared file retired while sized");
        }
        if (!failure)
        {
            reservation.discard();
            return failure;
        }
        clear_extension(*file, size);
        reservation.publish(*file, size);
        commit(*file);
        return {};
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
        Status frames{};
        const auto status = change_size(
            handle,
            [&](const File& file) -> Result<usize>
            {
                done = {position(file), input.size()};
                if (!done.count)
                {
                    return file.size;
                }
                if (auto allowed = check_write_locked(handle, done.count); !allowed)
                {
                    return allowed;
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
            [&](File& file)
            {
                if (!done.count)
                {
                    return;
                }
                const usize last = (done.offset + done.count - 1) / page_size;
                for (usize index = done.offset / page_size; index <= last; ++index)
                {
                    if (!valid_frame(file.frames[index]))
                    {
                        frames = Status::fault("shared file write lost its canonical page");
                        return;
                    }
                }
                for (usize index = 0; index < done.count; ++index)
                {
                    reinterpret_cast<std::byte*>(
                        file.frames[(done.offset + index) / page_size].address
                    )[(done.offset + index) % page_size] = input[index];
                }
            }
        );
        if (!status)
        {
            return status;
        }
        if (!frames)
        {
            return frames;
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
        if (count && (file->seals & seal_write))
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
    enum class LedgerState : u8
    {
        free,
        reserved,
        retained
    };
    static constexpr usize no_file = ~usize{0};

    struct File
    {
        State state{};
        bool description{};
        bool named{};
        bool sizing{}; // initialize_size stages its frames outside the lock.
        usize size{}, pages{}, aliases{}, mappings{}, pending_end{};
        u32 seals{};
        u32 uid{}, gid{};
        u64 inode{}, generation{};
        FixedString<250> name{};
        // Page index run: `pages` canonical frame tokens, then their alias counts.
        memory::PhysicalFrame* frames{};
        u16* page_aliases{};
        usize index_pages{};
    };

    struct Cell
    {
        LedgerState state{};
        u64 reservation{};
        memory::PhysicalFrame frame{};
        Status failure{};
        bool named{};
    };

    // Frames staged for one size initialization live in the future page index;
    // its reserved ledger cells take any frame whose rollback release fails.
    class SizeReservation final
    {
    public:
        SizeReservation(const SizeReservation&) = delete;
        SizeReservation& operator=(const SizeReservation&) = delete;
        SizeReservation& operator=(SizeReservation&&) = delete;

        SizeReservation(SizeReservation&& other) noexcept
            : owner_(std::exchange(other.owner_, nullptr))
            , frames_(other.frames_)
            , pages_(other.pages_)
            , count_(other.count_)
            , base_(other.base_)
            , staged_(other.staged_)
            , identity_(other.identity_)
            , named_(other.named_)
        {
        }

        ~SizeReservation()
        {
            if (!owner_)
            {
                return;
            }
            const Guard guard(owner_->lock_);
            discard();
        }

        // The caller holds the owner's lock.
        void charge_mount()
        {
            named_ = true;
        }

        void discard()
        {
            if (!owner_)
            {
                return;
            }
            if (named_)
            {
                owner_->mount_pages_ -= count_ - base_;
            }
            for (usize index = base_; index < staged_; ++index)
            {
                if (frames_[index].owner)
                {
                    if (auto released = owner_->release_staged(frames_[index]); !released)
                    {
                        owner_->retain_staged(identity_, frames_[index], released, named_);
                    }
                }
            }
            owner_->finish_size_reservation(identity_);
            static_cast<void>(owner_->retire_run(reinterpret_cast<uptr>(frames_), pages_));
            owner_->trim_cells();
            owner_ = nullptr;
        }

        void stage(usize index, memory::PhysicalFrame frame)
        {
            frames_[index] = frame;
            staged_ = index + 1;
        }

        // The caller holds the owner's lock. Pages below base_ are the file's
        // existing pages: their tokens and alias counts move to the new index.
        void publish(File& file, usize size)
        {
            auto* aliases = reinterpret_cast<u16*>(frames_ + count_);
            for (usize index = 0; index < base_ && index < file.pages; ++index)
            {
                frames_[index] = file.frames[index];
                aliases[index] = file.page_aliases[index];
            }
            if (file.index_pages)
            {
                static_cast<void>(owner_->retire_run(reinterpret_cast<uptr>(file.frames), file.index_pages));
            }
            file.frames = frames_;
            file.page_aliases = reinterpret_cast<u16*>(frames_ + count_);
            file.index_pages = pages_;
            file.pages = count_;
            file.size = size;
            owner_->finish_size_reservation(identity_);
            owner_->trim_cells();
            owner_ = nullptr;
        }

    private:
        friend class SharedMemoryFiles;

        SizeReservation(
            SharedMemoryFiles& owner,
            memory::PhysicalFrame* frames,
            usize pages,
            usize count,
            usize base,
            u64 identity
        )
            : owner_(&owner)
            , frames_(frames)
            , pages_(pages)
            , count_(count)
            , base_(base)
            , staged_(base)
            , identity_(identity)
        {
        }

        SharedMemoryFiles* owner_{};
        memory::PhysicalFrame* frames_{};
        usize pages_{}, count_{}, base_{}, staged_{};
        u64 identity_{};
        bool named_{};
    };

    [[nodiscard]] Result<SizeReservation> reserve_size(usize count, usize base = 0)
    {
        usize free{};
        const usize added = count - base;
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            free += cells_[index].state == LedgerState::free;
        }
        if (free < added)
        {
            if (auto status = grow(cells_, cell_capacity_, cell_pages_, cell_capacity_ - free + added, ~usize{0});
                !status)
            {
                return status.code() == StatusCode::no_memory
                           ? Status::no_memory("shared file retirement ledger is full")
                           : status;
            }
        }
        if (size_reservations_ == ~u64{0})
        {
            return Status::overflow("shared file size reservation sequence exhausted");
        }
        const usize pages = (count * (sizeof(memory::PhysicalFrame) + sizeof(u16)) + page_size - 1) / page_size;
        auto index = pool_->allocate_object_run(pages);
        if (!index)
        {
            trim_cells();
            return index.status();
        }
        const auto identity = ++size_reservations_;
        usize held{};
        for (usize cell = 0; cell < cell_capacity_ && held < added; ++cell)
        {
            if (cells_[cell].state == LedgerState::free)
            {
                cells_[cell].state = LedgerState::reserved;
                cells_[cell].reservation = identity;
                ++held;
            }
        }
        auto* frames = reinterpret_cast<memory::PhysicalFrame*>(index.value());
        for (usize entry = 0; entry < count; ++entry)
        {
            frames[entry] = {};
        }
        for (usize entry = 0; entry < count; ++entry)
        {
            reinterpret_cast<u16*>(frames + count)[entry] = 0;
        }
        return SizeReservation{*this, frames, pages, count, base, identity};
    }

    void retain_staged(u64 identity, const memory::PhysicalFrame& frame, Status failure, bool named)
    {
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            if (auto& cell = cells_[index]; cell.state == LedgerState::reserved && cell.reservation == identity)
            {
                cell.state = LedgerState::retained;
                cell.frame = frame;
                cell.failure = failure;
                cell.named = named;
                mount_pages_ += named;
                break;
            }
        }
        if (first_cleanup_failure_)
        {
            first_cleanup_failure_ = failure;
        }
    }

    void finish_size_reservation(u64 identity)
    {
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            if (cells_[index].state == LedgerState::reserved && cells_[index].reservation == identity)
            {
                cells_[index] = {};
            }
        }
    }

    // Doubles a table of `T` into a fresh run, keeping every entry.
    template <typename T>
    Status grow(T*& items, usize& capacity, usize& pages, usize minimum, usize limit)
    {
        usize wanted = capacity * 2 > minimum ? capacity * 2 : minimum;
        if (wanted > limit)
        {
            wanted = limit;
        }
        const usize grown_pages = (wanted * sizeof(T) + page_size - 1) / page_size;
        auto run = pool_->allocate_object_run(grown_pages);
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

    // An empty table goes back to the pool; generations outlive it.
    void trim_files()
    {
        for (usize index = 0; index < file_capacity_; ++index)
        {
            if (files_[index].state != State::free)
            {
                return;
            }
        }
        if (file_pages_)
        {
            static_cast<void>(retire_run(reinterpret_cast<uptr>(files_), file_pages_));
        }
        files_ = nullptr;
        file_capacity_ = file_pages_ = 0;
    }

    void trim_cells()
    {
        for (usize index = 0; index < cell_capacity_; ++index)
        {
            if (cells_[index].state != LedgerState::free)
            {
                return;
            }
        }
        if (cell_pages_)
        {
            static_cast<void>(retire_run(reinterpret_cast<uptr>(cells_), cell_pages_));
        }
        cells_ = nullptr;
        cell_capacity_ = cell_pages_ = 0;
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
        return matches(handle) && files_[handle.slot].state == State::live ? &files_[handle.slot] : nullptr;
    }

    [[nodiscard]] const File* live(SharedFileHandle handle) const
    {
        return matches(handle) && files_[handle.slot].state == State::live ? &files_[handle.slot] : nullptr;
    }

    [[nodiscard]] static bool same_frame(const memory::PhysicalFrame& left, const memory::PhysicalFrame& right)
    {
        return left.owner == right.owner && left.index == right.index && left.address == right.address
               && left.generation && left.generation == right.generation;
    }

    [[nodiscard]] bool valid_frame(const memory::PhysicalFrame& frame) const
    {
        const auto actual = pool_->handle(frame.address);
        return actual && same_frame(frame, *actual) && pool_->reference_count(frame.address);
    }

    [[nodiscard]] Location locate(const memory::PhysicalFrame& frame) const
    {
        if (!pool_ || !valid_frame(frame))
        {
            return {};
        }
        for (usize index = 0; index < file_capacity_; ++index)
        {
            if (files_[index].state == State::live)
            {
                for (usize page = 0; page < files_[index].pages; ++page)
                {
                    if (same_frame(frame, files_[index].frames[page]))
                    {
                        return {index, page};
                    }
                }
            }
        }
        return {};
    }

    // Retain refused releases in the old index until retry or final retirement.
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
            if (auto released = pool_->release_reference(frame, file.named); !released)
            {
                if (first_cleanup_failure_)
                {
                    first_cleanup_failure_ = released;
                }
                result = released;
                continue;
            }
            mount_pages_ -= file.named;
            frame = {};
        }
        if (result)
        {
            file.pending_end = 0;
        }
        return result;
    }

    Status check_pins(const File& file, usize pages) const
    {
        for (usize index = pages; index < file.pages; ++index)
        {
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
            if (file.page_aliases[index])
            {
                return Status::busy("shared file shrink would drop a mapped page");
            }
        }
        // A pin may have arrived while the named mappings were being revoked.
        if (auto status = check_pins(file, pages); !status)
        {
            return status;
        }
        file.pending_end = file.pages;
        file.pages = pages;
        if (release_tail(file) && !pages && file.index_pages)
        {
            // An empty file has no index: many of them may be kept.
            static_cast<void>(retire_run(reinterpret_cast<uptr>(file.frames), file.index_pages));
            file.frames = nullptr;
            file.page_aliases = nullptr;
            file.index_pages = 0;
        }
        if (pages && size % page_size && size < file.size)
        {
            auto* bytes = reinterpret_cast<std::byte*>(file.frames[pages - 1].address);
            const usize end =
                !file.named && file.size < pages * page_size ? file.size - (pages - 1) * page_size : page_size;
            for (usize offset = size % page_size; offset < end; ++offset)
            {
                bytes[offset] = std::byte{};
            }
        }
        file.size = size;
        return {};
    }

    // Leaves the entry for the caller to trim; trimming may move no entry but
    // releases an empty table.
    Status retire(File& file)
    {
        if (file.description || file.aliases || file.mappings)
        {
            return Status::busy("shared file still has an owner");
        }
        file.state = State::retiring;
        Status result = release_tail(file);
        for (usize index = 0; index < file.pages; ++index)
        {
            if (file.frames[index].owner)
            {
#if defined(OK_ENABLE_TEST_POINTS)
                const auto released = refuse_final_release_
                                          ? Status::fault("injected shared file final release refusal")
                                          : pool_->release_reference(file.frames[index], file.named);
#else
                const auto released = pool_->release_reference(file.frames[index], file.named);
#endif
                if (released)
                {
                    mount_pages_ -= file.named;
                    file.frames[index] = {};
                }
                else
                {
                    if (result)
                    {
                        result = released;
                    }
                    if (first_cleanup_failure_)
                    {
                        first_cleanup_failure_ = released;
                    }
                }
            }
        }
        if (!result)
        {
            return result;
        }
        if (file.index_pages)
        {
            if (auto status = retire_run(reinterpret_cast<uptr>(file.frames), file.index_pages); !status)
            {
                result = status;
            }
        }
        file = {};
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
    File* files_{};
    usize mount_pages_{};
    usize file_capacity_{}, file_pages_{};
    Cell* cells_{};
    usize cell_capacity_{}, cell_pages_{};
    u64 next_generation_{1};
    u64 size_reservations_{};
    fs::IdentitySequence<> inode_sequence_{};
    Status first_cleanup_failure_{};
#if defined(OK_ENABLE_TEST_POINTS)
    usize refuse_allocation_after_{~usize{0}};
    bool refuse_staged_release_{}, refuse_final_release_{};
#endif
};
} // namespace ok::user::native
