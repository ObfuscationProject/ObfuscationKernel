// Hosted model. Guard pages catch overreads even in inline assembly.
#include "ok/arch/bytes.hpp"
#include "ok/net/ip.hpp"
#include "ok/sched/resources.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

namespace
{
using namespace ok;
namespace wire = net::wire;
constexpr usize page = 4096;
constexpr usize width = sizeof(uptr);
using Buffer = std::array<u8, page + 64>;

u16 reference(const u8* data, usize length, u32 seed)
{
    u64 total = seed;
    for (usize i = 0; i < length; ++i)
    {
        total += u32{data[i]} << (i % 2 ? 0 : 8);
    }
    while (total >> 16)
    {
        total = (total & 65535) + (total >> 16);
    }
    return static_cast<u16>(total);
}

void compare(const Buffer& input, usize from, usize to, usize length)
{
    Buffer bytes, expected;
    const auto* in = input.data() + from;
    auto* out = bytes.data() + to;
    expected.fill(0xad);
    for (usize i = 0; i < length; ++i)
    {
        expected[to + i] = in[i];
    }
    for (auto transfer : {bulk::copy, bulk::move, bulk::read_shared, bulk::write_shared})
    {
        bytes.fill(0xad);
        transfer(out, in, length);
        assert(bytes == expected);
    }
    const wire::Bytes source{reinterpret_cast<const std::byte*>(in), length};
    const u32 seed = 0xffffabcd;
    const u16 check = reference(in, length, seed);
    assert(wire::sum(source, seed) == check);
    auto* output = reinterpret_cast<std::byte*>(out);
    bytes.fill(0xad);
    const auto split = length / 2;
    const auto partial = wire::copy_sum(output, source.first(split), seed);
    assert(wire::copy_sum(output + split, source.subspan(split), partial, split % 2) == check);
    assert(bytes == expected);

    // Model the opposite native word order, including a partial last word.
    Buffer opposite;
    for (usize i = 0; i < length; ++i)
    {
        const auto start = i - i % width;
        opposite[i] = in[start + width <= length ? start + width - 1 - i % width : i];
    }
    constexpr bool little = std::endian::native != std::endian::little;
    assert(
        (wire::checksum_detail::accumulate<false, little>(
             {reinterpret_cast<const std::byte*>(opposite.data()), length},
             nullptr,
             seed,
             false
         )
         == check)
    );

    for (auto value : {u8{0}, u8{0xda}})
    {
        bytes.fill(0xad);
        bulk::fill(out, value, length);
        for (usize i = 0; i < length; ++i)
        {
            expected[to + i] = value;
        }
        assert(bytes == expected);
        if (!value)
        {
            bytes.fill(0xad);
            bulk::zero_shared(out, length);
            assert(bytes == expected);
        }
    }
    for (usize dest : {to, to + width, to + 2 * width})
    {
        bytes = expected = input;
        for (usize i = 0; i < length; ++i)
        {
            expected[dest + i] = input[width + from + i];
        }
        bulk::move(bytes.data() + dest, bytes.data() + width + from, length);
        assert(bytes == expected);
    }
}

void edges()
{
    const auto size = static_cast<usize>(sysconf(_SC_PAGESIZE));
    auto* p = static_cast<u8*>(mmap(nullptr, 5 * size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(p != MAP_FAILED);
    auto* a = p + size;
    auto* b = p + 3 * size;
    assert(!mprotect(a, size, PROT_READ | PROT_WRITE));
    assert(!mprotect(b, size, PROT_READ | PROT_WRITE));
    for (usize i = 0; i < size; ++i)
    {
        a[i] = static_cast<u8>(i * 197);
    }
    assert(!mprotect(a, size, PROT_READ));
    for (usize n = 0; n <= 300; ++n)
    {
        for (usize length : {n, size - n})
        {
            for (auto* in : {a, a + size - length})
            {
                for (auto* out : {b, b + size - length})
                {
                    bulk::fill(out, 0xbe, length);
                    bulk::copy(out, in, length);
                    assert(!std::memcmp(out, in, length));
                    bulk::zero_shared(out, length);
                    bulk::read_shared(out, in, length);
                    assert(!std::memcmp(out, in, length));
                    bulk::write_shared(out, in, length);
                    assert(!std::memcmp(out, in, length));
                    const wire::Bytes src{reinterpret_cast<const std::byte*>(in), length};
                    assert(wire::copy_sum(reinterpret_cast<std::byte*>(out), src, 0) == reference(in, length, 0));
                }
            }
        }
    }
    assert(!munmap(p, 5 * size));
}

void rings()
{
    using namespace sched;
    std::array<std::byte, max_pipe_capacity> storage{};
    PipeBuffer ring{};
    ring.data = storage.data();
    ring.paged = true;
    ring.capacity = max_pipe_capacity;
    for (usize i = 0; i < ring.pages.size(); ++i)
    {
        ring.pages[i] = reinterpret_cast<uptr>(storage.data() + (ring.pages.size() - i) * pipe_capacity);
    }
    std::array<std::byte, 2 * pipe_capacity + 31> data{}, result{};
    for (usize i = 0; i < data.size(); ++i)
    {
        data[i] = std::byte{static_cast<u8>((i * 89) ^ (i >> 8))};
    }
    for (usize head : {pipe_capacity - 5, max_pipe_capacity - 17})
    {
        ring.head = head;
        ring.transfer(3, std::span<const std::byte>{data});
        for (usize i = 0; i < data.size(); ++i)
        {
            assert(ring.byte(3 + i) == data[i]);
        }
        result.fill(std::byte{});
        ring.transfer(3, std::span<std::byte>{result});
        assert(result == data);
    }
    ring.paged = false;
    ring.head = pipe_capacity - 1;
    ring.transfer(0, std::span<const std::byte>{data.data(), pipe_capacity});
    ring.transfer(0, std::span<std::byte>{result.data() + 1, pipe_capacity});
    assert(!std::memcmp(result.data() + 1, data.data(), pipe_capacity));
}
} // namespace

int main()
{
    Buffer bytes;
    for (usize i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = static_cast<u8>((i * 131) ^ (i >> 4));
    }
    for (usize from = 0; from < width; ++from)
    {
        for (usize to = 0; to < width; ++to)
        {
            for (usize n = 0; n <= 300; ++n)
            {
                compare(bytes, from, to, n);
            }
            for (usize n = page - width; n <= page + width; ++n)
            {
                compare(bytes, from, to, n);
            }
        }
    }
    bytes.fill(255);
    compare(bytes, 0, 0, page);
    edges();
    rings();
    std::printf(
        "BYTES_MODEL_PASS strings=%d width=%zu overlap=1 guards=1 endian=both rings=1 guest=0\n",
        bulk::detail::strings,
        width
    );
}
