// Exercise the real classifier. Stop after the raw diagnostic line,
// before privileged I/O, with CPU identity deliberately unavailable.
#include "../../src/arch/x86_64/execution.cpp"

#include <cassert>
#include <csetjmp>
#include <cstdio>
#include <cstring>

using namespace ok;

static std::jmp_buf fault;
static bool resumed;

static char line[128];
static usize used;

extern "C" void ok_platform_console_write_char(char ch)
{
    assert(used < sizeof(line) - 1);
    line[used++] = ch;
    if (ch == '\n')
    {
        line[used] = 0;
        used = 0;
        std::longjmp(fault, 1);
    }
}

u32 arch::detail::NativeInstructions<arch::Architecture::x86_64>::cpu_index() noexcept
{
    assert(false);
}

void smp::detail::rcu_resume(const char*)
{
    resumed = true;
}

void interrupt::record_timer_latency(TimerWake, u64, u64)
{
    assert(false);
}

bool interrupt::platform_irqs_started()
{
    assert(false);
}

extern "C" void ok_interrupt_top_half(interrupt::IrqLine)
{
    assert(false);
}

extern "C" void ok_interrupt_tick()
{
    assert(false);
}

extern "C" void ok_interrupt_wake()
{
    assert(false);
}

void check_fault(uptr vector)
{
    arch::execution::SavedTrap saved{};
    saved.cs = 8;
    saved.vector = vector;
    if (!setjmp(fault))
    {
        arch::execution::ok_x86_execution_kernel_trap(&saved);
        assert(false);
    }
    assert(!resumed);
}

// Enter the actual IST stubs with a synthetic PC and saved CS.
void check_ist(uptr vector, uptr cs)
{
    if (!setjmp(fault))
    {
        asm volatile("pushq $0; pushq $0; pushq $2; pushq %0; pushq $0x1234; jmp *%1"
                     :
                     : "r"(cs), "r"(arch::execution::ok_x86_execution_vectors[vector])
                     : "memory");
        __builtin_unreachable();
    }
    char expected[sizeof(line)];
    std::snprintf(
        expected,
        sizeof(expected),
        "OK_NATIVE_KERNEL_FAULT vector=%016lx pc=0000000000001234 error=0000000000000000\n",
        static_cast<unsigned long>(vector)
    );
    assert(!resumed && std::strcmp(line, expected) == 0);
}

// Exercise only the translation and movement inside a window.
void check_copies()
{
    using namespace arch::execution;
    Table directory{}, leaves{};
    alignas(page_size) u8 low[page_size]{}, high[page_size]{};
    Space space{};
    // Table entries hold physical addresses, which the copy reaches through the direct map.
    space.roots.directories[user_begin >> 30] = &directory;
    directory.entries[(user_begin >> 21) & 511] = arch::physical_address(&leaves) | present | arch::execution::user;
    auto& first = leaves.entries[(user_begin >> 12) & 511];
    auto& second = leaves.entries[((user_begin >> 12) + 1) & 511];
    first = arch::physical_address(low) | present | arch::execution::user | writable;
    const auto address = user_begin + page_size;
    for (usize n : {1u, 8u, 16u, 63u, 64u, 4096u})
    {
        u8 source[page_size], result[page_size];
        std::memset(source, 31, n);
        const auto at = address - (n > 1 ? n / 2 : 1);
        second = arch::physical_address(high) | present | arch::execution::user | writable;
        assert(copy_pages<true>(space, at, source, n));
        assert(copy_pages<false>(space, at, result, n) && !std::memcmp(result, source, n));
        if (n > 1)
        {
            second &= ~writable;
            source[0] = 9;
            assert(!copy_pages<true>(space, at, source, n) && low[at - user_begin] == 31);
            assert(copy_pages<false>(space, at, result, n) && result[0] == 31);
            second &= ~arch::execution::user;
            result[0] = 42;
            assert(!copy_pages<false>(space, at, result, n) && result[0] == 42);
        }
    }
    assert(!copy_pages<true>(space, user_end, low, 1));
    assert(!copy_pages<false>(space, user_begin - 1, high, 8));
}

int main()
{
    check_copies();
    for (usize width : {1u, 8u, 16u, 17u})
    {
        for (usize offset : {0u, 1u, 3u})
        {
            u8 data[32], expected[32];
            for (usize i = 0; i < sizeof(data); ++i)
            {
                data[i] = expected[i] = static_cast<u8>(i);
            }
            std::memmove(expected + offset, expected + 1, width);
            arch::execution::move_user_bytes(data + offset, data + 1, width);
            assert(std::memcmp(data, expected, sizeof(data)) == 0);
        }
    }
    for (uptr vector = 0; vector < 32; ++vector)
    {
        check_fault(vector);
    }
    check_fault(512);
    for (auto vector : {2, 18})
    {
        check_ist(vector, 0x23);
        check_ist(vector, 8);
    }
    arch::execution::SavedTrap saved{};
    saved.vector = 255;
    arch::execution::ok_x86_execution_kernel_trap(&saved);
    assert(resumed);
    std::puts("x86 kernel vector classification: pass");
    return 0;
}
