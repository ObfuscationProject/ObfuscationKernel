#pragma once

#include "ok/abi/linux_user.hpp"
#include "ok/posix/posix.hpp"

#include <bit>

namespace ok::abi::linux_user
{
enum class StatLayout : u8
{
    statx,
    kernel_stat
};

// Format-only candidate. Callers supply one checked FileStatus snapshot and
// own the user-copy boundary. This codec performs no lookup, sampling or I/O.
template <Profile Target>
requires SupportedProfile<Target>
struct StatCodec final
{
    static constexpr bool has_kernel_stat =
        Target == Profile::x86_64 || Target == Profile::aarch64 || Target == Profile::rv64;

    static constexpr usize size(StatLayout layout)
    {
        if (layout == StatLayout::statx)
        {
            return 256;
        }
        if (layout == StatLayout::kernel_stat && has_kernel_stat)
        {
            return Target == Profile::x86_64 ? 144 : 128;
        }
        return 0;
    }

    [[nodiscard]] static Result<usize> encode(const posix::FileStatus& status, StatLayout layout, std::span<u8> out)
    {
        if (layout != StatLayout::statx && layout != StatLayout::kernel_stat)
        {
            return Status::invalid_argument("unknown Linux stat layout");
        }
        const usize length = size(layout);
        if (!length)
        {
            return Status::unsupported("Linux legacy stat layout unavailable");
        }
        if (out.size() != length)
        {
            return Status::invalid_argument("Linux stat output size");
        }
        if (auto checked = validate(status); !checked)
        {
            return checked;
        }
        if (layout == StatLayout::kernel_stat)
        {
            if (status.attributes.device.major > 0xfff || status.attributes.device.minor > 0xfffff
                || status.attributes.special.major > 0xfff || status.attributes.special.minor > 0xfffff)
            {
                return Status::overflow("Linux stat device number");
            }
            if (static_cast<u64>(status.size) > 0x7fffffffffffffffull || status.blocks > 0x7fffffffffffffffull)
            {
                return Status::overflow("Linux signed stat size or block count");
            }
            if constexpr (Target != Profile::x86_64)
            {
                if (status.block_size > 0x7fffffffu)
                {
                    return Status::overflow("Linux signed stat block size");
                }
            }
        }
        // All fallible checks precede the first store. Clear ABI padding too.
        __builtin_memset(out.data(), 0, length);
        const auto put = [&](usize offset, auto value)
        {
            if constexpr (Codec<Target>::profile.big_endian != (std::endian::native == std::endian::big))
            {
                value = std::byteswap(value);
            }
            __builtin_memcpy(out.data() + offset, &value, sizeof(value));
        };
        const auto& attributes = status.attributes;
        // st_rdev: a device node's own number, zero for everything else.
        const auto special =
            attributes.has(fs::Attribute::special_device) ? attributes.special : fs::FilesystemDevice{};
        const auto stamp = [&](usize offset, usize width, const fs::EpochTimestamp& time)
        {
            put(offset, static_cast<u64>(time.seconds));
            if (width == 4)
            {
                put(offset + 8, static_cast<u32>(time.nanoseconds));
            }
            else
            {
                put(offset + 8, static_cast<u64>(time.nanoseconds));
            }
        };
        if (layout == StatLayout::statx)
        {
            // Volatile shared files have no admitted epoch timestamps or device identity.
            // Statx reports only fields supplied by that explicit provider.
            // Anonymous inodes report the same fields.
            const bool mounted = status.mount_id != fs::VirtualFileSystem::automatic_mount_id;
            put(0,
                static_cast<u32>(
                    status.provider == posix::FileStatusProvider::volatile_shared_file
                            || status.provider == posix::FileStatusProvider::anonymous_pipe
                            || status.provider == posix::FileStatusProvider::anonymous_inode
                            || status.provider == posix::FileStatusProvider::mqueue
                            || status.provider == posix::FileStatusProvider::anonymous_socket
                        ? 0x71f
                    : mounted ? 0x17ff
                              : 0x7ff
                ));
            if (mounted)
            {
                put(144, static_cast<u64>(status.mount_id));
            }
            put(4, static_cast<u32>(status.block_size));
            put(16, static_cast<u32>(status.link_count));
            put(20, static_cast<u32>(status.uid));
            put(24, static_cast<u32>(status.gid));
            put(28, static_cast<u16>(status.mode));
            put(32, static_cast<u64>(attributes.inode));
            put(40, static_cast<u64>(status.size));
            put(48, static_cast<u64>(status.blocks));
            stamp(64, 4, attributes.access);
            stamp(96, 4, attributes.change);
            stamp(112, 4, attributes.modification);
            put(128, static_cast<u32>(special.major));
            put(132, static_cast<u32>(special.minor));
            put(136, static_cast<u32>(attributes.device.major));
            put(140, static_cast<u32>(attributes.device.minor));
        }
        else
        {
            // Linux new_encode_dev.
            const auto encode_device = [](fs::FilesystemDevice number)
            {
                const u64 minor = number.minor;
                return (minor & 255) | (u64{number.major} << 8) | ((minor & ~u64{255}) << 12);
            };
            put(0, static_cast<u64>(encode_device(attributes.device)));
            put(8, static_cast<u64>(attributes.inode));
            if constexpr (Target == Profile::x86_64)
            {
                put(16, static_cast<u64>(status.link_count));
                put(24, static_cast<u32>(status.mode));
                put(28, static_cast<u32>(status.uid));
                put(32, static_cast<u32>(status.gid));
                put(40, static_cast<u64>(encode_device(special)));
                put(56, static_cast<u64>(status.block_size));
            }
            else
            {
                put(16, static_cast<u32>(status.mode));
                put(20, static_cast<u32>(status.link_count));
                put(24, static_cast<u32>(status.uid));
                put(28, static_cast<u32>(status.gid));
                put(32, static_cast<u64>(encode_device(special)));
                put(56, static_cast<u32>(status.block_size));
            }
            put(48, static_cast<u64>(status.size));
            put(64, static_cast<u64>(status.blocks));
            stamp(72, 8, attributes.access);
            stamp(88, 8, attributes.modification);
            stamp(104, 8, attributes.change);
        }
        return length;
    }

private:
    static Status validate(const posix::FileStatus& status)
    {
        // An anon_inode-style status (an anonymous module file): no file type
        // bits, no device identity, no epoch timestamps.
        if (status.provider == posix::FileStatusProvider::anonymous_inode)
        {
            const auto& a = status.attributes;
            if ((status.mode & ~0777u) || status.size || !a.has(fs::Attribute::inode) || !a.inode
                || a.has(fs::Attribute::special_device) || a.device.major || a.device.minor)
            {
                return Status::unsupported("Linux anonymous inode metadata unavailable");
            }
            return Status::success();
        }
        if (status.provider == posix::FileStatusProvider::anonymous_pipe)
        {
            const auto& a = status.attributes;
            if (status.type != fs::NodeType::device || status.mode != (fs::mode_fifo | 0600u) || status.size
                || status.blocks || status.link_count != 1 || !a.has(fs::Attribute::inode) || !a.inode
                || !a.has(fs::Attribute::blocks512) || a.has(fs::Attribute::special_device))
            {
                return Status::unsupported("invalid anonymous pipe identity");
            }
            return {};
        }
        if (status.provider == posix::FileStatusProvider::anonymous_socket)
        {
            const auto& a = status.attributes;
            if (status.type != fs::NodeType::socket || status.mode != (fs::mode_socket | 0777u) || status.size
                || status.blocks || status.link_count != 1 || !a.has(fs::Attribute::inode) || !a.inode
                || a.has(fs::Attribute::special_device) || a.device.major || a.device.minor)
            {
                return Status::unsupported("invalid socket identity");
            }
            return {};
        }
        const u32 mode_type = status.mode & 0170000u;
        const bool type_matches = (status.type == fs::NodeType::regular && mode_type == 0100000u)
                                  || (status.type == fs::NodeType::directory && mode_type == 0040000u)
                                  || (status.type == fs::NodeType::symlink && mode_type == 0120000u)
                                  || (status.type == fs::NodeType::fifo && mode_type == fs::mode_fifo)
                                  || (status.type == fs::NodeType::socket && mode_type == fs::mode_socket)
                                  || (status.type == fs::NodeType::device && mode_type == fs::mode_character_device);
        if (!type_matches)
        {
            return Status::unsupported("Linux stat provider type unavailable");
        }
        const auto& a = status.attributes;
        if (a.has(fs::Attribute::special_device) && status.type != fs::NodeType::device)
        {
            return Status::unsupported("Linux stat device number on a non-device node");
        }
        if (!a.has(fs::Attribute::blocks512))
        {
            return Status::unsupported("Linux stat allocated-512 count unavailable");
        }
        if (static_cast<u64>(status.size) > 0x7fffffffffffffffull || status.blocks > 0x7fffffffffffffffull
            || status.block_size > 0x7fffffffu)
        {
            return Status::overflow("Linux stat libc field representability");
        }
        if (status.provider == posix::FileStatusProvider::mqueue)
        {
            constexpr u32 fields = static_cast<u32>(fs::Attribute::inode) | static_cast<u32>(fs::Attribute::blocks512);
            if (status.type != fs::NodeType::regular || (status.mode & ~0777u) != 0100000u || status.size != 80
                || status.blocks || status.link_count > 1 || a.valid != fields || !a.inode || a.device.major
                || a.device.minor)
            {
                return Status::unsupported("invalid queue identity");
            }
            return {};
        }
        if (status.provider == posix::FileStatusProvider::volatile_shared_file)
        {
            constexpr u32 fields = static_cast<u32>(fs::Attribute::inode) | static_cast<u32>(fs::Attribute::blocks512);
            if (status.type != fs::NodeType::regular || status.mode != fs::mode_for(fs::NodeType::regular, 0600u)
                || status.link_count || status.block_size != 4096 || status.blocks % 8
                || status.blocks / 8 > status.size / 4096 + (status.size % 4096 != 0) || a.valid != fields || !a.inode
                || a.device.major || a.device.minor)
            {
                return Status::unsupported("Linux volatile shared file metadata unavailable");
            }
            for (const auto* time : {&a.access, &a.modification, &a.change})
            {
                if (time->source != fs::TimestampSource::unavailable || time->seconds || time->nanoseconds)
                {
                    return Status::unsupported("Linux volatile shared file has no epoch provenance");
                }
            }
            return Status::success();
        }
        if (status.provider != posix::FileStatusProvider::filesystem)
        {
            return Status::unsupported("Linux stat provider provenance unavailable");
        }
        if (!a.has(fs::Attribute::inode) || !a.inode || !a.has(fs::Attribute::device)
            || (!a.device.major && !a.device.minor) || !a.has(fs::Attribute::access_time)
            || !a.has(fs::Attribute::modification_time) || !a.has(fs::Attribute::change_time))
        {
            return Status::unsupported("Linux stat basic provider fields unavailable");
        }
        if (status.mode > 0xffffu)
        {
            return Status::overflow("Linux stat mode width");
        }
        for (const auto* time : {&a.access, &a.modification, &a.change})
        {
            if (time->source != fs::TimestampSource::readonly_ext4
                && time->source != fs::TimestampSource::maintained_ext4
                && time->source != fs::TimestampSource::kernel_fixed
                && time->source != fs::TimestampSource::maintained_ram)
            {
                return Status::unsupported("Linux stat epoch provenance unavailable");
            }
            if (time->nanoseconds >= 1000000000u)
            {
                return Status::io_error("Linux stat malformed provider nanoseconds");
            }
        }
        if (a.access.source != a.modification.source || a.access.source != a.change.source)
        {
            return Status::unsupported("Linux stat mixed provider provenance");
        }
        return Status::success();
    }
};
} // namespace ok::abi::linux_user
