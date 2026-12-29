// Keep the memory entry points undefined so any implicit call is visible.
#include "ok/arch/bytes.hpp"

using namespace ok;

void copy_bytes(void* out, const void* in, usize count)
{
    bulk::copy(out, in, count);
}

void move_bytes(void* out, const void* in, usize count)
{
    bulk::move(out, in, count);
}

void fill_bytes(void* out, u8 value, usize count)
{
    bulk::fill(out, value, count);
}

void read_bytes(void* out, const void* in, usize count)
{
    bulk::read_shared(out, in, count);
}

void write_bytes(void* out, const void* in, usize count)
{
    bulk::write_shared(out, in, count);
}

void zero_bytes(void* out, usize count)
{
    bulk::zero_shared(out, count);
}
