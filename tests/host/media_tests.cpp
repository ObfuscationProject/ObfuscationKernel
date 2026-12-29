#include "../../src/fs/inotify.hpp"
#include "ok/driver/block_queue.hpp"
#include "ok/fs/fat_fs.hpp"
#include "ok/fs/iso9660.hpp"
#include "ok/fs/volume.hpp"
#include "ok/memory/physical_map.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace ok;
using namespace ok::fs;
using B = std::byte;
using Data = std::vector<B>;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "media:%d: %s\n", __LINE__, #x);                                                      \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace
{
struct Disk final
    : driver::BlockDevice
    , driver::BlockQueue
{
    u64 blocks{};
    u32 unit{512};
    u32 reads{}, writes{}, flushes{};
    usize queue_bytes{}, submitted{};
    bool pending{};
    bool trace{};
    std::function<void()> on_read;
    std::map<u64, Data> sectors;
    std::vector<std::pair<u64, Data>> log;

    explicit Disk(u64 count, u32 size = 512)
        : blocks(count)
        , unit(size)
    {
    }

    Data& operator[](u64 i)
    {
        CHECK(i < blocks);
        return sectors.try_emplace(i, unit).first->second;
    }

    driver::BlockGeometry geometry() const override
    {
        return {blocks, unit, true};
    }

    driver::BlockQueue* block_queue() override
    {
        return queue_bytes ? this : nullptr;
    }

    driver::BlockLimits limits() const override
    {
        return {1, queue_bytes, false};
    }

    Result<u64> submit(driver::BlockTransfer transfer) override
    {
        CHECK(!pending && transfer.kind == driver::BlockTransfer::Kind::write && transfer.in.size() <= queue_bytes);
        CHECK(write_blocks(transfer.first_block, transfer.in));
        pending = true;
        return ++submitted;
    }

    Result<bool> poll_tag(u64 tag) override
    {
        CHECK(pending && tag == submitted);
        pending = false;
        return true;
    }

    Status read_blocks(u64 first, std::span<B> out) override
    {
        ++reads;
        if (on_read)
        {
            on_read();
        }
        CHECK(first < blocks && out.size() % unit == 0 && out.size() / unit <= blocks - first);
        for (usize at = 0; at < out.size(); at += unit, ++first)
        {
            auto p = sectors.find(first);
            if (p == sectors.end())
            {
                std::memset(out.data() + at, 0, unit);
            }
            else
            {
                std::memcpy(out.data() + at, p->second.data(), unit);
            }
        }
        return {};
    }

    Status write_blocks(u64 first, std::span<const B> in) override
    {
        CHECK(first < blocks && in.size() % unit == 0 && in.size() / unit <= blocks - first);
        for (usize at = 0; at < in.size(); at += unit, ++first)
        {
            ++writes;
            auto& block = (*this)[first];
            std::memcpy(block.data(), in.data() + at, unit);
            if (trace)
            {
                log.emplace_back(first, block);
            }
        }
        return {};
    }

    Status flush() override
    {
        ++flushes;
        return {};
    }
};

void put(Data& d, usize at, u64 value, usize n = 4)
{
    CHECK(at + n <= d.size());
    for (usize i = 0; i < n; ++i)
    {
        d[at + i] = B(value >> (8 * i));
    }
}

u32 get(const Data& d, usize at)
{
    u32 value = 0;
    for (usize i = 0; i < 4; ++i)
    {
        value |= std::to_integer<u32>(d[at + i]) << (8 * i);
    }
    return value;
}

void raw(Data& d, usize at, std::string_view s)
{
    CHECK(at + s.size() <= d.size());
    std::memcpy(d.data() + at, s.data(), s.size());
}

u32 sum(u32 previous, B byte)
{
    return (previous >> 1) + (previous << 31) + std::to_integer<u8>(byte);
}

void boot_sum(Disk& disk)
{
    u32 checksum = 0;
    for (unsigned sector = 0; sector < 11; ++sector)
    {
        auto& bytes = disk[sector];
        for (u32 i = 0; i < disk.unit; ++i)
        {
            if (sector || (i != 106 && i != 107 && i != 112))
            {
                checksum = sum(checksum, bytes[i]);
            }
        }
    }
    for (u32 i = 0; i < disk.unit; i += 4)
    {
        put(disk[11], i, checksum);
    }
    for (u32 i = 0; i < 12; ++i)
    {
        disk[i + 12] = disk[i];
    }
}

void set_sum(Data& d, usize at)
{
    u16 crc = 0;
    for (usize i = 0; i < (1 + std::to_integer<usize>(d[at + 1])) * 32; ++i)
    {
        if (i != 2 && i != 3)
        {
            crc = static_cast<u16>((crc >> 1) + (static_cast<u32>(crc) << 15) + std::to_integer<u8>(d[at + i]));
        }
    }
    put(d, at + 2, crc, 2);
}

Disk exfat(bool big = false, u32 unit = 512)
{
    const u32 clusters = big ? 2300000 : 256;
    const u32 spc = big ? 2048 : 1;
    const u32 heap = 24 + ((clusters + 2) * 4 + unit - 1) / unit;
    Disk disk(heap + static_cast<u64>(clusters) * spc, unit);
    auto& boot = disk[0];
    raw(boot,
        0,
        "\xeb\x76\x90"
        "EXFAT   ");
    put(boot, 72, disk.blocks, 8);
    put(boot, 80, 24);
    put(boot, 84, heap - 24);
    put(boot, 88, heap);
    put(boot, 92, clusters);
    put(boot, 96, 2);
    put(boot, 104, 0x100, 2);
    boot[108] = B(unit == 4096 ? 12 : 9);
    boot[109] = B(big ? 11 : 0);
    boot[110] = B{1};
    put(boot, 510, 0xaa55, 2);
    for (u32 i = 1; i <= 8; ++i)
    {
        put(disk[i], unit - 4, 0xaa550000);
    }
    boot_sum(disk);
    for (u32 c = 0; c <= 4; ++c)
    {
        put(disk[24], 4 * c, c ? 0xffffffff : 0xfffffff8);
    }
    auto& dir = disk[heap];
    dir[0] = B{0x81};
    put(dir, 20, 3);
    put(dir, 24, (clusters + 7) / 8, 8);
    disk[heap + spc][0] = B{7};
    dir[32] = B{0x82};
    put(dir, 52, 4);
    auto& table = disk[heap + 2 * spc];
    // Identity runs, ASCII lowercase and a nonstandard fold for U+2603.
    usize length = 0;
    auto word = [&](u16 x)
    {
        put(table, length, x, 2);
        length += 2;
    };
    word(0xffff);
    word(97);
    for (unsigned i = 'A'; i <= 'Z'; ++i)
    {
        word(i);
    }
    word(0xffff);
    word(0x2603 - 123);
    word('S');
    word(0xffff);
    word(0x10000 - 0x2604);
    u32 checksum = 0;
    for (usize i = 0; i < length; ++i)
    {
        checksum = sum(checksum, table[i]);
    }
    put(dir, 36, checksum);
    put(dir, 56, length, 8);
    dir[64] = B{0x83};
    dir[65] = B{1};
    put(dir, 66, 0x03a9, 2);
    if (big)
    {
        constexpr u32 first = 2150000;
        constexpr u64 size = (1ull << 32) + 35;
        for (u32 i = 0; i <= 4096; ++i)
        {
            const u32 bit = first + i - 2;
            disk[heap + spc + bit / (8 * unit)][bit / 8 % unit] |= B(1u << (bit % 8));
        }
        dir[96] = B{0x85};
        dir[97] = B{2};
        dir[100] = B{32};
        dir[128] = B{0xc0};
        dir[129] = B{3};
        dir[131] = B{1};
        put(dir, 132, 'X' / 2, 2);
        put(dir, 136, size - 2, 8);
        put(dir, 148, first);
        put(dir, 152, size, 8);
        dir[160] = B{0xc1};
        dir[162] = B{'x'};
        set_sum(dir, 96);
        auto& high = disk[heap + static_cast<u64>(first + 4096 - 2) * spc];
        high[32] = B{42};
        high[33] = high[34] = B{0xdd};
    }
    return disk;
}

Disk fat32()
{
    Disk disk(66000, 4096);
    auto& boot = disk[0];
    raw(boot,
        0,
        "\xeb\x58\x90"
        "MEDIA   ");
    put(boot, 11, 4096, 2);
    boot[13] = B{1};
    put(boot, 14, 32, 2);
    boot[16] = B{2};
    boot[21] = B{0xf8};
    put(boot, 32, 66000);
    put(boot, 36, 65);
    put(boot, 44, 2);
    put(boot, 48, 1, 2);
    put(boot, 50, 6, 2);
    boot[66] = B{0x29};
    raw(boot, 71, "BOOT NAME  FAT32   ");
    put(boot, 510, 0xaa55, 2);
    disk[6] = boot;
    auto& hints = disk[1];
    put(hints, 0, 0x41615252);
    put(hints, 484, 0x61417272);
    put(hints, 488, 0xfffffffe);
    put(hints, 492, 0xeeeeeeee);
    put(hints, 508, 0xaa550000);
    disk[7] = hints;
    for (unsigned at : {32, 97})
    {
        put(disk[at], 0, 0x0ffffff8);
        put(disk[at], 4, 0x0fffffff);
        put(disk[at], 8, 0x0fffffff);
    }
    raw(disk[162], 0, "REAL NAME  ");
    disk[162][11] = B{8};
    return disk;
}

void reject(Disk& disk)
{
    const auto before = disk.writes;
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(!fs->mount(disk) && !fs->root() && disk.writes == before);
}

void large()
{
    auto d = exfat(true);
    CHECK(d.blocks > 0xffffffff);
    auto volume = std::make_unique<FatFileSystem>();
    CHECK(volume->mount(d));
    auto* file = volume->root()->lookup("X");
    constexpr u64 high = 1ull << 32;
    std::array<B, 4> bytes{};
    CHECK(file && file->size64().value() == high + 35);
    auto reads = d.reads;
    bytes.fill(B{123});
    CHECK(file->read64(high + 33, bytes).value() == 2 && bytes[0] == B{} && bytes[1] == B{} && d.reads == reads);
    bytes.fill(B{});
    CHECK(file->read64(high + 32, bytes).value() == 3 && bytes[0] == B{42} && bytes[1] == B{} && bytes[2] == B{});
    d.queue_bytes = 8192;
    reads = d.reads;
    CHECK(file->write64(high + 32, {bytes.data(), 1}) && d.reads == reads && d.submitted == 1);
    // Extending ValidDataLength inside a cached zero tail still needs publication.
    CHECK(file->write64(high + 34, {bytes.data(), 1}) && volume->sync());
    volume = std::make_unique<FatFileSystem>();
    CHECK(volume->mount(d));
    file = volume->root()->lookup("x");
    CHECK(
        file && file->read64(high + 32, bytes).value() == 3 && bytes[0] == B{42} && bytes[1] == B{} && bytes[2] == B{42}
    );
    bytes[2] = {};
    CHECK(file->write64(high + 35, bytes));
    CHECK(!file->write64(~u64{} - 1, bytes) && !file->truncate64(~u64{}));
    CHECK(file->truncate64(high + 38) && volume->sync());
    volume = std::make_unique<FatFileSystem>();
    CHECK(volume->mount(d));
    file = volume->root()->lookup("x");
    CHECK(file && file->size64().value() == high + 38);
    bytes.fill(B{123});
    CHECK(file->read64(high + 33, bytes).value() == 4 && bytes[0] == B{} && bytes[1] == B{42} && bytes[2] == B{42});
    CHECK(file->truncate64(high + (1 << 20) + 1) && volume->sync());
    volume = std::make_unique<FatFileSystem>();
    CHECK(volume->mount(d));
    file = volume->root()->lookup("x");
    CHECK(file && file->read64(high + 35, bytes).value() == 4 && bytes[0] == B{42});
}

void damage()
{
    for (int kind = 0; kind < 9; ++kind)
    {
        auto disk = exfat();
        const auto heap = get(disk[0], 88);
        if (kind == 0)
        {
            disk[heap + 1][0] = B{6};
        }
        if (kind == 1)
        {
            put(disk[24], 8, 2);
        }
        if (kind == 2)
        {
            disk[heap + 2][0] ^= B{128};
        }
        if (kind == 3)
        {
            put(disk[heap], 24, ~u64{}, 8);
        }
        if (kind == 4)
        {
            disk[heap][65] = B{12};
        }
        if (kind == 5)
        {
            disk[11][0] ^= B{1};
        }
        if (kind == 6)
        {
            disk[0][108] = B{63};
        }
        if (kind == 7)
        {
            put(disk[0], 96, 0xffffffff);
            boot_sum(disk);
        }
        if (kind == 8)
        {
            put(disk[heap], 52, 2);
        }
        reject(disk);
    }
    for (int kind = 0; kind < 6; ++kind)
    {
        auto disk = fat32();
        if (kind == 0)
        {
            put(disk[97], 1024, 2);
        }
        if (kind == 1)
        {
            put(disk[0], 48, 6, 2);
        }
        if (kind == 2)
        {
            put(disk[0], 11, 8192, 2);
        }
        if (kind == 3)
        {
            put(disk[0], 36, 0xffffffff);
        }
        if (kind == 4)
        {
            disk[162][32] = B{0x41};
            disk[162][43] = B{15};
        }
        if (kind == 5)
        {
            raw(disk[162], 32, "LOOP       ");
            disk[162][43] = B{16};
            put(disk[162], 58, 2, 2);
        }
        reject(disk);
    }
}

// Entries that other systems leave behind must not cost the user the volume.
void tolerated()
{
    auto disk = fat32();
    raw(disk[162], 32, "DATE       ");
    disk[162][43] = B{32};
    put(disk[162], 56, 0x1ff, 2);
    // A long-name part whose short entry was deleted by a tool without long names.
    disk[162][64] = B{0x41};
    disk[162][65] = B{'l'};
    disk[162][75] = B{15};
    disk[162][96] = B{0xe5};
    raw(disk[162], 128, "AFTER      ");
    disk[162][139] = B{32};
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk));
    auto* file = fs->root()->lookup("DATE");
    CHECK(file && !file->metadata().attributes.has(Attribute::modification_time) && fs->root()->lookup("AFTER"));
    CHECK(fs->root()->list().value().count == 2);
}

bool bad_clock(EpochTimestamp& now)
{
    now = {.seconds = 5, .nanoseconds = 7};
    return true;
}

// Running out of space is an ordinary answer: nothing leaks and the volume stays usable.
void full(bool ex, bool counted)
{
    auto disk = ex ? exfat() : fat32();
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk, true, {.clock = counted ? bad_clock : nullptr}));
    auto* root = fs->root();
    CHECK(root->create("keep", NodeType::regular) && root->create("big", NodeType::regular));
    auto *keep = root->lookup("keep"), *big = root->lookup("big");
    const auto cluster = root->metadata().block_size;
    Data block(cluster, B{7}), many(cluster * 3, B{8});
    CHECK(keep->write(0, block) && big->write(0, block));
    u64 free = 0;
    if (counted)
    {
        free = root->filesystem_statistics().value().free_blocks;
    }
    u64 clusters = 1;
    while (true)
    {
        const auto status = big->write64(clusters * cluster, many);
        if (!status)
        {
            CHECK(status.code() == StatusCode::no_space);
            break;
        }
        clusters += 3;
    }
    CHECK(big->size64().value() == clusters * cluster && big->read(0, 1).value().data[0] == B{7});
    const auto left = root->filesystem_statistics().value().free_blocks;
    CHECK(left < 3 && (!counted || left == free - (clusters - 1)));
    CHECK(big->truncate64((clusters + left + 1) * cluster).code() == StatusCode::no_space);
    if (left)
    {
        CHECK(big->truncate64((clusters + left) * cluster));
    }
    CHECK(!root->filesystem_statistics().value().free_blocks && fs->sync());
    // On a clean and full volume, neither a directory nor a longer parent fits.
    CHECK(root->create_child("sub", {NodeType::directory, 0755, 0, 0}).status().code() == StatusCode::no_space);
    CHECK(!root->filesystem_statistics().value().read_only && keep->read(0, 1).value().data[0] == B{7});
    usize names = 0;
    for (;; ++names)
    {
        const auto status = root->create("name" + std::to_string(names), NodeType::regular);
        if (!status)
        {
            CHECK(status.code() == StatusCode::no_space);
            break;
        }
    }
    CHECK(keep->read(0, 1).value().data[0] == B{7} && fs->sync());
    // One free cluster serves the directory or its longer parent, not both.
    CHECK(big->truncate64((clusters + left - 1) * cluster));
    CHECK(root->create("sub", NodeType::directory).code() == StatusCode::no_space);
    CHECK(root->filesystem_statistics().value().free_blocks == 1);
    while (names)
    {
        CHECK(root->remove("name" + std::to_string(--names), false));
    }
    CHECK(root->remove("big", false) && fs->sync());
    const auto released = root->filesystem_statistics().value().free_blocks;
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk) && fs->root()->filesystem_statistics().value().free_blocks == released);
    CHECK(!fs->root()->filesystem_statistics().value().read_only && fs->root()->create("sub", NodeType::directory));
    CHECK(fs->root()->lookup("keep")->read(0, 1).value().data[0] == B{7});
}

// Alternating files split every cluster into a run of its own until the run table is full.
void fragmented()
{
    auto disk = fat32();
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk));
    auto* root = fs->root();
    CHECK(root->create("a", NodeType::regular) && root->create("b", NodeType::regular));
    Node* files[]{root->lookup("a"), root->lookup("b")};
    const auto free = root->filesystem_statistics().value().free_blocks;
    Data block(4096, B{9});
    usize sizes[2]{}, turn = 0;
    while (true)
    {
        const auto status = files[turn]->write(sizes[turn], block);
        if (!status)
        {
            CHECK(status.code() == StatusCode::overflow);
            break;
        }
        sizes[turn] += block.size();
        turn ^= 1;
    }
    CHECK(files[turn]->size64().value() == sizes[turn] && files[turn]->read(0, 1).value().data[0] == B{9});
    CHECK(root->filesystem_statistics().value().free_blocks == free - (sizes[0] + sizes[1]) / 4096);
    // One file's holes take every run again; the free tail then needs one too many.
    CHECK(root->remove(turn ? "b" : "a", false) && root->create("c", NodeType::regular));
    auto* wide = root->lookup("c");
    const auto left = root->filesystem_statistics().value().free_blocks;
    CHECK(wide->truncate64(sizes[turn] + 2 * 4096).code() == StatusCode::overflow);
    CHECK(!wide->size64().value() && root->filesystem_statistics().value().free_blocks == left);
    CHECK(files[turn ^ 1]->read(0, 1).value().data[0] == B{9});
    CHECK(root->remove("c", false) && root->remove(turn ? "a" : "b", false) && fs->sync());
    CHECK(root->filesystem_statistics().value().free_blocks == free);
}

void roundtrip(bool ex)
{
    auto disk = ex ? exfat(false, 4096) : fat32();
    MediaOptions options{.uid = 44, .gid = 10, .mask = 0027, .utc_quarters = -14};
    auto fs = std::make_unique<FatFileSystem>();
    auto root = mount_volume(disk, {.fat = fs.get()}, true, options);
    CHECK(root && disk.writes == 0);
    CHECK(fs->info().volume_label.view() == (ex ? "Ω" : "REAL NAME"));
    const std::string label = ex ? "Test 🌍" : "NEW LABEL";
    CHECK(fs->set_label(label));
    Node* dir = root.value();
    auto free = dir->filesystem_statistics().value().free_blocks;
    CHECK(dir->metadata().uid == 44 && dir->metadata().gid == 10 && (dir->metadata().mode & 0777) == 0750);
    CHECK(!dir->create_child("wrong", {NodeType::regular, 0644, 0, 0}));
    CHECK(!dir->create("\xc0\xaf", NodeType::regular) && !dir->create("\xed\xa0\x80", NodeType::regular));
    const std::string name = "123456789012🌍☃Ω文é";
    CHECK(dir->create(name, NodeType::regular));
    auto* file = dir->lookup(ex ? "123456789012🌍sΩ文é" : "123456789012🌍☃Ω文É");
    CHECK(file && (file->metadata().mode & 0777) == 0640);
    std::array<B, 4> data{B{1}, B{2}, B{3}, B{4}};
    CHECK(file->write(4095, data));
    CHECK(file->set_times(
        {TimestampChange::Kind::value, 1709251221, 0},
        {TimestampChange::Kind::value, 1709251221, 870000000}
    ));
    CHECK(!file->set_times({}, {TimestampChange::Kind::value, -1, 0}));
    CHECK(fs->sync());
    CHECK(dir->filesystem_statistics().value().free_blocks == free - 2);
    if (!ex)
    {
        CHECK(get(disk[1], 488) == free - 2 && get(disk[7], 488) == free - 2 && get(disk[1], 492) == 5);
        CHECK(disk[162][32] == B{0x42} && disk[162][64] == B{1});
        for (unsigned kind = 0; kind < 3; ++kind)
        {
            auto bad = disk;
            if (!kind)
            {
                bad[162][45] ^= B{1};
            }
            if (kind == 1)
            {
                put(bad[162], 33, 0xd800, 2);
            }
            if (kind == 2)
            {
                bad[162][32] = B{0x41};
            }
            reject(bad);
        }
    }
    else
    {
        const auto heap = get(disk[0], 88);
        CHECK(disk[heap][119] == B{0xf2});
        for (unsigned kind = 0; kind < 5; ++kind)
        {
            auto bad = disk;
            auto& entries = bad[heap];
            if (!kind)
            {
                entries[98] ^= B{1};
            }
            if (kind == 1)
            {
                put(entries, 136, ~u64{}, 8);
            }
            if (kind == 2)
            {
                put(entries, 148, 2);
            }
            if (kind == 3)
            {
                entries[132] ^= B{1};
            }
            if (kind == 4)
            {
                put(entries, 152, ~u64{}, 8);
            }
            if (kind)
            {
                set_sum(entries, 96);
            }
            reject(bad);
        }
    }
    fs = std::make_unique<FatFileSystem>();
    if (ex)
    {
        options.utc_quarters = 5;
    }
    CHECK(fs->mount(disk, true, options) && fs->info().volume_label.view() == label);
    dir = fs->root();
    file = dir->lookup(name);
    CHECK(file);
    auto attrs = file->metadata().attributes;
    CHECK(attrs.has(Attribute::access_time) && attrs.has(Attribute::modification_time));
    CHECK(
        attrs.modification.seconds == (ex ? 1709251221 : 1709251220)
        && attrs.modification.nanoseconds == (ex ? 870000000u : 0u)
    );
    CHECK(attrs.access.seconds == (ex ? 1709251220 : 1709164800 + 12600));
    auto read = file->read(4094, 5);
    CHECK(read && read.value().size == 5 && read.value().data[0] == B{} && read.value().data[4] == B{4});
    CHECK(dir->create("sub", NodeType::directory));
    auto* sub = dir->lookup("sub");
    CHECK(sub && !dir->rename("sub", *sub, "cycle"));
    CHECK(sub->create("replace", NodeType::regular));
    auto old = sub->lookup_child_retained("replace");
    CHECK(old && old.value()->write(0, data));
    CHECK(dir->rename(name, *sub, "replace") && sub->lookup("replace") == file && !dir->lookup(name));
    CHECK(old.value()->metadata().link_count == 0 && old.value()->read(0, 4).value().size == 4);
    CHECK(!fs->sync() && old.value()->release());
    CHECK(sub->rename("replace", *sub, "Replace") && file->name() == "Replace");
    CHECK(dir->create("parent", NodeType::directory));
    CHECK(dir->rename("sub", *dir->lookup("parent"), "deep"));
    CHECK(fs->sync());
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk, true, options));
    auto* parent = fs->root()->lookup("parent");
    CHECK(parent && parent->lookup("deep"));
    sub = parent->lookup("deep");
    CHECK(sub->lookup("..") == parent && sub->lookup("Replace") && sub->remove("Replace", false));
    CHECK(parent->remove("deep", true) && fs->root()->remove("parent", true) && fs->sync());
    CHECK(fs->root()->filesystem_statistics().value().free_blocks == free);
}

void history()
{
    Disk disk = exfat(), cut = disk;
    disk.trace = true;
    auto provider = std::make_unique<FatFileSystem>();
    CHECK(provider->mount(disk));
    auto* root = provider->root();
    std::mt19937 random(404);
    std::map<std::string, Data> model;
    unsigned cuts = 0;
    for (unsigned step = 0; step < 80; ++step)
    {
        const auto before = model;
        const auto key = std::string(1, static_cast<char>('a' + random() % 4));
        auto* node = root->lookup(key);
        CHECK(bool(node) == model.contains(key));
        std::string target;
        bool writing = false;
        if (!node)
        {
            CHECK(root->create(key, NodeType::regular));
            model[key] = {};
        }
        else
        {
            switch (random() % 5)
            {
                case 0:
                    CHECK(root->remove(key, false));
                    model.erase(key);
                    break;
                case 1:
                    target = std::string(1, static_cast<char>('a' + random() % 4));
                    CHECK(root->rename(key, *root, target));
                    if (key != target)
                    {
                        model[target] = model[key];
                        model.erase(key);
                    }
                    break;
                case 2:
                {
                    const usize size = random() % 1600;
                    CHECK(node->truncate(size));
                    model[key].resize(size);
                    break;
                }
                default:
                {
                    const usize offset = (random() % 3) * 512 + random() % 400;
                    Data payload(1 + random() % 100, B(random()));
                    writing = true;
                    CHECK(node->write(offset, payload));
                    auto& data = model[key];
                    data.resize(std::max(data.size(), offset + payload.size()));
                    std::copy(payload.begin(), payload.end(), data.begin() + offset);
                }
            }
        }
        CHECK(provider->sync());
        for (const auto& [sector, bytes] : disk.log)
        {
            ++cuts;
            cut[sector] = bytes;
            const bool dirty = cut[0][106] == B{2};
            auto recovered = std::make_unique<FatFileSystem>();
            CHECK(recovered->mount(cut));
            auto* dir = recovered->root();
            CHECK(dir->filesystem_statistics().value().read_only == dirty);
            if (dirty)
            {
                CHECK(!dir->create("forbidden", NodeType::regular));
            }
            auto list = dir->list();
            CHECK(list);
            if (!dirty)
            {
                CHECK(list.value().count == model.size());
            }
            for (char ch = 'a'; ch <= 'd'; ++ch)
            {
                std::string name(1, ch);
                auto* current = dir->lookup(name);
                if (!current)
                {
                    CHECK(
                        !model.contains(name) || (dirty && (!before.contains(name) || name == target || name == key))
                    );
                    continue;
                }
                auto result = current->read(0, 4096);
                CHECK(result);
                Data observed(result.value().data.begin(), result.value().data.begin() + result.value().size);
                const auto matches = [&](const auto& state)
                { return state.contains(name) && observed == state.at(name); };
                // A sector overwrite can land before the extension publishes EOF.
                const bool prefix = dirty && writing && name == key && observed.size() == before.at(key).size()
                                    && observed.size() <= model.at(key).size()
                                    && std::equal(observed.begin(), observed.end(), model.at(key).begin());
                CHECK(matches(model) || (dirty && matches(before)) || prefix);
            }
            CHECK(cut.writes == 0);
        }
        disk.log.clear();
    }
    CHECK(cuts > 200 && disk.flushes > 80);
    std::printf("exFAT history passed, %u cuts\n", cuts);
}

void split_set()
{
    Disk d = exfat(), cut = d;
    d.trace = true;
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(d));
    for (auto name : {"one", "two", "three", "four", "five"})
    {
        CHECK(fs->root()->create(name, NodeType::regular));
    }
    CHECK(fs->root()->lookup("five")->truncate(1400));
    CHECK(fs->root()->lookup("five")->truncate(10));
    CHECK(fs->sync());
    CHECK(d[get(d[0], 88)][480] == B{0x85});
    for (auto& [at, data] : d.log)
    {
        cut[at] = data;
        auto mounted = std::make_unique<FatFileSystem>();
        CHECK(mounted->mount(cut, false));
        if (auto* file = mounted->root()->lookup("five"))
        {
            const auto size = file->metadata().size;
            CHECK(!size || size == 10 || size == 1400);
        }
    }
}

void both(Data& d, usize at, u32 value, usize n = 4)
{
    put(d, at, value, n);
    for (usize i = 0; i < n; ++i)
    {
        d[at + 2 * n - 1 - i] = B(value >> (8 * i));
    }
}

usize record(Data& d, usize at, u32 block, u32 length, u8 flags, std::string_view id, Data extra = {})
{
    const auto n = 33 + id.size() + (1 - id.size() % 2) + extra.size();
    CHECK(n <= 255 && at + n <= d.size());
    d[at] = B(n);
    both(d, at + 2, block);
    both(d, at + 10, length);
    d[at + 18] = B{124};
    d[at + 19] = B{2};
    d[at + 20] = B{29};
    d[at + 25] = B(flags);
    both(d, at + 28, 1, 2);
    d[at + 32] = B(id.size());
    raw(d, at + 33, id);
    std::copy(extra.begin(), extra.end(), d.begin() + at + n - extra.size());
    return at + n;
}

std::string wide(std::u16string_view name)
{
    std::string result;
    for (auto c : name)
    {
        result.push_back(static_cast<char>(c >> 8));
        result.push_back(static_cast<char>(c));
    }
    return result;
}

Disk iso(bool ridge, bool joliet)
{
    Disk d(48, 2048);
    const std::string self(1, 0), parent(1, 1);
    for (unsigned i = 16; i <= 18; ++i)
    {
        auto& v = d[i];
        v[0] = B(i == 16 ? 1 : i == 17 && joliet ? 2 : 255);
        raw(v, 1, "CD001");
        v[6] = B{1};
        if (v[0] == B{255})
        {
            continue;
        }
        if (i == 17)
        {
            raw(v, 88, "%/E");
            raw(v, 40, wide(u"JOLIET"));
        }
        else
        {
            raw(v, 40, "DISC");
        }
        both(v, 80, 48);
        both(v, 120, 1, 2);
        both(v, 124, 1, 2);
        both(v, 128, 2048, 2);
        const u32 root = i == 16 ? 20 : 21;
        record(v, 156, root, 2048, 2, self);
        auto& dir = d[root];
        Data sp;
        const bool rr = ridge && i == 16;
        if (rr)
        {
            sp = {B{'S'}, B{'P'}, B{7}, B{1}, B{190}, B{239}, B{}};
        }
        usize at = record(dir, 0, root, 2048, 2, self, sp);
        at = record(dir, at, root, 2048, 2, parent);
        Data extra;
        if (rr)
        {
            extra.resize(36);
            raw(extra, 0, "NM");
            extra[2] = B{8};
            extra[3] = B{1};
            extra[4] = B{1};
            raw(extra, 5, "Alt");
            raw(extra, 8, "CE");
            extra[10] = B{28};
            extra[11] = B{1};
            both(extra, 12, 30);
            both(extra, 20, 122);
            both(extra, 28, 57);
            auto& more = d[30];
            raw(more, 122, "NM");
            more[124] = B{9};
            more[125] = B{1};
            raw(more, 127, "Name");
            raw(more, 131, "PX");
            more[133] = B{36};
            more[134] = B{1};
            both(more, 135, 0100755);
            both(more, 143, 1);
            raw(more, 167, "TF");
            more[169] = B{12};
            more[170] = B{1};
            more[171] = B{2};
            more[172] = B{124};
            more[173] = B{3};
            more[174] = B{1};
            more[178] = B{4};
        }
        const auto name = i == 16 ? std::string("TEXT.TXT;1") : wide(u"雪🌎.txt;1");
        at = record(dir, at, 23, 2048, 128, name, extra);
        at = record(dir, at, 27, 4, 0, name);
        if (rr)
        {
            Data link(14);
            raw(link, 0, "SL");
            link[2] = B{14};
            link[3] = B{1};
            link[6] = B{7};
            raw(link, 7, "AltName");
            record(dir, at, 0, 0, 0, "LINK;1", link);
        }
    }
    raw(d[23], 2046, "AB");
    raw(d[27], 0, "CDEF");
    return d;
}

void optical()
{
    for (int variant = 0; variant < 3; ++variant)
    {
        auto d = iso(variant == 2, variant != 0);
        auto provider = std::make_unique<IsoFileSystem>();
        const auto root = mount_volume(d, {.iso = provider.get()}, false, {.uid = 88, .mask = 0027});
        CHECK(root && provider->joliet() == (variant == 1) && provider->rock_ridge() == (variant == 2));
        CHECK(provider->label() == (variant == 1 ? "JOLIET" : "DISC"));
        auto* file = root.value()->lookup(variant == 2 ? "AltName" : variant == 1 ? "雪🌎.txt" : "TEXT.TXT");
        CHECK(file && file->metadata().uid == 88 && file->size64().value() == 2052);
        auto part = file->read(2046, 10);
        CHECK(part && part.value().size == 6 && !std::memcmp(part.value().data.data(), "ABCDEF", 6));
        CHECK(!file->write(0, {}) && !root.value()->create("x", NodeType::regular) && d.writes == 0);
        CHECK(root.value()->list().value().count == (variant == 2 ? 2u : 1u));
        if (variant == 2)
        {
            CHECK(file->metadata().attributes.modification.seconds == 1709251200 - 3600);
            CHECK((file->metadata().mode & 0777) == 0550);
            auto* link = root.value()->lookup("LINK");
            std::array<B, 32> target{};
            CHECK(link && link->read_link(target).value() == 7 && !std::memcmp(target.data(), "AltName", 7));
        }
    }
    {
        // ECMA-119 9.1.5: a date of zero bytes is not specified.
        auto d = iso(true, false);
        std::fill_n(d[20].begin() + 86 + 7, 7, B{});
        std::fill_n(d[30].begin() + 172, 7, B{});
        auto provider = std::make_unique<IsoFileSystem>();
        const auto root = mount_volume(d, {.iso = provider.get()}, false, {});
        CHECK(root);
        auto* file = root.value()->lookup("AltName");
        CHECK(file && !file->metadata().attributes.has(Attribute::modification_time));
    }
    for (unsigned i = 0; i < 8; ++i)
    {
        auto d = iso(i == 4, false);
        if (i == 0)
        {
            d[16][84] ^= B{1};
        }
        if (i == 1)
        {
            both(d[20], 70, 48);
        }
        if (i == 2)
        {
            d[20][68] = B{1};
        }
        if (i == 3)
        {
            d[20][112] = B{};
        }
        if (i == 4)
        {
            auto& more = d[30];
            raw(more, 122, "CE");
            more[124] = B{28};
            both(more, 126, 30);
            both(more, 134, 122);
            both(more, 142, 28);
            std::fill(more.begin() + 150, more.begin() + 179, B{});
        }
        if (i == 5)
        {
            d[20][93] = B{2}, both(d[20], 70, 20);
        }
        if (i == 6)
        {
            d[20][100] = B{255};
        }
        if (i == 7)
        {
            d[20][112 + 33] = B{'X'};
        }
        auto fs = std::make_unique<IsoFileSystem>();
        CHECK(!fs->mount(d) && !fs->root() && d.reads < 100 && !d.writes);
    }
}

void probe()
{
    Disk d(1000);
    for (unsigned i = 16; i < 100; ++i)
    {
        raw(d[i * 4], 1, "CD001");
        d[i * 4][6] = B{1};
    }
    CHECK(!probe_volume(d) && d.reads == 66 && !d.writes);
    put(d[2], 56, 0xef53, 2);
    d[2][96] = B{64};
    CHECK(probe_volume(d).value() == VolumeType::ext4);
    Disk tiny(1);
    CHECK(!probe_volume(tiny) && tiny.reads == 1);
}

// A cached read and an eviction exclude each other. The first registered
// callback runs with the reclaim lock held, before the file's pages go.
void reclaimed(memory::MemoryManager& manager, Node& file, Disk& disk)
{
    using Cache = memory::FrameAllocator::Cache;
    auto& frames = manager.frames();

    struct Probe final : Cache
    {
        Node* node{};
        std::thread reader;
        std::atomic<bool> done{};
        bool overlapped{};
    } probe;

    probe.node = &file;
    probe.evict = [](Cache& cache) -> usize
    {
        auto& self = static_cast<Probe&>(cache);
        if (self.reader.joinable())
        {
            return 0;
        }
        self.reader = std::thread(
            [&self]
            {
                const smp::ScopedHostedCpu cpu(1);
                CHECK(self.node->read(0, 4));
                self.done = true;
            }
        );
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (!self.done && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::yield();
        }
        self.overlapped = self.done;
        return 0;
    };
    // Another sector each time, so FAT's own last range does not answer.
    CHECK(file.read(1024, 4));
    frames.register_cache(probe);
    CHECK(frames.trim_clean(~usize{0}));
    probe.reader.join();
    CHECK(!probe.overlapped);
    frames.unregister_cache(probe);

    // Pressure during a fill is served when the provider leaves.
    CHECK(file.read(1024, 4));
    const auto resident = frames.used_frames();
    CHECK(frames.trim_clean(~usize{0}));
    disk.on_read = [&] { static_cast<void>(frames.trim_clean(~usize{0})); };
    CHECK(file.read(0, 4));
    disk.on_read = {};
    CHECK(frames.used_frames() < resident);
}

void cached()
{
    using namespace ok::memory;
    alignas(4096) static std::array<B, 256 * 4096> ram{};
    static MemoryManager manager;
    PhysicalMemoryMap map;
    CHECK(map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), RegionType::usable}, MapSource::fdt));
    CHECK(map.normalize(4096) && manager.initialize(map, 4096) && manager.initialize_objects());
    MediaOptions opts{.memory = &manager};
    auto d = exfat();
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(d, true, opts));
    auto root = fs->root();
    CHECK(root->create("cached", NodeType::regular));
    Node* n = root->lookup("cached");
    Data data(10, B{5});
    CHECK(n->write(12, data) && n->read(12, 10).value().data[2] == B{5});
    CHECK(n->read(0, 5));
    auto reads = d.reads;
    CHECK(n->read(12, 10) && reads == d.reads);
    data[2] = B{7};
    CHECK(n->write(12, data) && reads == d.reads);
    CHECK(n->read(0, 22).value().data[14] == B{7});
    CHECK(n->truncate(12) && n->truncate(22) && n->read(12, 10).value().data[2] == B{});
    CHECK(n->write(0, Data(4096, B{5})) && n->write(4096, Data(4096, B{5})));
    reclaimed(manager, *n, d);
    auto cd = iso(false, false);
    auto optical = std::make_unique<IsoFileSystem>();
    CHECK(optical->mount(cd, opts));
    n = optical->root()->lookup("TEXT.TXT");
    CHECK(n && n->read(2046, 6));
    reads = cd.reads;
    CHECK(n->read(2048, 4).value().data[0] == B{'C'} && reads == cd.reads);
    reclaimed(manager, *n, cd);
}

void names()
{
    auto d = exfat();
    auto provider = std::make_unique<FatFileSystem>();
    auto vfs = std::make_unique<VirtualFileSystem>();
    CHECK(provider->mount(d));
    auto* root = provider->root();
    CHECK(vfs->create("/media", NodeType::directory) && vfs->mount("/media", *root));
    CHECK(vfs->create("/media/a", NodeType::regular));
    auto watch = notify::create(nullptr, {}, 1, false).value();
    CHECK(
        notify::add(
            watch,
            notify::identify(*root, root->metadata()),
            provider.get(),
            1,
            notify::moved_from | notify::moved_to,
            notify::detach_sequence
        )
    );
    CHECK(vfs->rename("/media/a", "/media/longer") && vfs->lookup("/media/longer"));
    std::array<u32, 2> cookies{};
    unsigned count = 0;
    auto events = notify::read(
        watch,
        256,
        [](u64) { return Status{}; },
        [&](const B* record, usize)
        {
            CHECK(count < 2 && record[4] == B(count ? notify::moved_to : notify::moved_from));
            std::memcpy(&cookies[count++], record + 8, 4);
            return true;
        }
    );
    CHECK(events && count == 2 && cookies[0] && cookies[0] == cookies[1]);
    notify::release(watch);
}

void queued_range(Disk disk)
{
    static i64 now;
    now = 1709251220;
    MediaOptions options{
        .clock = [](EpochTimestamp& t)
        {
            t.seconds = now;
            return true;
        }
    };
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk, true, options));
    CHECK(fs->root()->create("range", NodeType::regular));
    auto* file = fs->root()->lookup("range");
    Data expected(18 * 4096, B{23}), bytes(65536);
    CHECK(file && file->write(0, expected) && fs->sync());
    constexpr usize start = 4095;
    CHECK(file->read_positioned(start, bytes).value() == bytes.size());
    CHECK(bytes.front() == B{23} && bytes.back() == B{23});
    disk.queue_bytes = 8192;
    const auto reads = disk.reads;
    now += 4;
    std::fill(bytes.begin(), bytes.end(), B{79});
    CHECK(file->write(start, bytes) && disk.reads == reads && disk.submitted == 9 && !disk.pending);
    disk.queue_bytes = 512;
    bytes[0] = B{12};
    now += 2;
    CHECK(file->write(start, {bytes.data(), 1}) && disk.reads == reads && disk.submitted == 9);
    CHECK(fs->sync());
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk));
    file = fs->root()->lookup("range");
    CHECK(file && file->metadata().attributes.modification.seconds == now);
    std::copy(bytes.begin(), bytes.end(), expected.begin() + start);
    bytes.resize(expected.size());
    CHECK(file && file->read64(0, bytes).value() == bytes.size() && bytes == expected);
}

void foreign_entries()
{
    auto source = exfat(false, 4096);
    const auto root_at = get(source[0], 88);
    {
        auto bad = source;
        put(bad[24], 4, 0);
        reject(bad);
        bad = source;
        put(bad[8], 4092, 0);
        boot_sum(bad);
        reject(bad);
    }
    Disk disk(source.blocks * 8);
    for (const auto& [index, block] : source.sectors)
    {
        CHECK(disk.write_blocks(index * 8, block));
    }
    queued_range(disk);
    queued_range(fat32());

    MediaOptions options{
        .clock =
            [](EpochTimestamp& t)
        {
            t.seconds = 1709251221;
            t.nanoseconds = 123456789;
            return true;
        },
        .utc_quarters = 23
    };
    auto fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk, true, options));
    CHECK(fs->root()->create("name", NodeType::regular) && fs->sync());
    auto& root = disk[root_at * 8];
    root[128 + 6] = B{0xcd};
    root[160 + 31] = B{0xab};
    set_sum(root, 96);
    options.clock = [](EpochTimestamp&) { return false; };
    options.utc_quarters = 0;
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk, true, options));
    auto* file = static_cast<FatNode*>(fs->root()->lookup("Name"));
    CHECK(file);
    auto creation = file->creation_time();
    CHECK(creation && creation.value().seconds == 1709251221 && creation.value().nanoseconds == 120000000);
    CHECK(!file->set_times({}, {TimestampChange::Kind::now}));
    const auto reads = disk.reads;
    CHECK(file->write64(4095, Data(200, B{77})) && fs->sync());
    CHECK(disk.reads - reads < 100);
    CHECK(root[134] == B{0xcd} && root[191] == B{0xab});
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(disk));
    auto* node = fs->root()->lookup("name");
    CHECK(node && node->read(4095, 200).value().data[199] == B{77});
    notify::PathName alias;
    alias.self = notify::identify(*node, node->metadata());
    alias.parent = notify::identify(*fs->root(), fs->root()->metadata());
    alias.changes = notify::change_count(alias.parent).load();
    CHECK(alias.name.assign("NAME") && notify::follow(alias));
    CHECK(fs->root()->rename("Name", *fs->root(), "renamed") && alias.name.view() == "renamed");
    CHECK(fs->root()->remove("RENAMED", false) && alias.unlinked && fs->sync());

    auto occupied = exfat();
    auto& bitmap = occupied[get(occupied[0], 88) + 1];
    std::fill_n(bitmap.begin(), 31, B{255});
    fs = std::make_unique<FatFileSystem>();
    CHECK(fs->mount(occupied));
    CHECK(fs->root()->create("last", NodeType::regular));
    const auto before = occupied.reads;
    CHECK(fs->root()->lookup("last")->truncate(512));
    CHECK(occupied.reads - before < 30 && fs->sync());
    std::puts("foreign entries, sector translation and alias checks passed");
}

void reference(std::string_view program, const char* path)
{
    auto* stream = std::fopen(path, "r+b");
    CHECK(stream && !std::fseek(stream, 0, SEEK_END));
    Disk disk(static_cast<u64>(std::ftell(stream)) / 512);
    std::rewind(stream);
    Data data(512);
    for (u64 i = 0; i < disk.blocks; ++i)
    {
        CHECK(std::fread(data.data(), 1, 512, stream) == 512);
        if (std::any_of(data.begin(), data.end(), [](B b) { return b != B{}; }))
        {
            disk[i] = data;
        }
    }
    if (program == "genisoimage")
    {
        auto fs = std::make_unique<IsoFileSystem>();
        CHECK(fs->mount(disk));
        Node* file = fs->root()->lookup("Mixed Name.txt");
        CHECK(file && !std::memcmp(file->read(0, 6).value().data.data(), "sample", 6));
    }
    else
    {
        auto fs = std::make_unique<FatFileSystem>();
        CHECK(fs->mount(disk) && fs->info().volume_label.view() == "MEDIA");
        disk.trace = true;
        CHECK(fs->root()->create("test.Ω🌍", NodeType::regular));
        CHECK(fs->root()->lookup("test.Ω🌍")->write(33, Data(800, B{3})) && fs->sync());
        for (auto& [i, value] : disk.log)
        {
            CHECK(
                !std::fseek(stream, static_cast<long>(i * 512), SEEK_SET)
                && std::fwrite(value.data(), 1, 512, stream) == 512
            );
        }
    }
    CHECK(!std::fclose(stream));
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 3)
    {
        reference(argv[1], argv[2]);
        return 0;
    }
    foreign_entries();
    if (argc == 2 && std::string_view{argv[1]} == "foreign")
    {
        return 0;
    }
    probe();
    damage();
    tolerated();
    for (const bool counted : {false, true})
    {
        full(false, counted);
        full(true, counted);
    }
    fragmented();
    large();
    roundtrip(false);
    roundtrip(true);
    split_set();
    history();
    optical();
    cached();
    names();
    std::puts("media hosted models passed");
}
