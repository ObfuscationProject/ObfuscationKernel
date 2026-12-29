#pragma once

// Sparse disks and independent FAT32 and exFAT images for hosted media tests.
#include "ok/driver/block_queue.hpp"
#include "ok/driver/driver.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string_view>
#include <utility>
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

inline void put(Data& d, usize at, u64 value, usize n = 4)
{
    CHECK(at + n <= d.size());
    for (usize i = 0; i < n; ++i)
    {
        d[at + i] = B(value >> (8 * i));
    }
}

inline u32 get(const Data& d, usize at)
{
    u32 value = 0;
    for (usize i = 0; i < 4; ++i)
    {
        value |= std::to_integer<u32>(d[at + i]) << (8 * i);
    }
    return value;
}

inline void raw(Data& d, usize at, std::string_view s)
{
    CHECK(at + s.size() <= d.size());
    std::memcpy(d.data() + at, s.data(), s.size());
}

inline u32 sum(u32 previous, B byte)
{
    return (previous >> 1) + (previous << 31) + std::to_integer<u8>(byte);
}

inline void boot_sum(Disk& disk)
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

inline void set_sum(Data& d, usize at)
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

inline Disk exfat(bool big = false, u32 unit = 512)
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

inline Disk fat32()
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
