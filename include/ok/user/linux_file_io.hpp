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

// A read or write of `requested` bytes at the description's position, staged
// through one buffer of pipe_capacity bytes. `copy(done, bytes)` moves one
// chunk between the buffer and the caller's memory, `done` bytes into the
// request. The description's position lock is held across every chunk and the
// copies between them, so the call covers one contiguous range of the file
// while other CPUs use the same description (Linux holds f_pos_lock the same
// way). A copy that meets a copy-on-write page resolves it under the caller's
// mm (ok/user/uaccess.hpp), which ranks above the position lock.
//
// As on Linux the call stops at the first short chunk, and an error or a bad
// address after some bytes moved reports those bytes. The file's writer gate
// keeps that prefix together across independent opens, including O_APPEND.
// `would_block` reports a provider that asked to wait (the caller decides
// whether its thread blocked).
template <Access A, class Copy>
i64 staged_rw(A& access, bool writing, i32 fd, usize requested, bool& would_block, Copy&& copy)
{
    would_block = false;
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer{};
    const auto chunk_of = [&](usize done)
    { return requested - done < buffer.size() ? requested - done : buffer.size(); };
    if (writing && !copy(usize{0}, std::span<std::byte>{buffer.data(), chunk_of(0)}))
    {
        return -14;
    }
    auto* const entry = access.description(fd);
    auto* const position_lock = access.posix().file_position_lock(entry, writing);
    if (!position_lock)
    {
        return failure(Status::invalid_argument("file descriptor does not support this transfer"));
    }
    const sched::DescriptionPositionGuard position(position_lock);
    const posix::FileWriteGuard writer(writing ? entry : nullptr);
    if (!writer.status())
    {
        return failure(writer.status());
    }
    usize total = 0;
    do
    {
        const std::span<std::byte> chunk{buffer.data(), chunk_of(total)};
        if (writing && total && !copy(total, chunk))
        {
            break;
        }
        const auto moved = writing ? access.posix().write_held(*entry, chunk) : access.posix().read_held(*entry, chunk);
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
    } while (total < requested);
    return static_cast<i64>(total);
}

// read(2) and write(2) of a file: one buffer of the caller.
template <Access A>
i64 regular_rw(A& access, bool writing, i32 fd, uptr address, usize requested, bool& would_block)
{
    const auto& space = access.space();
    const usize first = requested < sched::pipe_capacity ? requested : sched::pipe_capacity;
    if (!writing && !uaccess::user_range(space, address, first, true))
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
        }
    );
}

// readv(2) and writev(2) of a file: the caller's ranges as one request. The
// caller has checked every range and that their sum fits a signed word.
template <Access A, class Vector>
i64 vectored_rw(A& access, bool writing, i32 fd, std::span<const Vector> vectors, bool& would_block)
{
    const auto& space = access.space();
    usize requested = 0;
    for (const auto& vector : vectors)
    {
        requested += vector.length;
    }
    // The range that holds byte `start` of the request: chunks move forward.
    usize index = 0;
    usize start = 0;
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
        }
    );
}

// pread(2) and pwrite(2) of a file at `offset`, staged as read and write are
// but without the description's position. No byte is placed past `limit`.
template <posix::PositionedWritePolicy Policy, Access A>
i64 positioned_rw(A& access, bool writing, i32 fd, uptr address, usize requested, u64 offset, u64 limit)
{
    const auto& space = access.space();
    const auto* entry = access.description(fd);
    if (!entry)
    {
        return -9;
    }
    const bool append =
        writing && Policy == posix::PositionedWritePolicy::linux_append && access.posix().positioned_append(*entry);
    const posix::FileWriteGuard writer(writing ? entry : nullptr);
    if (!writer.status())
    {
        return failure(writer.status());
    }
    alignas(16) std::array<std::byte, sched::pipe_capacity> buffer{};
    usize total = 0;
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
            writing ? access.posix().template pwrite_held<Policy>(*entry, chunk, static_cast<usize>(at), limit, append)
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
    } while (total < requested);
    return static_cast<i64>(total);
}

// pread64 and pwrite64 (linux_bootstrap::dispatch): the 64-bit offset, the
// descriptor and seekability checks, then the positioned transfer; a
// positioned write honours O_APPEND.
template <lu::Profile Profile, Access A>
i64 linux_positioned_io(A& access, bool writing, const lu::Call& call)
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
    return positioned_rw<posix::PositionedWritePolicy::linux_append>(
        access,
        writing,
        fd,
        static_cast<uptr>(a[1]),
        static_cast<usize>(a[2]),
        offset.value(),
        limit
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
