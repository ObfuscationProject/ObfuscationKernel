#include "../../src/fs/inotify.hpp"
#include "ok/driver/block_queue.hpp"
#include "ok/fs/fat_fs.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include <unistd.h>
using namespace ok;
static_assert(!std::is_copy_constructible_v<fs::FatFileSystem>);
static_assert(!std::is_move_constructible_v<fs::FatFileSystem>);
static_assert(!std::is_copy_assignable_v<fs::FatFileSystem>);
static_assert(!std::is_move_assignable_v<fs::FatFileSystem>);
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL line=%d %s\n", __LINE__, #x);                                                   \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

class Disk final
    : public driver::BlockDevice
    , public driver::BlockQueue
{
    std::FILE* file_;
    u64 size_{};

public:
    usize reads{}, writes{}, fail_at{}, fail_read{};
    bool model{}, tagged{}, fail_flush{};

    struct Pending
    {
        driver::BlockTransfer transfer;
        u64 tag;
    };

    std::array<Pending, 3> requests{};
    usize pending{}, peak{}, issued{};

    driver::BlockQueue* block_queue() override
    {
        return tagged ? this : nullptr;
    }

    driver::BlockLimits limits() const override
    {
        return {requests.size(), 8192, false};
    }

    Result<u64> submit(driver::BlockTransfer transfer) override
    {
        CHECK(
            pending < requests.size() && transfer.kind == driver::BlockTransfer::Kind::write
            && transfer.in.size() <= 8192
        );
        requests[pending++] = {transfer, ++issued};
        if (peak < pending)
        {
            peak = pending;
        }
        return issued;
    }

    Result<bool> poll_tag(u64 tag) override
    {
        CHECK(pending);
        const auto& item = requests[pending - 1];
        if (tag != item.tag)
        {
            return false;
        }
        --pending;
        if (auto status = write_blocks(item.transfer.first_block, item.transfer.in); !status)
        {
            return status;
        }
        return true;
    }

    fs::Node* probe{};

    explicit Disk(const char* path)
    {
        file_ = std::fopen(path, "r+b");
        CHECK(file_);
        CHECK(!std::fseek(file_, 0, SEEK_END));
        size_ = static_cast<u64>(std::ftell(file_));
    }

    ~Disk()
    {
        std::fclose(file_);
    }

    driver::BlockGeometry geometry() const override
    {
        return {size_ / 512, 512, true};
    }

    Status read_blocks(u64 sector, std::span<std::byte> bytes) override
    {
        if (sector >= size_ / 512 || bytes.size() % 512 || bytes.size() > size_ - sector * 512)
        {
            return Status::invalid_argument();
        }
        ++reads;
        if (probe)
        {
            auto* node = probe;
            probe = nullptr;
            CHECK(node->query_metadata().status().code() == StatusCode::busy);
            CHECK(node->metadata().size == fs::Metadata{}.size);
            const auto before = smp::lock_violation_count(smp::current_cpu());
            const fs::InitialNodeAttributes attributes{fs::NodeType::regular, 0644, 0, 0};
            CHECK(node->create_child("nested", attributes).status().code() == StatusCode::busy);
            CHECK(node->create_child_retained("nested", attributes).status().code() == StatusCode::busy);
            CHECK(node->remove("file", false).code() == StatusCode::busy);
            CHECK(smp::lock_violation_count(smp::current_cpu()) == before);
        }
        if (fail_read && !--fail_read)
        {
            return Status::io_error("injected read failure");
        }
        return !std::fseek(file_, static_cast<long>(sector * 512), SEEK_SET)
                       && std::fread(bytes.data(), 1, bytes.size(), file_) == bytes.size()
                   ? Status{}
                   : Status::io_error();
    }

    Status write_blocks(u64 sector, std::span<const std::byte> bytes) override
    {
        if (sector >= size_ / 512 || bytes.size() % 512 || bytes.size() > size_ - sector * 512)
        {
            return Status::invalid_argument();
        }
        ++writes;
        if (fail_at && writes == fail_at)
        {
            return Status::io_error("injected write failure");
        }
        return !std::fseek(file_, static_cast<long>(sector * 512), SEEK_SET)
                       && std::fwrite(bytes.data(), 1, bytes.size(), file_) == bytes.size()
                   ? Status{}
                   : Status::io_error();
    }

    Status flush() override
    {
        if (fail_flush)
        {
            return Status::io_error();
        }
        return !std::fflush(file_) && (model || !::fsync(::fileno(file_))) ? Status{} : Status::io_error();
    }
};

// The plain model tracks file bytes and the number of occupied data clusters.
static void check_table(Disk& disk, const fs::FatMountInfo& info, usize clusters, bool clean)
{
    std::array<std::byte, 512> table{}, other{};
    CHECK(disk.read_blocks(info.fat_offset, table));
    CHECK(disk.read_blocks(info.fat_offset + info.sectors_per_fat, other));
    CHECK(table == other);
    CHECK(bool(std::to_integer<u8>(table[7]) & 8) == clean);
    usize allocated = 0;
    for (usize at = 12; at < table.size(); at += 4)
    {
        if (table[at] != std::byte{} || table[at + 1] != std::byte{} || table[at + 2] != std::byte{}
            || table[at + 3] != std::byte{})
        {
            ++allocated;
        }
    }
    CHECK(allocated == clusters);
}

static void orphan_model(Disk& disk, fs::FatFileSystem& volume, unsigned seed)
{
    auto* root = volume.root();
    const auto& info = volume.info();
    CHECK(info.variant == fs::FatVariant::fat32 && info.sectors_per_cluster == 1 && info.fat_count == 2);
    disk.model = true;
    const bool partial = seed != 0;
    namespace n = fs::notify;
    n::Handle watch;
    if (!partial)
    {
        watch = n::create(nullptr, {}, 1, false).value();
        CHECK(
            n::add(watch, n::identify(*root, root->metadata()), &volume, 1, n::created | n::deleted, n::detach_sequence)
                .value()
            == 1
        );
    }
    std::mt19937 random(seed);
    constexpr fs::InitialNodeAttributes file{fs::NodeType::regular, 0644, 0, 0};
    for (usize iteration = 0; iteration < fs::FatFileSystem::max_nodes + 1; ++iteration)
    {
        std::array<std::byte, 4096> data{};
        const usize size = 513 + random() % (data.size() - 512);
        for (auto& byte : data)
        {
            byte = std::byte(random());
        }
        const usize clusters = (size + 511) / 512;
        auto old = root->create_child_retained("orphan.txt", file);
        CHECK(old && old.value()->write(0, {data.data(), size}));
        if (watch)
        {
            const auto key = n::identify(*old.value(), old.value()->metadata());
            CHECK(n::add(watch, key, &volume, 1, n::delete_self, n::detach_sequence).value() == 2);
        }
        CHECK(root->remove("orphan.txt", false));
        CHECK(volume.sync().code() == StatusCode::busy);
        auto fresh = root->create_child_retained("orphan.txt", file);
        CHECK(fresh && fresh.value() != old.value());
        std::array<std::byte, 512> replacement{};
        const usize kept = 1 + random() % replacement.size();
        const usize gap = random() % kept;
        std::memcpy(replacement.data() + gap, data.data() + 512, kept - gap);
        CHECK(fresh.value()->write(gap, {data.data() + 512, kept - gap}));
        auto held = old.value()->read(0, size);
        CHECK(held && held.value().size == size && !std::memcmp(held.value().data.data(), data.data(), size));
        check_table(disk, info, clusters + 1, false);
        auto writes = disk.writes;
        disk.fail_read = iteration ? 1 + random() % (2 * clusters) : 1;
        CHECK(old.value()->release().code() == StatusCode::io_error);
        CHECK(!disk.fail_read && disk.writes == writes);
        CHECK(!old.value()->retain());
        if (watch)
        {
            // The last reference is gone even when orphan reclamation fails.
            const std::array<u32, 5> masks{n::created, n::deleted, n::created, n::delete_self, n::ignored};
            usize index = 0;
            auto count = n::read(
                watch,
                256,
                [](u64) { return Status::success(); },
                [&](const std::byte* record, usize size)
                {
                    CHECK(index < masks.size());
                    u32 mask = std::to_integer<u32>(record[4]) | (std::to_integer<u32>(record[5]) << 8);
                    CHECK(mask == masks[index]);
                    CHECK(record[0] == std::byte(index < 3 ? 1 : 2));
                    CHECK(index < 3 ? size == 32 && !std::memcmp(record + 16, "orphan.txt", 11) : size == 16);
                    ++index;
                    return true;
                }
            );
            CHECK(count && count.value() == 128 && index == masks.size());
            n::release(watch);
            watch = {};
        }
        if (partial)
        {
            // Fail a mirror write or the read of the next mirror after an update.
            if (seed % 2)
            {
                disk.fail_at = writes + 1 + random() % (2 * clusters);
            }
            else
            {
                disk.fail_read = 2 * clusters + 2 + random() % (2 * clusters - 1);
            }
            CHECK(volume.sync().code() == StatusCode::io_error && disk.writes > writes);
            writes = disk.writes;
            CHECK(!volume.sync() && disk.writes == writes);
            for (u32 copy = 0; copy < 2; ++copy)
            {
                std::array<std::byte, 512> table{};
                CHECK(disk.read_blocks(info.fat_offset + copy * info.sectors_per_fat, table));
                CHECK(!(std::to_integer<u8>(table[7]) & 8));
            }
            CHECK(fresh.value()->release());
            return;
        }
        if (iteration)
        {
            disk.fail_read = 1 + random() % (2 * clusters);
            CHECK(volume.sync().code() == StatusCode::io_error);
            CHECK(!disk.fail_read && disk.writes == writes);
            check_table(disk, info, clusters + 1, false);
        }
        // Keep several failed releases pending while reusing the same directory entry.
        usize pending = clusters;
        for (usize left = random() % 4; left; --left)
        {
            const usize length = 1 + random() % data.size();
            auto extra = root->create_child_retained("extra", file);
            CHECK(extra && extra.value()->write(0, {data.data(), length}));
            CHECK(root->remove("extra", false));
            const usize count = (length + 511) / 512;
            disk.fail_read = 1 + random() % (2 * count);
            CHECK(extra.value()->release().code() == StatusCode::io_error && !disk.fail_read);
            pending += count;
        }
        check_table(disk, info, pending + 1, false);
        // An open deleted file refuses the sync before any pending chain is touched.
        auto open = root->create_child_retained("open", file);
        CHECK(open && open.value()->write(0, {data.data(), 1}));
        CHECK(root->remove("open", false));
        writes = disk.writes;
        CHECK(volume.sync().code() == StatusCode::busy && disk.writes == writes);
        check_table(disk, info, pending + 2, false);
        CHECK(open.value()->release());
        check_table(disk, info, pending + 1, false);
        CHECK(volume.sync());
        check_table(disk, info, 1, true);
        auto current = fresh.value()->read(0, kept);
        CHECK(
            current && current.value().size == kept
            && !std::memcmp(current.value().data.data(), replacement.data(), kept)
        );
        CHECK(fresh.value()->release());
        if (iteration == fs::FatFileSystem::max_nodes)
        {
            fs::FatFileSystem remounted;
            CHECK(remounted.mount(disk));
            auto* survivor = remounted.root()->lookup("orphan.txt");
            CHECK(survivor);
            auto bytes = survivor->read(0, replacement.size());
            CHECK(
                bytes && bytes.value().size == kept && !std::memcmp(bytes.value().data.data(), replacement.data(), kept)
            );
            return;
        }
        CHECK(root->remove("orphan.txt", false));
        CHECK(volume.sync());
        check_table(disk, info, 0, true);
    }
}

int main(int argc, char** argv)
{
    CHECK(argc == 3 || argc == 4);
    Disk disk(argv[1]);
    disk.tagged = std::strcmp(argv[2], "queued") == 0;
    static fs::FatFileSystem volume;
    auto mounted = volume.mount(disk);
    if (std::strcmp(argv[2], "reject") == 0)
    {
        CHECK(!mounted && !volume.root() && disk.writes == 0);
        std::puts("FAT_REJECT_PASS writes=0");
        return 0;
    }
    if (!mounted)
    {
        std::fprintf(
            stderr,
            "mount code=%u %.*s\n",
            static_cast<unsigned>(mounted.code()),
            static_cast<int>(mounted.message().size()),
            mounted.message().data()
        );
        return 1;
    }
    auto* root = volume.root();
    CHECK(root);
    if (disk.tagged)
    {
        disk.model = true;
        auto file = root->create_child_retained("file", {fs::NodeType::regular, 0644, 0, 0});
        CHECK(file);
        std::array<std::byte, 65536> range{};
        CHECK(file.value()->write(0, range));
        const auto reads = disk.reads, writes = disk.writes;
        range.front() = std::byte{38};
        range.back() = std::byte{71};
        CHECK(file.value()->write(0, range));
        CHECK(!disk.pending && disk.peak == 3 && disk.writes == writes + 8 && disk.reads == reads);
        CHECK(file.value()->sync());
        range = {};
        CHECK(file.value()->read_positioned(0, range).value() == range.size());
        CHECK(range.front() == std::byte{38} && range.back() == std::byte{71});
        const auto warm = disk.reads;
        CHECK(file.value()->write(0, range) && disk.reads == warm);
        disk.fail_at = disk.writes + 1;
        CHECK(!file.value()->write(0, range) && !disk.pending);
        CHECK(!file.value()->read_positioned(0, range));
        CHECK(!file.value()->write(0, range));
        CHECK(file.value()->release());
        std::puts("PASS cached FAT 64 KiB in eight writes, reverse completion and failure drain");
        return 0;
    }
    if (std::strcmp(argv[2], "metadata") == 0)
    {
        disk.model = true;
        auto child = root->create_child_retained("file", {fs::NodeType::regular, 0644, 0, 0});
        CHECK(child);
        auto* node = child.value();
        const auto before = disk.writes;
        CHECK(node->truncate(123));
        // One cleared cluster, both FAT mirrors and the directory record.
        CHECK(disk.writes == before + 4);
        const auto prior = disk.reads;
        CHECK(node->truncate(512));
        // The run index already owns both chains. Only the gap and directory need reads.
        CHECK(disk.reads == prior + 2);
        std::array<std::byte, 512> payload;
        payload.fill(std::byte{37});
        const auto reads_before = disk.reads, writes_before = disk.writes;
        CHECK(node->write(0, payload));
        CHECK(disk.reads == reads_before && disk.writes == writes_before + 1);
        CHECK(node->truncate(120) && node->truncate(123));
        auto tail = node->read(119, 4);
        CHECK(
            tail && tail.value().data[0] == std::byte{37} && tail.value().data[1] == std::byte{}
            && tail.value().data[3] == std::byte{}
        );
        disk.probe = node;
        CHECK(node->read(0, 1) && !disk.probe);
        disk.probe = root;
        CHECK(node->read(1, 1) && !disk.probe);
        std::array<std::byte, 4096> page{};
        page.back() = std::byte{71};
        CHECK(node->write(0, page));
        page.back() = {};
        CHECK(node->read_positioned(0, page).value() == page.size() && page.back() == std::byte{71});
        const auto reads = disk.reads;
        page.back() = {};
        CHECK(node->read_positioned(0, page).value() == page.size() && page.back() == std::byte{71});
        CHECK(disk.reads == reads && root->read_positioned(0, page).status().code() == StatusCode::is_directory);
        std::printf("FAT cached pread bytes=%zu device reads=%zu\n", page.size(), disk.reads - reads);
        page[1] = std::byte{42};
        CHECK(node->write(1, {&page[1], 1}));
        page[1] = {};
        CHECK(node->read_positioned(0, page).value() == page.size() && page[1] == std::byte{42});
        CHECK(disk.reads == reads && node->truncate(4097));
        disk.fail_read = 1;
        CHECK(!node->read_positioned(0, page) && !disk.fail_read);
        CHECK(node->read_positioned(0, page).value() == page.size() && page[1] == std::byte{42});
        // A miss can replace the first sector before the next one fails.
        disk.fail_read = 2;
        CHECK(!node->read_positioned(1, page) && !disk.fail_read);
        disk.fail_read = 1;
        CHECK(!node->read_positioned(0, page) && !disk.fail_read);
        std::array<std::byte, 65536> range{};
        CHECK(node->write(0, range));
        for (usize length : {1u, 4096u, 65536u})
        {
            const auto before = disk.reads, written = disk.writes;
            auto part = std::span{range}.first(length);
            part.back() = std::byte{25};
            CHECK(node->write(0, part));
            part.back() = {};
            CHECK(node->read_positioned(0, part).value() == length && part.back() == std::byte{25});
            CHECK(disk.reads == before && disk.writes - written == (length + 511) / 512);
            std::printf(
                "FAT bytes=%zu device reads=%zu writes=%zu\n",
                length,
                disk.reads - before,
                disk.writes - written
            );
        }
        CHECK(node->truncate(123) && node->read_positioned(0, page).value() == 123);
        CHECK(node->metadata().size == 123);
        auto listing = root->list();
        CHECK(listing && listing.value().count == 1 && listing.value().entries[0].metadata.size == 123);
        auto invalidated = [&]
        {
            disk.fail_read = 1;
            CHECK(!node->read_positioned(0, page) && !disk.fail_read);
            CHECK(node->read_positioned(0, page).value() == 123);
        };
        CHECK(!node->write64(~u64{}, page));
        invalidated();
        CHECK(volume.sync() && node->read_positioned(0, page).value() == 123);
        disk.fail_flush = true;
        CHECK(!volume.sync());
        disk.fail_flush = false;
        invalidated();
        CHECK(root->rename("file", *root, "renamed"));
        invalidated();
        CHECK(root->remove("renamed", false));
        invalidated();
        CHECK(node->metadata().link_count == 0 && node->metadata().size == 123);
        CHECK(node->release());
        CHECK(volume.sync());
        return 0;
    }
    if (std::strcmp(argv[2], "aliases") == 0)
    {
        disk.model = true;
        CHECK(root->create("Folder", fs::NodeType::directory));
        CHECK(root->lookup("Folder") == root->lookup("F0000001.DAT"));
        fs::VirtualFileSystem vfs;
        CHECK(vfs.create("/media", fs::NodeType::directory));
        CHECK(vfs.create("/other", fs::NodeType::directory));
        CHECK(vfs.mount_borrowed("/media", *root));
        auto* folder = root->lookup("Folder");
        CHECK(folder && folder->create("child", fs::NodeType::regular));
        const auto writes = disk.writes;
        fs::RemovalCheck check{*folder};
        CHECK(root->remove_checked("F0000001.DAT", true, {}, &check).code() == StatusCode::not_empty);
        CHECK(!check.changed && disk.writes == writes && folder->lookup("child"));
        auto first = vfs.mount_ram_owned("/media/Folder");
        CHECK(first && first.value().id() == 2);
        for (auto path : {"/media/folder", "/media/F0000001.DAT"})
        {
            CHECK(vfs.mount_borrowed(path, *root).code() == StatusCode::busy);
            CHECK(vfs.mount_ram_owned(path).status().code() == StatusCode::busy);
            auto held = vfs.resolve({}, path);
            CHECK(held && held.value().handle().mount_id == first.value().id());
            CHECK(held.value().release());
        }
        CHECK(vfs.mount_borrowed("/other", *root));
        auto second = vfs.mount_ram_owned("/other/Folder");
        CHECK(second && second.value().id() == 4);
        return 0;
    }
    if (std::strcmp(argv[2], "orphans") == 0 || std::strcmp(argv[2], "partial") == 0)
    {
        orphan_model(disk, volume, argc == 4 ? std::strtoul(argv[3], nullptr, 10) : 0);
        return 0;
    }
    if (std::strcmp(argv[2], "fault") == 0)
    {
        CHECK(argc == 4);
        disk.fail_at = static_cast<usize>(std::strtoul(argv[3], nullptr, 10));
        auto created = root->create_child("fault file.txt", {fs::NodeType::regular, 0644, 0, 0});
        Status status = created ? Status{} : created.status();
        if (created)
        {
            std::array<std::byte, 4096> bytes{};
            status = created.value()->write(0, bytes);
        }
        if (status)
        {
            status = volume.sync();
        }
        CHECK(!status && disk.writes >= disk.fail_at);
        const auto writes = disk.writes;
        CHECK(!root->create("must-not-write", fs::NodeType::regular));
        CHECK(!volume.sync());
        CHECK(disk.writes == writes);
        std::puts("FAT_WRITE_FAILURE_PASS disabled=1");
        return 0;
    }
    if (std::strcmp(argv[2], "contiguous") == 0)
    {
        auto* dir = root->lookup("Folder");
        CHECK(dir);
        auto* file = dir->lookup("Long file name.txt");
        CHECK(file);
        std::array<std::byte, 4096> bytes{};
        CHECK(file->write(9000, bytes));
        CHECK(file->truncate(7000));
        CHECK(volume.sync());
        std::puts("EXFAT_NOFATCHAIN_EXTEND_PASS");
        return 0;
    }
    if (std::strcmp(argv[2], "reject") == 0)
    {
        CHECK(false);
    }
    if (std::strcmp(argv[2], "write") == 0)
    {
        const auto before = disk.writes;
        for (usize length : {256u, 257u})
        {
            const std::string name(length, 'x');
            CHECK(root->lookup_child(name).status().code() == StatusCode::name_too_long);
            CHECK(root->lookup_child_retained(name).status().code() == StatusCode::name_too_long);
            CHECK(root->create(name, fs::NodeType::regular).code() == StatusCode::name_too_long);
            CHECK(root->remove(name, false).code() == StatusCode::name_too_long);
        }
        CHECK(!root->create_child("wrong-owner", {fs::NodeType::regular, 0644, 1000, 0}));
        CHECK(!root->create_child("wrong-mode", {fs::NodeType::regular, 0600, 0, 0}));
        CHECK(disk.writes == before);
        CHECK(root->create("Folder", fs::NodeType::directory));
        auto* dir = root->lookup("folder");
        CHECK(dir);
        if (volume.info().variant == fs::FatVariant::fat32)
        {
            // Existing 8.3 aliases share the same case-insensitive namespace as LFNs.
            const auto writes = disk.writes;
            CHECK(root->create("f0000001.dat", fs::NodeType::regular).code() == StatusCode::already_exists);
            CHECK(disk.writes == writes);
            CHECK(root->lookup("F0000001.DAT") == dir);
            CHECK(root->create("F0000002.DAT", fs::NodeType::regular));
            CHECK(root->create("alias-safe.txt", fs::NodeType::regular));
            CHECK(root->remove("F0000002.DAT", false));
            CHECK(root->remove("alias-safe.txt", false));
        }
        CHECK(dir->create("Long file name.txt", fs::NodeType::regular));
        auto* file = dir->lookup("long FILE name.TXT");
        CHECK(file);
        std::array<std::byte, 4096> bytes;
        for (usize i = 0; i < bytes.size(); ++i)
        {
            bytes[i] = std::byte(i % 251);
        }
        CHECK(file->write(0, bytes));
        CHECK(file->write(5000, bytes));
        auto gap = file->read(4096, 904);
        CHECK(gap && gap.value().size == 904);
        for (usize i = 0; i < gap.value().size; ++i)
        {
            CHECK(gap.value().data[i] == std::byte{});
        }
        CHECK(file->truncate(6000));
        CHECK(file->truncate(7000));
        CHECK(root->create("delete.txt", fs::NodeType::regular));
        auto* deleted = root->lookup("delete.txt");
        CHECK(deleted && deleted->retain());
        CHECK(root->remove("delete.txt", false));
        CHECK(deleted->read(0, 1));
        CHECK(deleted->retain());
        CHECK(deleted->release());
        CHECK(deleted->release());
        CHECK(!deleted->read(0, 1));
        CHECK(root->create("empty", fs::NodeType::directory));
        CHECK(root->remove("empty", true));
        static fs::VirtualFileSystem vfs;
        CHECK(vfs.create("/media", fs::NodeType::directory));
        CHECK(vfs.mount("/media", *root));
        const std::string limit = "/media/" + std::string(255, 'x');
        CHECK(vfs.create(limit, fs::NodeType::regular) && vfs.stat(limit));
        CHECK(vfs.stat(limit + "x").status().code() == StatusCode::name_too_long);
        CHECK(vfs.create(limit + "x", fs::NodeType::regular).code() == StatusCode::name_too_long);
        CHECK(vfs.unlink(limit));
        CHECK(vfs.create({}, "/media/vfs-open.txt", fs::NodeType::regular, 0644, 0, 0));
        auto held = vfs.resolve({}, "/media/vfs-open.txt");
        CHECK(held);
        const std::array<std::byte, 4> content{std::byte{'o'}, std::byte{'p'}, std::byte{'e'}, std::byte{'n'}};
        CHECK(held.value().node()->write(0, content));
        fs::RemovalCheck stale{*deleted};
        CHECK(root->remove_checked("VFS-OPEN.TXT", false, {}, &stale) && stale.changed);
        CHECK(root->lookup("vfs-open.txt") == held.value().node());
        CHECK(vfs.remove({}, "/media/vfs-open.txt", false));
        CHECK(!vfs.resolve({}, "/media/vfs-open.txt"));
        auto retained_data = held.value().node()->read(0, 4);
        CHECK(retained_data && retained_data.value().size == 4 && retained_data.value().data[0] == std::byte{'o'});
        CHECK(held.value().node()->write(1, content));
        const auto busy_writes = disk.writes;
        CHECK(volume.sync().code() == StatusCode::busy);
        CHECK(disk.writes == busy_writes);
        CHECK(held.value().release());
        // Retained VFS operations must reclaim identities beyond the fixed table size.
        for (usize i = 0; i < fs::FatFileSystem::max_nodes * 4; ++i)
        {
            CHECK(vfs.create({}, "/media/recycled.txt", fs::NodeType::regular, 0644, 0, 0));
            CHECK(vfs.remove({}, "/media/recycled.txt", false));
        }
        CHECK(!deleted->read(0, 1)); // The earlier borrowed identity remains a tombstone.
        CHECK(volume.sync());
    }
    else
    {
        auto* dir = root->lookup("Folder");
        CHECK(dir);
        auto* file = dir->lookup("Long file name.txt");
        CHECK(file && file->metadata().size == 7000);
        auto data = file->read(0, 4096);
        CHECK(data && data.value().size == 4096);
        for (usize i = 0; i < 4096; ++i)
        {
            CHECK(data.value().data[i] == std::byte(i % 251));
        }
        data = file->read(5000, 2000);
        CHECK(data && data.value().size == 2000);
        for (usize i = 0; i < 1000; ++i)
        {
            CHECK(data.value().data[i] == std::byte(i % 251));
        }
        for (usize i = 1000; i < 2000; ++i)
        {
            CHECK(data.value().data[i] == std::byte{});
        }
        CHECK(!root->lookup("delete.txt") && !root->lookup("empty"));
        CHECK(disk.writes == 0);
    }
    std::puts("FAT_VFS_PASS hosted=1 guest=0");
}
