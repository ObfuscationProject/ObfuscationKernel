#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include <sys/mman.h>
#include <unistd.h>

extern "C" void* kernel_memcpy(void*, const void*, size_t);
extern "C" void* kernel_memmove(void*, const void*, size_t);
extern "C" void* kernel_memset(void*, int, size_t);
extern "C" int kernel_memcmp(const void*, const void*, size_t);

int main()
{
    constexpr size_t word = sizeof(void*), span = 12 * word;
    const size_t page = sysconf(_SC_PAGESIZE);
    auto* region = static_cast<unsigned char*>(
        mmap(nullptr, 6 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    );
    assert(region != MAP_FAILED);
    for (size_t end : {2 * page, 5 * page})
    {
        assert(mprotect(region + end, page, PROT_NONE) == 0);
    }
    unsigned char expected[span];
    auto* src = region + 4 * page - span / 2;
    auto* dst = region + page - span / 2;
    for (size_t i = 0; i < span; ++i)
    {
        src[i] = static_cast<unsigned char>(137 * i + 29);
    }
    for (size_t n = 0; n <= 5 * word; ++n)
    {
        for (size_t a = 4 * word; a < 6 * word; ++a)
        {
            for (size_t b = 4 * word; b < 6 * word; ++b)
            {
                std::memcpy(expected, src, span);
                std::memcpy(dst, src, span);
                std::memmove(expected + a, expected + b, n);
                assert(kernel_memmove(dst + a, dst + b, n) == dst + a);
                assert(!std::memcmp(expected, dst, span));
                std::memset(expected + a, -263, n);
                assert(kernel_memset(dst + a, -263, n) == dst + a);
                assert(!std::memcmp(expected, dst, span));
                std::memcpy(expected + a, src + b, n);
                assert(kernel_memcpy(dst + a, src + b, n) == dst + a);
                assert(!std::memcmp(expected, dst, span));
                assert(kernel_memcmp(dst + a, src + b, n) == 0);
                for (size_t i = n; i > 0; --i)
                {
                    dst[a + i - 1] ^= 128;
                    const int diff = kernel_memcmp(dst + a, src + b, n);
                    assert(diff && (diff < 0) == (dst[a + i - 1] < src[b + i - 1]));
                }
            }
        }
        auto* x = region + 2 * page - n;
        auto* y = region + 5 * page - n;
        kernel_memset(x, 1, n);
        kernel_memcpy(y, x, n);
        assert(kernel_memcmp(x, y, n) == 0);
        kernel_memmove(x, x - 1, n);
        kernel_memmove(y - 1, y, n);
    }
    assert(munmap(region, 6 * page) == 0);
    std::puts("PASS kernel memory alignments, page edges and overlaps (host model)");
}
