#pragma once
#include "ok/driver/driver.hpp"
#include "ok/fs/media.hpp"

namespace ok::fs
{
class FatFileSystem;
class IsoFileSystem;
class Ext4FileSystem;

enum class VolumeType : u8
{
    fat32,
    exfat,
    iso9660,
    ext4
};

// Provider storage and device must outlive the attachment and every open reference.
struct VolumeProviders
{
    FatFileSystem* fat{};
    IsoFileSystem* iso{};
    Ext4FileSystem* ext4{};
};

Result<VolumeType> probe_volume(driver::BlockDevice& device);
Result<Node*> mount_volume(
    driver::BlockDevice& device,
    VolumeProviders providers,
    bool writable = false,
    MediaOptions options = {}
);
} // namespace ok::fs
