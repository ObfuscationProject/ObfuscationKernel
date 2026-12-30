#include "ok/fs/volume.hpp"

#include "ok/fs/ext4/layout.hpp"
#include "ok/fs/fat_fs.hpp"
#include "ok/fs/iso9660.hpp"

namespace ok::fs
{
Result<VolumeType> probe_volume(driver::BlockDevice& device)
{
    const auto g = device.geometry();
    if (!g.block_count || g.block_size < 512 || g.block_size > 4096 || (g.block_size & (g.block_size - 1)))
    {
        return Status::invalid_argument();
    }
    const block::PatientDevice disk(&device);
    FatVolume fat;
    auto st = fat.mount(device);
    if (st)
    {
        auto info = fat.info();
        if (!info)
        {
            return info.status();
        }
        if (info.value().variant == FatVariant::exfat)
        {
            return VolumeType::exfat;
        }
        if (info.value().cluster_count >= 65525)
        {
            return VolumeType::fat32;
        }
    }
    else if (st.code() != StatusCode::invalid_argument)
    {
        return st;
    }

    std::array<std::byte, 4096> data{};
    const auto block = std::span{data}.first(g.block_size);
    if (g.block_count > 1024 / g.block_size)
    {
        if (auto s = disk.read_blocks(1024 / g.block_size, block); !s)
        {
            return s;
        }
        const auto* sb = data.data() + 1024 % g.block_size;
        if (sb[56] == std::byte{0x53} && sb[57] == std::byte{0xef} && sb[24] <= std::byte{6} && sb[25] == std::byte{}
            && sb[26] == std::byte{} && sb[27] == std::byte{} && (sb[96] & std::byte{0x40}) != std::byte{})
        {
            return VolumeType::ext4;
        }
    }
    for (u32 i = 16; i < 80; ++i)
    {
        const u32 at = i * 2048;
        if (at / g.block_size >= g.block_count)
        {
            break;
        }
        if (auto s = disk.read_blocks(at / g.block_size, block); !s)
        {
            return s;
        }
        const auto* d = data.data() + at % g.block_size;
        if (__builtin_memcmp(d + 1, "CD001", 5) || d[6] != std::byte{1} || d[0] == std::byte{255})
        {
            break;
        }
        if (d[0] == std::byte{1})
        {
            return VolumeType::iso9660;
        }
    }
    return Status::unsupported("unknown volume");
}

Result<Node*> mount_volume(driver::BlockDevice& device, VolumeProviders providers, bool writable, MediaOptions options)
{
    auto kind = probe_volume(device);
    if (!kind)
    {
        return kind.status();
    }
    switch (kind.value())
    {
        case VolumeType::fat32:
        case VolumeType::exfat:
            if (!providers.fat)
            {
                break;
            }
            if (auto st = providers.fat->mount(device, writable, options); !st)
            {
                return st;
            }
            return providers.fat->root();
        case VolumeType::iso9660:
            if (!providers.iso)
            {
                break;
            }
            if (writable)
            {
                return Status::denied("ISO 9660 is read only");
            }
            if (auto st = providers.iso->mount(device, options); !st)
            {
                return st;
            }
            return providers.iso->root();
        case VolumeType::ext4:
            if (!providers.ext4)
            {
                break;
            }
            if (auto st = providers.ext4->mount(device, writable); !st)
            {
                return st;
            }
            return providers.ext4->root();
    }
    return Status::unsupported("missing filesystem provider");
}
} // namespace ok::fs
