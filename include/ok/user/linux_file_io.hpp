#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_seek.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/time/public_clock.hpp"
#include "ok/user/native_pipe_vectors.hpp"
#include "ok/user/uaccess.hpp"

#include <array>
#include <atomic>
#include <concepts>
#include <optional>

// Regular-file I/O and clock records of the Linux personality, shared by the
// kernel-lock syscall path and the free path that runs the same calls
// without the lock (free_file_call, src/user/runtime/entry.cpp). Both paths
// call these helpers, so their results are equal by construction. A helper reaches
// kernel state only through its Access: the caller's PosixService, the
// caller's address-space snapshot and the caller's descriptors.
namespace ok::user::linux_file_io
{
namespace lu = abi::linux_user;
namespace hw = arch::execution;

template <typename A>
concept Access = requires(A& access, const A& view, i32 fd) {
    { access.posix() } -> std::same_as<posix::PosixService&>;
    { view.space() } -> std::same_as<const hw::AddressSpace&>;
    { view.description(fd) } -> std::same_as<sched::OpenFileDescription*>;
};

// Both paths borrow one description for the lifetime of the caller's pin.
class ProcessAccess final
{
public:
    ProcessAccess(
        posix::PosixService& posix,
        const sched::ProcessResources& resources,
        i32 fd,
        sched::OpenFileDescription* pinned
    )
        : posix_(posix)
        , space_(resources.native_space)
        , fd_(fd)
        , pinned_(pinned)
    {
    }

    [[nodiscard]] posix::PosixService& posix()
    {
        return posix_;
    }

    [[nodiscard]] const hw::AddressSpace& space() const
    {
        return space_;
    }

    [[nodiscard]] sched::OpenFileDescription* description(i32 fd) const
    {
        return fd == fd_ ? pinned_ : nullptr;
    }

private:
    posix::PosixService& posix_;
    const hw::AddressSpace& space_;
    i32 fd_;
    sched::OpenFileDescription* pinned_;
};

[[nodiscard]] inline i64 failure(const Status& status)
{
    return -syscall::ErrnoMapper::errno_for(status);
}

struct Progress
{
    usize done{}, index{}, start{};
    bool append{}, append_known{}, short_input{};
};

struct Unbounded
{
    Progress progress{};

    bool stop() const
    {
        return false;
    }
};

// One invocation holds the position and writer gates across its chunks.
// A caller splitting a transfer owns the description and writer between
// invocations. A user fault commits only the prefix actually transferred.
template <Access A, class Copy, class Slice = Unbounded>
i64 staged_rw(
    A& access,
    bool writing,
    i32 fd,
    usize requested,
    bool& would_block,
    Copy&& copy,
    Slice&& slice = {},
    std::optional<u64> offset = {},
    u64 limit = ~u64{0}
)
{
    auto& total = slice.progress.done;
    const auto first = total;
    const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
    would_block = false;
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer;
    const auto chunk_of = [&](usize done)
    { return requested - done < buffer.size() ? requested - done : buffer.size(); };
    usize prepared = writing ? copy(true, first, std::span<std::byte>{buffer.data(), chunk_of(first)}) : 0;
    if (writing && !prepared && first < requested)
    {
        return stopped(-14);
    }
    auto* const entry = access.description(fd);
    auto* const position_lock = access.posix().file_position_lock(entry, writing);
    if (!position_lock)
    {
        return stopped(failure(Status::invalid_argument("file descriptor does not support this transfer")));
    }
    const sched::DescriptionPositionGuard position(offset ? nullptr : position_lock);
    if (writing && !slice.progress.append_known)
    {
        slice.progress.append_known = true;
        slice.progress.append = (entry->flags & posix::o_APPEND) != 0;
    }
    const posix::FileWriteGuard writer(writing ? entry : nullptr);
    if (!writer.status())
    {
        return stopped(failure(writer.status()));
    }
    do
    {
        const auto wanted = chunk_of(total);
        if (writing && total != first)
        {
            prepared = copy(true, total, std::span<std::byte>{buffer.data(), wanted});
            if (!prepared)
            {
                break;
            }
        }
        const std::span<std::byte> chunk{buffer.data(), writing ? prepared : wanted};
        const auto moved = [&]() -> Result<usize>
        {
            if (!offset)
            {
                return writing ? access.posix().write_held(*entry, chunk, slice.progress.append)
                               : access.posix().read_held(*entry, chunk);
            }
            if (*offset > limit || total > limit - *offset || chunk.size() > limit - *offset - total)
            {
                return Status::overflow("vector file position");
            }
            const usize at = static_cast<usize>(*offset + total);
            return writing ? access.posix().template pwrite_held<posix::PositionedWritePolicy::linux_append>(
                                 *entry,
                                 chunk,
                                 at,
                                 limit,
                                 slice.progress.append
                             )
                           : access.posix().pread(*entry, chunk, at);
        }();
        if (!moved)
        {
            if (total)
            {
                break;
            }
            would_block = moved.status().code() == StatusCode::would_block;
            return failure(moved.status());
        }
        if (moved.value() > chunk.size())
        {
            return stopped(-14);
        }
        const auto count = writing ? moved.value() : copy(false, total, chunk.first(moved.value()));
        if (!count && moved.value())
        {
            return stopped(-14);
        }
        if (!writing && !offset)
        {
            entry->set_position(entry->offset + count);
        }
        total += count;
        if (count < wanted)
        {
            break;
        }
    } while (total < requested && !slice.stop());
    return static_cast<i64>(total);
}

// read(2) and write(2) of a file: one buffer of the caller.
template <Access A, class Slice = Unbounded>
i64 regular_rw(A& access, bool writing, i32 fd, uptr address, usize requested, bool& would_block, Slice&& slice = {})
{
    const auto& space = access.space();
    if (!uaccess::user_bounds(address, requested))
    {
        would_block = false;
        return -14;
    }
    return staged_rw(
        access,
        writing,
        fd,
        requested,
        would_block,
        [&](bool from_user, usize done, std::span<std::byte> bytes)
        {
            const auto status = from_user ? uaccess::copy_from_user(space, bytes.data(), address + done, bytes.size())
                                          : uaccess::copy_to_user(space, address + done, bytes.data(), bytes.size());
            return status ? bytes.size() : 0;
        },
        slice
    );
}

// readv(2) and writev(2) of a file: the caller's ranges as one request. The
// caller checked address bounds and that the sum fits a signed word.
template <Access A, class Vector, class Slice = Unbounded>
i64 vectored_rw(
    A& access,
    bool writing,
    i32 fd,
    std::span<const Vector> vectors,
    bool& would_block,
    Slice&& slice = {},
    std::optional<u64> offset = {},
    u64 limit = ~u64{0}
)
{
    const auto& space = access.space();
    usize requested = 0;
    for (const auto& vector : vectors)
    {
        requested += vector.length;
    }
    // The range that holds byte `start` of the request: chunks move forward.
    auto& index = slice.progress.index;
    auto& start = slice.progress.start;
    return staged_rw(
        access,
        writing,
        fd,
        requested,
        would_block,
        [&](bool from_user, usize done, std::span<std::byte> bytes)
        {
            usize copied = 0;
            while (copied < bytes.size())
            {
                const usize at = done + copied;
                while (at - start >= vectors[index].length)
                {
                    start += vectors[index++].length;
                }
                const usize inside = at - start;
                const usize room = vectors[index].length - inside;
                const uptr user = vectors[index].base + inside;
                // The backend reports a fault without a byte count. Stop at
                // page boundaries so a later fault cannot hide a good prefix.
                const usize page = hw::page_size - user % hw::page_size;
                const usize part = room < page ? room : page;
                const usize count = bytes.size() - copied < part ? bytes.size() - copied : part;
                if (!(from_user ? uaccess::copy_from_user(space, bytes.data() + copied, user, count)
                                : uaccess::copy_to_user(space, user, bytes.data() + copied, count)))
                {
                    break;
                }
                copied += count;
            }
            return copied;
        },
        slice,
        offset,
        limit
    );
}

inline constexpr u32 rwf_hipri = 1, rwf_dsync = 2, rwf_sync = 4, rwf_append = 16, rwf_noappend = 32;

struct VectorRequest
{
    native::PipeVectors vectors{};
    usize size{}; // Of the vectors kept.
    std::optional<u64> position{};
    u64 limit{};
    u32 flags{};
    bool writing{};

    void configure(Progress& progress) const
    {
        if (writing && (flags & (rwf_append | rwf_noappend)))
        {
            progress.append_known = true;
            progress.append = (flags & rwf_append) != 0;
        }
    }
};

template <lu::Profile Profile>
Result<VectorRequest> vector_request(const hw::AddressSpace& space, const std::array<u64, 6>& a, bool writing, bool v2)
{
    using Codec = lu::Codec<Profile>;
    constexpr usize width = Codec::profile.word_bytes;
    VectorRequest request{.limit = Codec::word_mask >> 1, .flags = v2 ? static_cast<u32>(a[5]) : 0, .writing = writing};
    // These are two explicit words, low first even on big-endian ILP32.
    const u64 position = width == 8 ? a[3] : (a[3] & 0xffffffffu) | (a[4] << 32);
    if (!v2 || position != ~u64{0})
    {
        if (static_cast<i64>(position) < 0)
        {
            return Status::invalid_argument("negative vector offset");
        }
        if (position > request.limit)
        {
            return Status::overflow("vector offset exceeds profile");
        }
        request.position = position;
    }
    if (a[2] > native::PipeVectors::call_limit || ((request.flags & rwf_append) && (request.flags & rwf_noappend)))
    {
        return Status::invalid_argument("invalid vector count or append mode");
    }
    if (request.flags & ~(rwf_hipri | rwf_sync | rwf_dsync | rwf_append | rwf_noappend))
    {
        return Status::unsupported("unsupported RWF flags");
    }
    constexpr usize held = native::PipeVectors::capacity;
    const auto count = static_cast<usize>(a[2]);
    request.vectors.given = count > held ? count : 0;
    std::array<u8, held * width * 2> bytes{};
    if (count && a[1] > Codec::word_mask - count * width * 2 + 1)
    {
        return Status::fault("vector array");
    }
    const auto word = [&](usize index)
    {
        u64 value{};
        for (usize i = 0; i < width; ++i)
        {
            value |= u64{bytes[index * width + i]} << (8 * (Codec::profile.big_endian ? width - 1 - i : i));
        }
        return value;
    };
    u64 total{};
    for (usize i = 0; i < count; ++i)
    {
        const usize at = i % held;
        if (!at)
        {
            const usize part = count - i < held ? count - i : held;
            if (!uaccess::copy_from_user(
                    space,
                    bytes.data(),
                    static_cast<uptr>(a[1]) + i * width * 2,
                    part * width * 2
                ))
            {
                return Status::fault("vector array");
            }
        }
        const u64 base = word(2 * at), size = word(2 * at + 1);
        if (size > request.limit - total)
        {
            return Status::invalid_argument("vector size overflow");
        }
        if (!uaccess::user_bounds(base, size))
        {
            return Status::fault("vector range");
        }
        total += size;
        request.vectors.take({static_cast<uptr>(base), static_cast<usize>(size)});
    }
    for (usize i = 0; i < request.vectors.count; ++i)
    {
        request.size += request.vectors.entries[i].length;
    }
    return request;
}

// Large transfers cannot use the entry stack. Contention falls back to
// ordinary chunks without waiting while a provider or user copy runs.
class PositionedBuffer final : private NonCopyable
{
    struct Storage
    {
        std::atomic_flag busy;
        alignas(16) std::array<std::byte, fs::positioned_bytes> data;
    };

    inline static constinit Storage slots_[2]{};
    Storage* slot_{};

public:
    explicit PositionedBuffer(bool wide)
    {
        if (wide)
        {
            for (auto& slot : slots_)
            {
                if (!slot.busy.test_and_set(std::memory_order_acquire))
                {
                    slot_ = &slot;
                    break;
                }
            }
        }
    }

    ~PositionedBuffer()
    {
        if (slot_)
        {
            slot_->busy.clear(std::memory_order_release);
        }
    }

    std::span<std::byte> select(std::span<std::byte> local)
    {
        return slot_ ? std::span<std::byte>{slot_->data} : local;
    }
};

#ifdef OK_HOST_PATH_METRICS
inline thread_local usize positioned_calls{}, positioned_fallbacks{};
#endif

// A fault resolver can call back into a provider. Stage only after the
// no-fault attempt has released its gates. Count whole accessible leaves.
template <posix::PositionedWritePolicy Policy, Access A>
[[gnu::noinline]] Result<usize> staged_positioned(
    A& access,
    const sched::OpenFileDescription& entry,
    bool writing,
    uptr user,
    usize wanted,
    usize at,
    u64 limit,
    Progress& progress,
    std::span<std::byte> wide,
    bool ranges
)
{
    alignas(16) std::array<std::byte, sched::pipe_capacity> local;
    auto buffer = wide.empty() ? std::span<std::byte>{local} : wide;
    const auto accessible = [&](usize size, auto attempt)
    {
        if (!size || attempt(0, size))
        {
            return size;
        }
        if (size <= hw::page_size - user % hw::page_size)
        {
            return usize{};
        }
#ifdef OK_HOST_PATH_METRICS
        ++positioned_fallbacks;
#endif
        usize done = 0;
        while (done < size)
        {
            const usize left = hw::page_size - (user + done) % hw::page_size;
            const usize part = size - done < left ? size - done : left;
            if (!attempt(done, part))
            {
                break;
            }
            done += part;
        }
        return done;
    };
    const auto copy = [&](usize size)
    {
        return accessible(
            size,
            [&](usize done, usize part)
            {
                return writing ? uaccess::copy_from_user(access.space(), buffer.data() + done, user + done, part)
                               : uaccess::copy_to_user(access.space(), user + done, buffer.data() + done, part);
            }
        );
    };
    if (writing)
    {
        const usize count = copy(wanted);
        if (!count && wanted)
        {
            return Status::fault("invalid positioned input");
        }
        progress.short_input = count < wanted;
        return access.posix().template pwrite_held<Policy>(entry, {buffer.data(), count}, at, limit, progress.append);
    }
    // Generic providers may consume input before the copy.
    if (!ranges && wanted)
    {
        wanted = accessible(
            wanted,
            [&](usize done, usize part) { return uaccess::user_range(access.space(), user + done, part, true); }
        );
        if (!wanted)
        {
            return Status::fault("invalid positioned output");
        }
    }
    auto moved = access.posix().pread(entry, {buffer.data(), wanted}, at);
    if (!moved || !moved.value())
    {
        return moved;
    }
    const usize count = moved.value() <= wanted ? copy(moved.value()) : 0;
    return count ? Result<usize>{count} : Result<usize>{Status::fault("invalid positioned output")};
}

// No byte is placed past the profile's signed offset limit.
template <posix::PositionedWritePolicy Policy, Access A, class Slice = Unbounded>
i64 positioned_rw(
    A& access,
    bool writing,
    i32 fd,
    uptr address,
    usize requested,
    u64 offset,
    u64 limit,
    Slice&& slice = {}
)
{
    const auto& space = access.space();
    const auto* entry = access.description(fd);
    if (!entry)
    {
        return -9;
    }
    auto& total = slice.progress.done;
    if (!slice.progress.append_known)
    {
        slice.progress.append_known = true;
        slice.progress.append =
            writing && Policy == posix::PositionedWritePolicy::linux_append && access.posix().positioned_append(*entry);
    }
    const posix::FileWriteGuard writer(writing ? entry : nullptr);
    if (!writer.status())
    {
        return total ? static_cast<i64>(total) : failure(writer.status());
    }
    const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
    const bool valid = uaccess::user_bounds(address, requested);
    const bool ranges = entry->native_shared_file || (entry->node && entry->node->positioned_range());
    const bool wide = valid && ranges && requested - total > sched::pipe_capacity && !slice.progress.append;
    PositionedBuffer lease(wide);
    auto buffer = lease.select({});
    usize capacity = buffer.empty() ? sched::pipe_capacity : buffer.size();
    do
    {
        usize wanted = requested - total < capacity ? requested - total : capacity;
        const u64 at = offset + total;
        const uptr user = address + total;
        if (at > limit || wanted > limit - at)
        {
            if (at > limit || wanted <= sched::pipe_capacity || sched::pipe_capacity > limit - at)
            {
                return stopped(-75);
            }
            wanted = sched::pipe_capacity;
        }
        if (!valid && !uaccess::user_bounds(user, wanted))
        {
            return stopped(-14);
        }
#ifdef OK_HOST_PATH_METRICS
        ++positioned_calls;
#endif
        const auto moved = [&]() -> Result<usize>
        {
            if constexpr (requires { slice.try_page(*entry, space, writing, user, wanted, usize{}); })
            {
                if (!slice.progress.append)
                {
                    if (auto direct = slice.try_page(*entry, space, writing, user, wanted, static_cast<usize>(at)))
                    {
                        return *direct;
                    }
                }
            }
            return staged_positioned<Policy>(
                access,
                *entry,
                writing,
                user,
                wanted,
                static_cast<usize>(at),
                limit,
                slice.progress,
                buffer,
                ranges
            );
        }();
        if (!moved)
        {
            if (wanted > sched::pipe_capacity
                && (moved.status().code() == StatusCode::no_memory || moved.status().code() == StatusCode::no_space))
            {
                capacity = sched::pipe_capacity;
                continue;
            }
            return stopped(failure(moved.status()));
        }
        const auto count = moved.value();
        if (count > wanted)
        {
            return stopped(-14);
        }
        total += count;
        if (count < wanted)
        {
            break;
        }
    } while (total < requested && !slice.stop());
    return static_cast<i64>(total);
}

// pread64 and pwrite64 (linux_bootstrap::dispatch): the 64-bit offset, the
// descriptor and seekability checks, then the positioned transfer; a
// positioned write honours O_APPEND.
template <lu::Profile Profile, Access A, class Transfer>
i64 linux_positioned_io(A& access, bool writing, const lu::Call& call, Transfer transfer)
{
    using Codec = lu::Codec<Profile>;
    const auto& a = call.arguments;
    constexpr usize first = Codec::profile.aligned_64bit_pairs ? 4 : 3;
    const auto offset = Codec::decode_argument64(call, first);
    if (!offset || static_cast<i64>(offset.value()) < 0)
    {
        return -22;
    }
    const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
    const auto* description = access.description(fd);
    if (!description || !description->used)
    {
        return -9;
    }
    if ((!description->node && !description->native_shared_file) || description->pipe != sched::invalid_description
        || description->console || description->input_console)
    {
        return -29;
    }
    if (writing ? !description->writable : !description->readable)
    {
        return -9;
    }
    if (a[2] > (Codec::word_mask >> 1))
    {
        return -22;
    }
    constexpr u64 limit = Codec::word_mask >> 1;
    if (offset.value() > limit)
    {
        return -75;
    }
    return transfer(fd, static_cast<uptr>(a[1]), static_cast<usize>(a[2]), offset.value(), limit);
}

template <lu::Profile Profile, Access A>
i64 linux_positioned_io(A& access, bool writing, const lu::Call& call)
{
    return linux_positioned_io<Profile>(
        access,
        writing,
        call,
        [&](i32 fd, uptr address, usize size, u64 offset, u64 limit)
        {
            return positioned_rw<
                posix::PositionedWritePolicy::linux_append>(access, writing, fd, address, size, offset, limit);
        }
    );
}

// A copy between two files. An end with an offset of its own (placed) leaves
// its description's position alone; the base of the other end is that position.
struct FileCopy
{
    u64 source_offset{}, target_offset{};
    uptr source_address{}, target_address{}; // Where the caller's offsets go back.
    u8 width{};
    bool big_endian{}, range{}, source_placed{}, target_placed{}, started{}, stream{}, nonblocking{};
    bool target_full{}; // The last refusal came from the target, not from the source pipe.
    sched::SchedulerState* pipe_reader{};
};

[[nodiscard]] inline i64 copy_endpoint_error(const sched::OpenFileDescription* entry, bool range)
{
    if (entry && entry->used && entry->native_shared_file)
    {
        return 0;
    }
    if (!entry || !entry->used || !entry->node || entry->module_file || entry->pipe != sched::invalid_description
        || entry->console || entry->input_console)
    {
        return -22;
    }
    const auto metadata = entry->node->query_metadata();
    if (range && metadata && metadata.value().type == fs::NodeType::directory)
    {
        return -21;
    }
    return metadata && metadata.value().type == fs::NodeType::regular ? 0 : -22;
}

// The bytes from slice.progress.done to `size`. The source is read at its base
// plus the bytes written, so a chunk that was read and not written, or not yet,
// is read again. The caller owns both positions and the target's writer between
// invocations, and moves the source's position at the end (settle_source).
template <class Read, class Slice = Unbounded>
i64 copy_files(
    posix::PosixService& posix,
    const sched::PinnedDescription& pinned_source,
    sched::OpenFileDescription& target,
    FileCopy& copy,
    usize& size,
    u64 limit,
    Read&& read,
    Slice&& slice = {}
)
{
    auto& source = *pinned_source.get();
    auto& total = slice.progress.done;
    const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
    if (!copy.started)
    {
        // One after the other: the two position locks have one rank.
        const auto base = [&](sched::OpenFileDescription& entry, bool writing, bool placed, u64& offset)
        {
            if (!placed)
            {
                const sched::DescriptionPositionGuard position(posix.file_position_lock(&entry, writing));
                offset = entry.offset;
            }
        };
        if (!copy.pipe_reader)
        {
            base(source, false, copy.source_placed, copy.source_offset);
        }
        if (!copy.stream)
        {
            base(target, true, copy.target_placed, copy.target_offset);
        }
        if (copy.range
            && (source.node ? source.node == target.node : source.native_shared_file == target.native_shared_file))
        {
            const auto metadata = posix.fstat(pinned_source);
            if (!metadata)
            {
                return failure(metadata.status());
            }
            const u64 from = copy.source_offset, to = copy.target_offset, end = metadata.value().size;
            const u64 left = from < end ? end - from : 0;
            // It ends where the file ended, not in the bytes it appends.
            size = size < left ? size : static_cast<usize>(left);
            if ((from < to ? to - from : from - to) < size)
            {
                return -22;
            }
        }
        copy.started = true;
    }
    copy.target_full = false;
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer;
    while (total < size)
    {
        const usize wanted = size - total < buffer.size() ? size - total : buffer.size();
        const u64 from = copy.source_offset + total, to = copy.target_offset + total;
        if (from > limit || wanted > limit - from || to > limit || wanted > limit - to)
        {
            return stopped(-75);
        }
        auto chunk = std::span<std::byte>{buffer.data(), wanted};
        const auto got = copy.pipe_reader ? copy.pipe_reader->read_pipe(source.pipe, chunk, true, true)
                                          : read(chunk, static_cast<usize>(from));
        if (!got || !got.value())
        {
            return got ? static_cast<i64>(total) : stopped(failure(got.status()));
        }
        const std::span<const std::byte> bytes{buffer.data(), got.value()};
        if (copy.stream)
        {
            const auto moved = posix.copy_to_stream(target, bytes);
            if (copy.pipe_reader)
            {
                copy.pipe_reader->finish_splice(source.pipe, moved ? moved.value() : 0);
            }
            if (!moved)
            {
                copy.target_full = moved.status().code() == StatusCode::would_block;
                return stopped(failure(moved.status()));
            }
            total += moved.value();
            if (moved.value() < bytes.size() || (total < size && slice.stop()))
            {
                break;
            }
            continue;
        }
        auto write = [&]() -> Result<usize>
        {
            const sched::DescriptionPositionGuard position(
                copy.target_placed ? nullptr : posix.file_position_lock(&target, true)
            );
            const posix::FileWriteGuard writer(&target);
            if (!writer.status())
            {
                return writer.status();
            }
            constexpr auto policy = posix::PositionedWritePolicy::linux_append;
            return copy.target_placed ? posix.pwrite_held<policy>(target, bytes, static_cast<usize>(to), limit, false)
                                      : posix.write_held(target, bytes, false);
        };
        const auto moved = write();
        if (copy.pipe_reader)
        {
            copy.pipe_reader->finish_splice(source.pipe, moved ? moved.value() : 0);
        }
        if (!moved)
        {
            return stopped(failure(moved.status()));
        }
        total += moved.value();
        if (moved.value() < bytes.size() || (total < size && slice.stop()))
        {
            break;
        }
    }
    return static_cast<i64>(total);
}

inline void settle_source(
    sched::DescriptionPositionLock* lock,
    sched::OpenFileDescription& source,
    const FileCopy& copy,
    usize done
)
{
    if (done && !copy.source_placed && !copy.pipe_reader)
    {
        const sched::DescriptionPositionGuard position(lock);
        source.set_position(copy.source_offset + done);
    }
}

// The offsets the caller passed, moved by the bytes copied; the result.
inline i64 store_offsets(const hw::AddressSpace& space, const FileCopy& copy, i64 result)
{
    const auto store = [&](bool placed, uptr address, u64 offset)
    {
        std::array<u8, 8> bytes{};
        const u64 value = offset + static_cast<u64>(result);
        for (usize i = 0; i < copy.width; ++i)
        {
            bytes[i] = static_cast<u8>(value >> (8 * (copy.big_endian ? copy.width - i - 1 : i)));
        }
        return !placed || uaccess::copy_to_user(space, address, bytes.data(), copy.width);
    };
    return result <= 0
                   || (store(copy.source_placed, copy.source_address, copy.source_offset)
                       && store(copy.target_placed, copy.target_address, copy.target_offset))
               ? result
               : -14;
}

// sendfile(out, in, offset, count) and copy_file_range(in, offset, out, offset,
// count, flags) share the same source and offset rules.
template <lu::Profile Profile, class Transfer>
i64 linux_copy_file(
    posix::PosixService& posix,
    const hw::AddressSpace& space,
    const std::array<u64, 6>& a,
    bool range,
    bool wide,
    Transfer transfer,
    sched::SchedulerState* splice = nullptr
)
{
    using Codec = lu::Codec<Profile>;
    const bool paired = range || splice;
    const auto source = posix.pin(static_cast<i32>(static_cast<u32>(a[paired ? 0 : 1])));
    const auto target = posix.pin(static_cast<i32>(static_cast<u32>(a[paired ? 2 : 0])));
    if (!source || !source->used || !target || !target->used || !source->readable || !target->writable)
    {
        return -9;
    }
    const auto pipe = [](const auto& pin)
    {
        return pin->pipe != sched::invalid_description && pin->unix_write_pipe == sched::invalid_description
               && !pin->unix_endpoint;
    };
    const bool reading = splice && pipe(source);
    if (splice)
    {
        if (!a[4])
        {
            return 0;
        }
        if ((a[5] & ~u32{15}) || reading == pipe(target))
        {
            return -22;
        }
        if (a[reading ? 1 : 3])
        {
            return -29;
        }
    }
    if (range && static_cast<u32>(a[5]))
    {
        return -22;
    }
    constexpr u64 limit = Codec::word_mask >> 1;
    const u64 count = a[paired ? 4 : 3] & Codec::word_mask;
    const bool stream =
        !target->unix_datagram && (target->pipe != sched::invalid_description || target->native_tcp_handle);
    if (count > limit)
    {
        return -22;
    }
    if (const auto error = reading ? 0 : copy_endpoint_error(source.get(), range))
    {
        return error;
    }
    if (range || !stream)
    {
        if (const auto error = copy_endpoint_error(target.get(), range))
        {
            return error;
        }
    }
    if (range
        && (source->mount_id != target->mount_id
            || bool(source->native_shared_file) != bool(target->native_shared_file)))
    {
        return -18;
    }
    if (target->flags & posix::o_APPEND)
    {
        return range ? -9 : -22;
    }
    FileCopy copy{
        .source_address = static_cast<uptr>(a[paired ? 1 : 2] & Codec::word_mask),
        .target_address = static_cast<uptr>(paired ? a[3] & Codec::word_mask : 0),
        .width = static_cast<u8>(paired || wide ? 8 : Codec::profile.word_bytes),
        .big_endian = Codec::profile.big_endian,
        .range = range,
        .stream = stream,
        .nonblocking = splice && (a[5] & 2),
        .pipe_reader = reading ? splice : nullptr
    };
    const auto load = [&](uptr address, bool& placed, u64& offset) -> i64
    {
        std::array<u8, 8> bytes{};
        if (!address)
        {
            return 0;
        }
        if (!uaccess::copy_from_user(space, bytes.data(), address, copy.width))
        {
            return -14;
        }
        for (usize i = 0; i < copy.width; ++i)
        {
            offset |= u64{bytes[i]} << (8 * (copy.big_endian ? copy.width - i - 1 : i));
        }
        placed = true;
        return offset >> (8 * copy.width - 1) ? -22 : 0;
    };
    if (const auto error = load(copy.source_address, copy.source_placed, copy.source_offset))
    {
        return error;
    }
    if (const auto error = load(copy.target_address, copy.target_placed, copy.target_offset))
    {
        return error;
    }
    if (!range && count && source.get() == target.get() && !copy.source_placed && !copy.target_placed)
    {
        return -22; // One position cannot be both ends.
    }
    return transfer(source, target, copy, static_cast<usize>(count), limit);
}

// Without a request queue: one invocation, whose position moves at its end.
template <lu::Profile Profile>
i64 linux_copy_file(
    posix::PosixService& posix,
    const hw::AddressSpace& space,
    const std::array<u64, 6>& a,
    bool range,
    bool wide,
    sched::SchedulerState* splice = nullptr
)
{
    return linux_copy_file<Profile>(
        posix,
        space,
        a,
        range,
        wide,
        [&](const auto& source, const auto& target, FileCopy& copy, usize size, u64 limit)
        {
            const auto read = [&](std::span<std::byte> bytes, usize at)
            { return posix.pread(*source.get(), bytes, at); };
            const auto moved = copy_files(posix, source, *target.get(), copy, size, limit, read);
            settle_source(
                posix.file_position_lock(source.get(), false),
                *source.get(),
                copy,
                moved > 0 ? static_cast<usize>(moved) : 0
            );
            return store_offsets(space, copy, moved);
        },
        splice
    );
}

// lseek and _llseek (linux_bootstrap::dispatch): Linux checks the descriptor,
// then SEEK_MAX, then whether the endpoint seeks; SEEK_DATA/SEEK_HOLE are
// refused. _llseek copies the new position out after committing it.
template <lu::Profile Profile, Access A>
i64 linux_lseek(A& access, bool wide, const lu::Call& call)
{
    using Codec = lu::Codec<Profile>;
    using Seek = lu::SeekCodec<Profile>;
    const auto& a = call.arguments;
    const auto fd = static_cast<i32>(static_cast<u32>(a[0]));
    const auto whence = static_cast<u32>(a[wide ? 4 : 2]);
    const auto* description = access.description(fd);
    if (!description)
    {
        return -9;
    }
    // Linux checks fd, then SEEK_MAX, then the endpoint's seek capability.
    if (whence > 4)
    {
        return -22;
    }
    if (description->console || description->input_console || (!description->node && !description->native_shared_file)
        || description->pipe != sched::invalid_description)
    {
        return -29;
    }
    // SEEK_DATA/HOLE require filesystem extent semantics outside this slice.
    if (whence > 2)
    {
        return -22;
    }
    if (whence == 2 && description->node)
    {
        auto metadata = description->node->query_metadata();
        if (!metadata)
        {
            return failure(metadata.status());
        }
        // Directory cookies have no byte-size-relative end in this profile.
        if (metadata.value().type == fs::NodeType::directory)
        {
            return -22;
        }
    }
    const i64 offset = wide ? Seek::wide_offset(a[1], a[2]) : Seek::word_offset(a[1]);
    auto result = access.posix().seek(fd, offset, static_cast<posix::SeekWhence>(whence));
    if (!result)
    {
        return failure(result.status());
    }
    if (!wide)
    {
        // Raw lseek returns native-word off_t. Linux applies this conversion
        // after vfs_llseek; the common service may impose a smaller capacity.
        if constexpr (Codec::profile.word_bytes == 4)
        {
            if (result.value() > 0x7fffffffu)
            {
                return -75;
            }
        }
        return static_cast<i64>(result.value());
    }
    // Linux commits the shared position before copying the result. EFAULT
    // must retain that position; do not preflight or undo the successful seek.
    const auto bytes = Seek::encode(result.value());
    return uaccess::copy_to_user(access.space(), static_cast<uptr>(a[3]), bytes.data(), bytes.size()) ? 0 : -14;
}

// fsync and fdatasync: the descriptor's provider synchronizes; both calls
// map its status alike.
template <Access A>
i64 file_sync(A& access, i32 fd)
{
    const auto status = access.posix().fsync(fd);
    return status ? 0 : failure(status);
}

// The time32 and time64 paths share the same two hardware clock providers.
template <lu::Profile Profile>
i64 linux_clock_record(
    const hw::AddressSpace& space,
    const lu::Call& call,
    bool resolution,
    bool time64,
    u64 monotonic = 0
)
{
    using Codec = lu::Codec<Profile>;
    const auto& a = call.arguments;
    // No suspend accounting, frequency slewing or configured TAI offset.
    // Coarse reads may use full precision.
    const auto clock = static_cast<u32>(a[0]);
    // Reading an alarm clock needs no wake-alarm privilege.
    const auto identity = clock == 5 || clock == 8 || clock == 11                ? 0u
                          : clock == 4 || clock == 6 || clock == 7 || clock == 9 ? 1u
                                                                                 : clock;
    if (identity > 1)
    {
        return -22;
    }
    if (resolution && a[1] == 0)
    {
        return 0;
    }
    // NULL getres validates identity only; output requires a live provider.
    auto now = identity == 1 && !resolution && monotonic ? Result<time::EpochTime>{time::EpochTime{
                                                               static_cast<i64>(monotonic / 1000000000),
                                                               static_cast<u32>(monotonic % 1000000000)
                                                           }}
                                                         : time::public_clock(identity, resolution);
    if (!now)
    {
        return -5;
    }
    const auto format = time64 ? lu::TimeFormat::kernel_timespec : lu::TimeFormat::legacy_timespec;
    std::array<u8, 16> record{};
    const usize size = Codec::timespec_size(format);
    auto status = Codec::encode_timespec({record.data(), size}, format, {now.value().seconds, now.value().nanoseconds});
    if (!status)
    {
        return -75;
    }
    return uaccess::copy_to_user(space, static_cast<uptr>(a[1]), record.data(), size) ? 0 : -14;
}

} // namespace ok::user::linux_file_io
