#pragma once

#include "ok/core/types.hpp"

#include <array>
#include <span>

namespace ok::user::native
{
// Independent fixed-page encoder for the published LZ4 block format.
class PageBlock
{
public:
    static constexpr usize bytes = 4096;

    static u32 checksum(std::span<const u8> data)
    {
        u32 sum = 2166136261u;
        for (u8 value : data)
        {
            sum = (sum ^ value) * 16777619u;
        }
        return sum;
    }

    usize encode(std::span<const u8, bytes> input, std::span<u8> output)
    {
        last_.fill(0);
        usize written{};
        const auto put = [&](u8 value)
        {
            if (written == output.size())
            {
                return false;
            }
            output[written++] = value;
            return true;
        };
        const auto length = [&](usize n)
        {
            if (n < 15)
            {
                return true;
            }
            n -= 15;
            while (n >= 255)
            {
                if (!put(255))
                {
                    return false;
                }
                n -= 255;
            }
            return put(static_cast<u8>(n));
        };
        usize start{};
        auto sequence = [&](usize end, usize distance, usize run)
        {
            const usize literals = end - start;
            const auto nibble = [](usize n) { return n < 15 ? n : 15; };
            if (!put(static_cast<u8>((nibble(literals) << 4) | nibble(run))) || !length(literals))
            {
                return false;
            }
            for (usize i = start; i < end; ++i)
            {
                if (!put(input[i]))
                {
                    return false;
                }
            }
            return !distance || (put(static_cast<u8>(distance)) && put(static_cast<u8>(distance >> 8)) && length(run));
        };
        for (usize pos = 0; pos <= bytes - 12;)
        {
            u32 word{};
            __builtin_memcpy(&word, input.data() + pos, 4);
            auto& link = last_[(word * 2654435761u) >> 22];
            const usize prior = link;
            link = static_cast<u16>(pos + 1);
            usize n{};
            if (prior)
            {
                while (pos + n < bytes - 5 && input[prior - 1 + n] == input[pos + n])
                {
                    ++n;
                }
            }
            if (n < 4)
            {
                ++pos;
                continue;
            }
            if (!sequence(pos, pos + 1 - prior, n - 4))
            {
                return 0;
            }
            start = pos += n;
        }
        return sequence(bytes, 0, 0) ? written : 0;
    }

    static bool decode(std::span<const u8> input, std::span<u8, bytes> output)
    {
        usize read{}, produced{};
        const auto extend = [&](usize& n)
        {
            if (n < 15)
            {
                return true;
            }
            do
            {
                if (read == input.size())
                {
                    return false;
                }
                n += input[read++];
                if (n > bytes)
                {
                    return false;
                }
            } while (input[read - 1] == 255);
            return true;
        };
        while (read < input.size())
        {
            const u8 token = input[read++];
            usize literal = token >> 4;
            if (!extend(literal) || literal > input.size() - read || literal > bytes - produced)
            {
                return false;
            }
            for (usize i = 0; i < literal; ++i)
            {
                output[produced++] = input[read++];
            }
            if (read == input.size())
            {
                return produced == bytes && literal >= 5 && !(token & 15);
            }
            if (input.size() - read < 2 || produced > bytes - 12)
            {
                return false;
            }
            const usize distance = usize{input[read]} + (usize{input[read + 1]} << 8);
            read += 2;
            usize run = token & 15;
            if (!distance || distance > produced || !extend(run) || run + 4 > bytes - 5 - produced)
            {
                return false;
            }
            for (usize i = 0; i < run + 4; ++i)
            {
                output[produced] = output[produced - distance];
                ++produced;
            }
        }
        return false;
    }

private:
    std::array<u16, 1024> last_{};
};
} // namespace ok::user::native
