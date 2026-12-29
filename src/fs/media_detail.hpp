#pragma once

#include "ok/fs/media.hpp"

namespace ok::fs::media
{
struct Units
{
    std::array<u16, 260> data{};
    usize size{};
};

inline bool decode(std::string_view text, Units& out)
{
    out.size = 0;
    for (usize i = 0; i < text.size();)
    {
        const u8 head = static_cast<u8>(text[i++]);
        if (!head || (head >= 0x80 && head < 0xc2) || head > 0xf4)
        {
            return false;
        }
        const unsigned extra = head < 128 ? 0 : head < 224 ? 1 : head < 240 ? 2 : 3;
        u32 code = head & (extra ? (0x3f >> extra) : 0x7f);
        if (extra > text.size() - i)
        {
            return false;
        }
        for (unsigned j = 0; j < extra; ++j)
        {
            const u8 b = static_cast<u8>(text[i++]);
            if ((b & 0xc0) != 0x80)
            {
                return false;
            }
            code = (code << 6) | (b & 63);
        }
        if ((extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) || code > 0x10ffff
            || (code >= 0xd800 && code <= 0xdfff) || out.size + (code >= 0x10000 ? 2 : 1) > 255)
        {
            return false;
        }
        if (code >= 0x10000)
        {
            code -= 0x10000;
            out.data[out.size++] = static_cast<u16>(0xd800 + (code >> 10));
            code = 0xdc00 + (code & 1023);
        }
        out.data[out.size++] = static_cast<u16>(code);
    }
    return true;
}

template <usize N>
Status encode(const Units& in, FixedString<N>& out)
{
    out.clear();
    for (usize i = 0; i < in.size; ++i)
    {
        u32 code = in.data[i];
        if (!code || (code >= 0xdc00 && code <= 0xdfff))
        {
            return Status::io_error("invalid UTF-16 unit");
        }
        if (code >= 0xd800 && code < 0xdc00)
        {
            if (++i == in.size || (in.data[i] & 0xfc00) != 0xdc00)
            {
                return Status::io_error("missing low surrogate");
            }
            code = 0x10000 + ((code - 0xd800) << 10) + (in.data[i] & 1023);
        }
        const unsigned extra = code < 128 ? 0 : code < 2048 ? 1 : code < 65536 ? 2 : 3;
        const u32 prefix = extra == 0 ? 0 : extra == 1 ? 0xc0 : extra == 2 ? 0xe0 : 0xf0;
        if (!out.append(static_cast<char>(prefix | (code >> (6 * extra)))))
        {
            return Status::name_too_long();
        }
        for (unsigned j = extra; j; --j)
        {
            if (!out.append(static_cast<char>(0x80 | ((code >> (6 * (j - 1))) & 63))))
            {
                return Status::name_too_long();
            }
        }
    }
    return {};
}

struct Date
{
    u32 year, month, day, hour, minute, second;
};

inline u32 days(u32 year, u32 month)
{
    constexpr u8 lengths[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return lengths[month - 1] + (month == 2 && !(year % 4) && (year % 100 || !(year % 400)));
}

inline bool epoch(Date d, int quarters, u32 hundredths, EpochTimestamp& out)
{
    if (d.year < 1900 || d.year > 2155 || !d.month || d.month > 12 || !d.day || d.day > days(d.year, d.month)
        || d.hour > 23 || d.minute > 59 || d.second > 59 || hundredths > 199 || d.second + hundredths / 100 > 59)
    {
        return false;
    }
    i64 count = -25567; // 1900-01-01
    for (u32 y = 1900; y < d.year; ++y)
    {
        count += 337 + days(y, 2);
    }
    for (u32 m = 1; m < d.month; ++m)
    {
        count += days(d.year, m);
    }
    out = {
        (count + d.day - 1) * 86400 + d.hour * 3600 + d.minute * 60 + d.second + hundredths / 100 - quarters * 900,
        (hundredths % 100) * 10000000,
        TimestampSource::media
    };
    return true;
}

inline usize native_size(u64 size)
{
    return size > ~usize{} ? ~usize{} : static_cast<usize>(size);
}

// Clean pages only. The provider serializes fills and invalidates before mutation.
template <class Read>
Result<usize> read_cached(FilePageCache& cache, u64 size, u64 offset, std::span<std::byte> out, Read read)
{
    if (offset >= size || out.empty())
    {
        return usize{0};
    }
    if (out.size() > size - offset)
    {
        out = out.first(static_cast<usize>(size - offset));
    }
    if (!cache.bound())
    {
        if (auto st = read(offset, out); !st)
        {
            return st;
        }
        return out.size();
    }
    usize done = 0;
    while (done < out.size())
    {
        const u64 at = offset + done, index = at / 4096, base = index * 4096;
        const usize within = at % 4096;
        const usize n = out.size() - done < 4096 - within ? out.size() - done : 4096 - within;
        auto page = cache.lookup(index);
        if (!page)
        {
            page = cache.obtain(index);
            if (!page)
            {
                if (auto st = read(at, out.subspan(done)); !st)
                {
                    return st;
                }
                return out.size();
            }
            const usize length = size - base < 4096 ? static_cast<usize>(size - base) : 4096;
            auto st = read(base, {reinterpret_cast<std::byte*>(page.value().address), length});
            if (st)
            {
                st = cache.mark_uptodate(index);
            }
            if (!st)
            {
                static_cast<void>(cache.clear());
                return st;
            }
        }
        bulk::copy(out.data() + done, reinterpret_cast<const std::byte*>(page.value().address) + within, n);
        done += n;
    }
    return done;
}
} // namespace ok::fs::media
