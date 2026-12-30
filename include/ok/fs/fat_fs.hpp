#pragma once
#include "ok/fs/fat.hpp"
#include "ok/fs/media.hpp"

namespace ok::fs
{
namespace notify
{
struct Change;
} // namespace notify
class FatFileSystem;

struct FatChain
{
    u32 head{}, tail{}, count{};
};

// Borrowed identities remain stable; unexposed retired nodes can be recycled.
class FatNode final : public Node
{
public:
    std::string_view name() const override
    {
        return name_.view();
    }

    Metadata metadata() const override;
    Result<Metadata> query_metadata() const override;
    Result<FileBuffer> read(usize offset, usize count) const override;
    Status write(usize offset, std::span<const std::byte> bytes) override;
    Status truncate(usize size) override;

    Result<usize> read_chunk(usize offset, std::span<std::byte> out) const override
    {
        return read64(offset, out.first(out.size() < positioned_bytes ? out.size() : positioned_bytes));
    }

    [[nodiscard]] bool positioned_range() const override
    {
        return true;
    }

    Result<usize> read_positioned(usize offset, std::span<std::byte> out) const override
    {
        return read_chunk(offset, out);
    }

    [[nodiscard]] bool reuse_lookup_metadata() const override
    {
        return true;
    }

    Result<u64> size64() const override;
    Result<EpochTimestamp> creation_time() const;
    Result<usize> read64(u64 offset, std::span<std::byte> out) const override;
    Status write64(u64 offset, std::span<const std::byte> bytes) override;
    Status truncate64(u64 size) override;
    Result<usize> append(std::span<const std::byte> bytes) override;
    Status set_times(TimestampChange access, TimestampChange modification) override;
    Status rename(std::string_view old_name, Node& destination, std::string_view new_name) override;
    Result<bool> rename_checked(
        std::string_view old_name,
        Node& destination,
        std::string_view new_name,
        const RenameCheck& check
    ) override;
    Result<FilesystemStatistics> filesystem_statistics() const override;
    Status sync() override;
    Status retain() override;
    Status release() override;
    Status expose_borrowed_identity() override;

    const void* filesystem_identity() const override
    {
        return fs_;
    }

    Result<DirectoryListing> list(DirectoryReadIntent = DirectoryReadIntent::access) const override;
    Result<DirectoryListing> list_from(usize start, DirectoryReadIntent = DirectoryReadIntent::access) const override;
    Node* lookup(std::string_view name) override;
    Result<Node*> lookup_child(std::string_view name) override;
    Result<Node*> lookup_child_retained(std::string_view name) override;
    Status create(std::string_view name, NodeType type) override;
    Result<Node*> create_child(std::string_view name, const InitialNodeAttributes& attributes) override;
    Result<Node*> create_child_retained(std::string_view name, const InitialNodeAttributes& attributes) override;
    Result<Node*> create_child_checked(
        std::string_view name,
        const InitialNodeAttributes& attributes,
        const ResolveContext& context
    ) override;
    Status remove(std::string_view name, bool directory) override;
    Status remove_checked(
        std::string_view name,
        bool directory,
        const ResolveContext& context,
        RemovalCheck* check = nullptr
    ) override;

    Status chmod(u32) override
    {
        return Status::unsupported("FAT uses fixed mount permissions");
    }

    Status chown(u32, u32) override
    {
        return Status::unsupported("FAT has no POSIX ownership fields");
    }

    Result<PathString> directory_path(const Node& root) const override;

private:
    Result<bool> move(
        std::string_view old_name,
        Node& destination,
        std::string_view new_name,
        const RenameCheck* check
    );
    Metadata metadata_active() const;
    Result<DirectoryListing> list_entries(usize start, bool paged) const;
    friend class FatFileSystem;
    FatFileSystem* fs_{};
    FixedString<max_path_segment> name_{};
    FixedString<34> alias_{};
    FatChain chain_{};
    std::array<std::byte, 32> primary_{};
    FileAttributes attributes_{};
    EpochTimestamp created_{};
    u32 first_{}, parent_{}, slot_{}, slots_{}, references_{};
    u64 size_{}, valid_{};
    bool directory_{}, contiguous_{}, live_{}, readonly_{}, exposed_{};
};

// Mounted identities and the extent pool live as long as the provider.
class FatFileSystem final
{
public:
    static constexpr usize max_nodes = 128, max_runs = 8192;
    Status mount(driver::BlockDevice& device, bool writable = true, MediaOptions options = {});
    Status set_label(std::string_view label);

    Node* root()
    {
        return mounted_ ? &nodes_[0] : nullptr;
    }

    Status sync();

    const FatMountInfo& info() const
    {
        return info_;
    }

private:
    friend class FatNode;
    using Sector = std::array<std::byte, 4096>;
    using Entry = std::array<std::byte, 32>;

    struct Run
    {
        u32 first{}, count{}, next{};
    };

    struct Guard
    {
        FatFileSystem& fs;
        Status status;
        explicit Guard(FatFileSystem& owner);
        ~Guard();
    };

    Status read_sector(u64 sector, Sector& out) const;
    Status write_sector(u64 sector, std::span<const std::byte> data);
    Status start_write();
    Status set_dirty(bool dirty);
    Result<u32> fat(u32 cluster) const;
    Status set_fat(u32 cluster, u32 value);
    Status record(FatChain& chain, u32 first, u32 count);
    Status load(FatChain& chain, u32 first, bool contiguous = false, u64 size = 0);
    Status check_bitmap(const FatChain& chain) const;
    Result<u32> cluster(const FatChain& chain, u64 index) const;
    Result<u64> sector_of(const FatChain& chain, u64 offset) const;
    Result<u32> find_free();
    Status set_allocated(u32 cluster, bool allocated);
    Result<u32> allocate_cluster(FatChain& chain, bool clear);
    Status unlink_node(FatNode& node);
    Status reclaim_orphan(FatNode& node);
    Status shrink(FatNode& node, u32 keep);
    Status barrier();

    u64 cluster_bytes() const
    {
        return static_cast<u64>(info_.sectors_per_cluster) * sector_size_;
    }

    u64 limit() const
    {
        return info_.variant == FatVariant::fat32 ? 0xffffffffu : cluster_bytes() * info_.cluster_count;
    }

    bool same(std::string_view left, std::string_view right) const;
    u16 name_hash(std::string_view name) const;
    Status decode_times(FatNode& node);
    Status stamp(FatNode& node, TimestampChange access, TimestampChange modification, bool create = false);
    Status write_set(FatNode& node, bool fresh);
    Status retire(const FatNode& node);
    Status move(FatNode& node, FatNode& parent, std::string_view name, FatNode* victim);
    Status read_label(const Entry& entry, u32 slot);
    Status count_free();
    Result<u64> cluster_sector(u32 cluster) const;
    Status entry(const FatNode& directory, u32 slot, Entry& out) const;
    Status put_entry(const FatNode& directory, u32 slot, const Entry& entry);
    Status scan(FatNode& directory);
    Status scan_fat(FatNode& directory);
    Status scan_exfat(FatNode& directory);
    Status initialize_exfat();
    Result<u32> free_slots(FatNode& directory, u32 count);
    Status extend(FatNode& node, u32 clusters);
    Status publish(FatNode& node);
    Result<Node*> create(FatNode& directory, std::string_view name, const InitialNodeAttributes& attributes);
    Status remove(
        FatNode& directory,
        std::string_view name,
        bool is_directory,
        RemovalCheck* check,
        notify::Change& change
    );
    Status resize(FatNode& node, u64 size);
    Status write(FatNode& node, u64 offset, std::span<const std::byte> bytes);
    Status zero(FatNode& node, u64 begin, u64 end);
    bool contains(const FatNode& node, u64 offset, usize length) const;
    void cache_range(const FatNode& node);
    Status publish_time(FatNode& node);
    Status overwrite(const FatNode& node, u64 offset, std::span<const std::byte> bytes);
    Status write_data(FatNode& node, u64 offset, std::span<const std::byte> bytes);
    Result<usize> read_range(const FatNode& node, u64 offset, std::span<std::byte> out);
    Status read(const FatNode& node, u64 offset, std::span<std::byte> out) const;
    Result<u32> lookup(const FatNode& directory, std::string_view name, const Node* expected = nullptr) const;
    Result<u32> add(
        FatNode& directory,
        std::string_view name,
        u32 slot,
        u32 slots,
        u32 first,
        u64 size,
        u64 valid,
        bool is_directory,
        bool contiguous,
        bool readonly
    );
    Status persist_fat_hints();
    // The first write after mount or sync must persist the dirty flag first.
    std::array<Sector, 2> flag_sectors_{};
    const FatNode* cached_node_{};
    u64 cached_offset_{};

    struct CachedRange
    {
        // An unaligned transfer can span one extra sector.
        std::array<std::byte, positioned_bytes + sizeof(Sector)> data{};
        std::array<u64, positioned_bytes / 512 + 1> sectors{};
        usize size{};
        // A clocked overwrite updates the primary and checksums the unchanged exFAT secondaries.
        std::array<std::byte, sizeof(Sector) + 18 * sizeof(Entry)> directory{};
        u64 primary_sector{};
        usize primary_offset{};
    } cached_{};

    MediaOptions options_{};
    memory::ChargeAccount pages_{64};
    std::array<FilePageCache, max_nodes> caches_{};
    bool cache_busy_{};
    void set_cache_busy(bool busy);
    std::array<Run, max_runs + 1> runs_{};
    u32 run_count_{}, sector_size_{}, blocks_per_sector_{}, next_free_{2}, free_count_{0xffffffff},
        label_slot_{0xffffffff};
    u32 walk_budget_{16 * 1024 * 1024};
    FatChain map_{}, table_{};
    std::array<u16, 65536> upcase_table_{};
    bool interrupted_{};
    FatVolume volume_;
    FatMountInfo info_{};
    block::PatientDevice device_{};
    std::array<FatNode, max_nodes> nodes_{};
    std::array<u32, (max_nodes + 31) / 32> orphans_{};
    usize used_{1};
    u64 write_sequence_{};
    u32 bitmap_{}, upcase_{}, bitmap_bytes_{}, upcase_bytes_{}, upcase_checksum_{};
    u16 fsinfo_{0xffff}, backup_boot_{0xffff};
    bool mounted_{}, writable_{}, dirty_{}, failed_{};
    // The operation gate (rank fs_provider; Guard).
    smp::ServingGate<smp::LockRank::fs_provider> gate_{};
};
} // namespace ok::fs
