#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_seek.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/time/public_clock.hpp"
#include "ok/user/uaccess.hpp"

#include <array>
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
    bool append{}, append_known{};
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
// invocations. Only a fully copied chunk advances the saved cursor.
template <Access A, class Copy, class Slice = Unbounded>
i64 staged_rw(A& access, bool writing, i32 fd, usize requested, bool& would_block, Copy&& copy, Slice&& slice = {})
{
    auto& total = slice.progress.done;
    const auto first = total;
    const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
    would_block = false;
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer{};
    const auto chunk_of = [&](usize done)
    { return requested - done < buffer.size() ? requested - done : buffer.size(); };
    if (writing && !copy(first, std::span<std::byte>{buffer.data(), chunk_of(first)}))
    {
        return stopped(-14);
    }
    auto* const entry = access.description(fd);
    auto* const position_lock = access.posix().file_position_lock(entry, writing);
    if (!position_lock)
    {
        return stopped(failure(Status::invalid_argument("file descriptor does not support this transfer")));
    }
    const sched::DescriptionPositionGuard position(position_lock);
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
        const std::span<std::byte> chunk{buffer.data(), chunk_of(total)};
        if (writing && total != first && !copy(total, chunk))
        {
            break;
        }
        const auto moved = writing ? access.posix().write_held(*entry, chunk, slice.progress.append)
                                   : access.posix().read_held(*entry, chunk);
        if (!moved)
        {
            if (total)
            {
                break;
            }
            would_block = moved.status().code() == StatusCode::would_block;
            return failure(moved.status());
        }
        const auto count = moved.value();
        if (count > chunk.size() || (!writing && !copy(total, chunk.first(count))))
        {
            return total ? static_cast<i64>(total) : -14;
        }
        if (!writing)
        {
            entry->offset += count;
        }
        total += count;
        if (count < chunk.size())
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
    const usize first = requested < sched::pipe_capacity ? requested : sched::pipe_capacity;
    if (!writing && !slice.progress.done && !uaccess::user_range(space, address, first, true))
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
        [&](usize done, std::span<std::byte> bytes)
        {
            return writing ? uaccess::copy_from_user(space, bytes.data(), address + done, bytes.size())
                           : uaccess::copy_to_user(space, address + done, bytes.data(), bytes.size());
        },
        slice
    );
}

// readv(2) and writev(2) of a file: the caller's ranges as one request. The
// caller has checked every range and that their sum fits a signed word.
template <Access A, class Vector, class Slice = Unbounded>
i64 vectored_rw(A& access, bool writing, i32 fd, std::span<const Vector> vectors, bool& would_block, Slice&& slice = {})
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
        [&](usize done, std::span<std::byte> bytes)
        {
            for (usize copied = 0; copied < bytes.size();)
            {
                const usize at = done + copied;
                while (at - start >= vectors[index].length)
                {
                    start += vectors[index++].length;
                }
                const usize inside = at - start;
                const usize room = vectors[index].length - inside;
                const usize count = bytes.size() - copied < room ? bytes.size() - copied : room;
                const uptr user = vectors[index].base + inside;
                if (!(writing ? uaccess::copy_from_user(space, bytes.data() + copied, user, count)
                              : uaccess::copy_to_user(space, user, bytes.data() + copied, count)))
                {
                    return false;
                }
                copied += count;
            }
            return true;
        },
        slice
    );
}

// pread(2) and pwrite(2) of a file at `offset`, staged as read and write are
// but without the description's position. No byte is placed past `limit`.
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
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer{};
    do
    {
        const usize wanted = requested - total < buffer.size() ? requested - total : buffer.size();
        const u64 at = offset + total;
        const uptr user = address + total;
        const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
        // Bound the admitted endpoint even when hosted models have wider usize.
        if (at > limit || wanted > limit - at)
        {
            return stopped(-75);
        }
        if (writing ? !uaccess::copy_from_user(space, buffer.data(), user, wanted)
                    : !uaccess::user_range(space, user, wanted, true))
        {
            return stopped(-14);
        }
        const std::span<std::byte> chunk{buffer.data(), wanted};
        const auto moved =
            writing
                ? access.posix()
                      .template pwrite_held<Policy>(*entry, chunk, static_cast<usize>(at), limit, slice.progress.append)
                : access.posix().pread(*entry, chunk, static_cast<usize>(at));
        if (!moved)
        {
            return stopped(failure(moved.status()));
        }
        const auto count = moved.value();
        if (count > wanted || (!writing && !uaccess::copy_to_user(space, user, buffer.data(), count)))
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

// One end of a copy between files: its own position, or an offset the caller
// passed, which moves in its place.
struct CopyEnd
{
    sched::OpenFileDescription* entry{};
    std::optional<u64> offset{};
};

inline constexpr usize maximum_file_copy = 64 * 1024;

[[nodiscard]] inline bool copies(const sched::OpenFileDescription* entry)
{
    if (!entry || !entry->used || !entry->node || entry->module_file || entry->pipe != sched::invalid_description
        || entry->console || entry->input_console)
    {
        return false;
    }
    const auto metadata = entry->node->query_metadata();
    return metadata && metadata.value().type == fs::NodeType::regular;
}

// sendfile and copy_file_range between regular files. A call moves at most
// maximum_file_copy bytes, as it may on Linux, so the kernel lock is not held for
// a whole file. A chunk that was read and not written is given back.
inline i64 copy_between(posix::PosixService& posix, CopyEnd& in, CopyEnd& out, usize requested, u64 limit)
{
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer{};
    usize total = 0;
    requested = requested < maximum_file_copy ? requested : maximum_file_copy;
    while (total < requested)
    {
        const std::span<std::byte> chunk{
            buffer.data(),
            requested - total < buffer.size() ? requested - total : buffer.size()
        };
        const auto stopped = [&](i64 error) { return total ? static_cast<i64>(total) : error; };
        for (const auto* end : {&in, &out})
        {
            if (end->offset && (*end->offset > limit || chunk.size() > limit - *end->offset))
            {
                return stopped(-75);
            }
        }
        // The two position locks have one rank, so they are never held together.
        Result<usize> read = usize{0};
        if (in.offset)
        {
            read = posix.pread(*in.entry, chunk, static_cast<usize>(*in.offset));
        }
        else
        {
            const sched::DescriptionPositionGuard position(posix.file_position_lock(in.entry, false));
            read = posix.read_held(*in.entry, chunk);
            in.entry->offset += read ? read.value() : 0;
        }
        if (!read || !read.value())
        {
            return read ? static_cast<i64>(total) : stopped(failure(read.status()));
        }
        const std::span<const std::byte> bytes{buffer.data(), read.value()};
        Result<usize> written = usize{0};
        {
            const sched::DescriptionPositionGuard position(
                out.offset ? nullptr : posix.file_position_lock(out.entry, true)
            );
            const posix::FileWriteGuard writer(out.entry);
            written = !writer.status() ? Result<usize>{writer.status()}
                      : out.offset     ? posix.pwrite_held<posix::PositionedWritePolicy::linux_append>(
                                             *out.entry,
                                             bytes,
                                             static_cast<usize>(*out.offset),
                                             limit,
                                             false
                                         )
                                       : posix.write_held(*out.entry, bytes, false);
        }
        const usize count = written ? written.value() : 0;
        if (in.offset)
        {
            *in.offset += count;
        }
        else if (count < bytes.size())
        {
            const sched::DescriptionPositionGuard position(posix.file_position_lock(in.entry, false));
            in.entry->offset -= bytes.size() - count;
        }
        if (out.offset)
        {
            *out.offset += count;
        }
        total += count;
        if (!written)
        {
            return stopped(failure(written.status()));
        }
        if (count < bytes.size())
        {
            break;
        }
    }
    return static_cast<i64>(total);
}

// sendfile(out, in, offset, count) and copy_file_range(in, offset, out, offset,
// count, flags). A pipe, a socket or a device at either end returns EINVAL, and
// the caller copies with read and write.
template <lu::Profile Profile>
i64 linux_copy_file(
    posix::PosixService& posix,
    const hw::AddressSpace& space,
    const std::array<u64, 6>& a,
    bool range,
    bool wide
)
{
    using Codec = lu::Codec<Profile>;
    const usize width = range || wide ? 8 : Codec::profile.word_bytes;
    const auto in_pin = posix.pin(static_cast<i32>(static_cast<u32>(a[range ? 0 : 1])));
    const auto out_pin = posix.pin(static_cast<i32>(static_cast<u32>(a[range ? 2 : 0])));
    CopyEnd in{in_pin.get()}, out{out_pin.get()};
    if (!in.entry || !in.entry->used || !out.entry || !out.entry->used || !in.entry->readable || !out.entry->writable)
    {
        return -9;
    }
    if (range && static_cast<u32>(a[5]))
    {
        return -22;
    }
    constexpr u64 limit = Codec::word_mask >> 1;
    const u64 count = a[range ? 4 : 3] & Codec::word_mask;
    if (count > limit || !copies(in.entry) || !copies(out.entry))
    {
        return -22;
    }
    if (out.entry->flags & posix::o_APPEND)
    {
        return range ? -9 : -22;
    }
    const auto load = [&](u64 address, CopyEnd& end) -> i64
    {
        std::array<u8, 8> bytes{};
        if (!address)
        {
            return 0;
        }
        if (!uaccess::copy_from_user(space, bytes.data(), static_cast<uptr>(address), width))
        {
            return -14;
        }
        u64 value = 0;
        for (usize i = 0; i < width; ++i)
        {
            value |= u64{bytes[i]} << (8 * (Codec::profile.big_endian ? width - i - 1 : i));
        }
        if (value >> (8 * width - 1))
        {
            return -22;
        }
        end.offset = value;
        return 0;
    };
    const u64 in_address = a[range ? 1 : 2] & Codec::word_mask, out_address = range ? a[3] & Codec::word_mask : 0;
    for (const auto error : {load(in_address, in), load(out_address, out)})
    {
        if (error)
        {
            return error;
        }
    }
    if (in.entry->node == out.entry->node)
    {
        const u64 from = in.offset.value_or(in.entry->offset), to = out.offset.value_or(out.entry->offset);
        if (in.entry == out.entry || (from < to ? to - from : from - to) < count)
        {
            return -22;
        }
    }
    const auto moved = copy_between(posix, in, out, static_cast<usize>(count), limit);
    const auto store = [&](u64 address, const CopyEnd& end)
    {
        std::array<u8, 8> bytes{};
        for (usize i = 0; address && i < width; ++i)
        {
            bytes[i] = static_cast<u8>(*end.offset >> (8 * (Codec::profile.big_endian ? width - i - 1 : i)));
        }
        return !address || uaccess::copy_to_user(space, static_cast<uptr>(address), bytes.data(), width);
    };
    if (moved > 0 && !(store(in_address, in) && store(out_address, out)))
    {
        return -14;
    }
    return moved;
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

// clock_gettime and clock_getres in all their time32/time64 variants: clock
// identities 0 (realtime) and 1 (monotonic); a NULL getres record validates
// the identity only.
template <lu::Profile Profile>
i64 linux_clock_record(const hw::AddressSpace& space, const lu::Call& call, bool resolution, bool time64)
{
    using Codec = lu::Codec<Profile>;
    const auto& a = call.arguments;
    const auto identity = static_cast<u32>(a[0]);
    if (identity > 1)
    {
        return -22;
    }
    if (resolution && a[1] == 0)
    {
        return 0;
    }
    // NULL getres validates identity only; output requires a live provider.
    auto now = time::public_clock(identity, resolution);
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
