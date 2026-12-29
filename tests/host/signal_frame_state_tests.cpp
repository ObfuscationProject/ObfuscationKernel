// Processor states a program may be in when a signal arrives. The kernel's own
// frame must carry each of them to the handler and back.
#include "ok/arch/arm32/signal.hpp"
#include "ok/arch/i386/signal.hpp"
#include "ok/arch/loongarch64/signal.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

using namespace ok;
using namespace ok::user::native;

namespace
{
constexpr u64 begin = 0x40000000, end = 0x80000000;

void check(bool value, int line)
{
    if (!value)
    {
        std::fprintf(stderr, "FAIL signal frame state line %d\n", line);
        std::exit(1);
    }
}

#define CHECK(x) check(static_cast<bool>(x), __LINE__)

struct I386Result
{
    bool handler{}, returned{};
    I386RtSignalFrame::Restored restored{};
};

I386Result i386(u32 mxcsr, u32 mask, u32 flags, u32 forged = 0)
{
    using Frame = I386RtSignalFrame;
    Frame::Frame at{};
    at.pc = begin + 0x1000;
    at.sp = begin + 0x100000;
    at.flags = flags;
    at.registers[10] = at.registers[11] = at.registers[12] = Frame::user_ds;
    at.fp_state = I386SignalFp::initial();
    std::memcpy(at.fp_state.data() + 24, &mxcsr, 4);
    std::memcpy(at.fp_state.data() + 28, &mask, 4);
    Frame::Placement place;
    CHECK(Frame::place(at.sp, begin, end, place));
    Frame::Info info{};
    info.signal = 14;
    info.code = 128;
    Frame::Image image;
    Frame::Frame handler;
    I386Result result;
    result.handler = Frame::encode(at, {}, {}, info, {}, place, begin + 0x2000, begin, end, image)
                     && Frame::stage_handler(at, place, begin + 0x3000, info, begin, end, handler);
    if (!result.handler)
    {
        return result;
    }
    // The trap of the sigreturn call captured the handler's state.
    std::memcpy(handler.fp_state.data() + 28, &mask, 4);
    if (forged)
    {
        std::memcpy(image.bytes.data() + (place.fx_address - place.address) + 24, &forged, 4);
    }
    result.returned = Frame::decode(
        place.address + Frame::syscall_sp_delta,
        handler,
        begin,
        end,
        [&](u64 address, std::span<std::byte> out)
        {
            std::memcpy(out.data(), image.bytes.data() + (address - place.address), out.size());
            return true;
        },
        result.restored
    );
    return result;
}

void i386_states()
{
    const auto word = [](const I386Result& result, usize at)
    {
        u32 value{};
        std::memcpy(&value, result.restored.frame.fp_state.data() + at, 4);
        return value;
    };
    for (u32 mxcsr : {0x1f80u, 0x9f80u, 0x9fc0u}) // plain, FTZ, FTZ and DAZ as -ffast-math sets them
    {
        const auto result = i386(mxcsr, 0xffff, 0x202);
        CHECK(result.handler && result.returned && word(result, 24) == mxcsr && word(result, 28) == 0xffff);
    }
    // A processor without DAZ (mask 0 or 0xffbf) never loads it, whatever the frame says.
    for (u32 mask : {0u, 0xffbfu})
    {
        CHECK(i386(0x9f80, mask, 0x202).returned);
        CHECK(!i386(0x9fc0, mask, 0x202).handler);
        CHECK(!i386(0x1f80, mask, 0x202, 0x1fc0).returned);
    }
    CHECK(!i386(0x1f80, 0xffff, 0x202, 0x11f80).returned);
    // NT is the program's own. IOPL and IF are not restored from a frame.
    const auto nested = i386(0x1f80, 0xffff, 0x4202);
    CHECK(nested.handler && nested.returned && (nested.restored.frame.flags & 0x3202) == 0x202);
}

void loongarch64_states()
{
    using Frame = Loongarch64SignalFrame;
    for (u64 sp : {begin + 0x100000, begin + 0x100008, begin + 0x100004})
    {
        Frame::Frame at{}, handler;
        at.pc = begin + 0x1000;
        at.sp = at.registers[3] = sp;
        Frame::Info info{};
        info.signal = 14;
        info.code = 128;
        Frame::Placement place;
        Frame::Image image;
        CHECK(
            Frame::prepare(
                at,
                {},
                {},
                info,
                sp,
                begin + 0x3000,
                begin + 0x2000,
                true,
                begin,
                end,
                [&](u64, std::span<const std::byte> source)
                {
                    std::memcpy(image.bytes.data(), source.data(), source.size());
                    return true;
                },
                place,
                handler
            )
        );
        CHECK(!(handler.sp & 15));
        Frame::Restored restored;
        const auto read = [&](u64, std::span<std::byte> out)
        {
            std::memcpy(out.data(), image.bytes.data(), out.size());
            return true;
        };
        CHECK(Frame::decode(handler.sp, handler, begin, end, read, restored) && restored.frame.sp == sp);
        CHECK(!Frame::decode(handler.sp + 8, handler, begin, end, read, restored));
    }
}

void arm32_states()
{
    using Frame = Arm32RtSignalFrame;
    constexpr u32 user = 0x10, thumb = 0x20, big_endian = 0x200;
    CHECK(Frame::program(begin + 0x1000, user, begin, end) && Frame::program(begin + 0x1002, user | thumb, begin, end));
    // Every entry is little endian: the bit is dropped, not refused.
    u32 normalized{};
    CHECK(Frame::cpsr(user | big_endian, normalized) && normalized == user);
    CHECK(Frame::program(begin + 0x1000, user | big_endian, begin, end));
    for (u32 privileged : {0x11u, 0x12u, 0x13u, 0x16u, 0x17u, 0x1au, 0x1bu, 0x1fu, 0x90u, 0x01000010u})
    {
        CHECK(!Frame::cpsr(privileged, normalized));
    }
}
} // namespace

int main()
{
    i386_states();
    loongarch64_states();
    arm32_states();
    std::puts("PASS signal frame states: i386 MXCSR and NT, loongarch64 stack pointer, arm32 CPSR; hosted=1 guest=0");
}
