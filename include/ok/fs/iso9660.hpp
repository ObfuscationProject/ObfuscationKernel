#pragma once
#include "ok/block/patient_device.hpp"
#include "ok/driver/driver.hpp"
#include "ok/fs/media.hpp"

namespace ok::fs
{
class IsoFileSystem;

class IsoNode final : public Node
{
public:
    std::string_view name() const override
    {
        return name_.view();
    }

    Metadata metadata() const override
    {
        return metadata_;
    }

    Result<u64> size64() const override
    {
        return size_;
    }

    const void* filesystem_identity() const override
    {
        return fs_;
    }

    Result<FileBuffer> read(usize offset, usize count) const override;

    Result<usize> read_chunk(usize offset, std::span<std::byte> out) const override
    {
        return read64(offset, out);
    }

    Result<usize> read64(u64 offset, std::span<std::byte> out) const override;
    Result<usize> read_link(std::span<std::byte> out) const override;
    Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;
    Result<DirectoryListing> list_from(usize start, DirectoryReadIntent = DirectoryReadIntent::access) const override;
    Result<PathString> directory_path(const Node& root) const override;
    Result<FilesystemStatistics> filesystem_statistics() const override;
    Node* lookup(std::string_view name) override;

    Status write(usize, std::span<const std::byte>) override
    {
        return Status::denied();
    }

    Status create(std::string_view, NodeType) override
    {
        return Status::denied();
    }

    Status chmod(u32) override
    {
        return Status::denied();
    }

    Status chown(u32, u32) override
    {
        return Status::denied();
    }

private:
    friend class IsoFileSystem;
    IsoFileSystem* fs_{};
    FixedString<name_capacity> name_{};
    Metadata metadata_{};
    u64 size_{};
    u32 parent_{}, first_{}, count_{}, link_offset_{};
    Result<DirectoryListing> entries(usize start, bool paged) const;
};

class IsoFileSystem final
{
public:
    static constexpr usize max_nodes = 256, max_extents = 1024;
    Status mount(driver::BlockDevice& device, MediaOptions options = {});

    Node* root()
    {
        return mounted_ ? &nodes_[0] : nullptr;
    }

    bool joliet() const
    {
        return joliet_;
    }

    bool rock_ridge() const
    {
        return ridge_;
    }

    std::string_view label() const
    {
        return label_.view();
    }

private:
    friend class IsoNode;

    struct Extent
    {
        u32 block{}, size{};
    };
    struct Extensions;
    Status scan(IsoNode& directory);
    Status record(std::span<const std::byte> bytes, Extent& extent) const;
    Status system_use(std::span<const std::byte> area, Extensions& info) const;
    Status read(u64 at, std::span<std::byte> out) const;
    Status read(const IsoNode& node, u64 at, std::span<std::byte> out) const;
    void initialize(IsoNode& node, u32 parent, NodeType type);
    smp::ServingGate<smp::LockRank::fs_provider> gate_{};
    block::PatientDevice device_{};
    MediaOptions options_{};
    u64 bytes_{};
    u32 block_size_{}, used_{}, extent_count_{}, link_bytes_{}, skip_{}, budget_{65536};
    bool mounted_{}, joliet_{}, ridge_{}, cache_busy_{};
    FixedString<100> label_{};
    std::array<IsoNode, max_nodes> nodes_{};
    std::array<Extent, max_extents> extents_{};
    std::array<char, 16384> links_{};
    memory::ChargeAccount pages_{64};
    std::array<FilePageCache, max_nodes> caches_{};
};
} // namespace ok::fs
