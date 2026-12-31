#include "../../src/user/runtime/linux_rseq.hpp"
#include "../../src/user/runtime/linux_time.hpp"
#include "../../src/user/runtime/linux_xattr.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>

namespace
{
using namespace ok;
namespace hw = arch::execution;
namespace lu = abi::linux_user;
using namespace user::native;
using P = lu::Profile;

constexpr uptr base = hw::user_begin;
std::array<u8, 4096> page{};
bool read_only{};
const hw::AddressSpace space{};

struct Files
{
    struct Pin
    {
        u32 flags{};
        bool open{};

        Pin* get()
        {
            return open ? this : nullptr;
        }
    };

    Pin pin(i32 fd)
    {
        return {fd == 4 ? posix::o_PATH : 0, fd == 3 || fd == 4};
    }

    Result<int> statat(i32 fd, std::string_view path, u32 flags)
    {
        assert(fd == posix::at_FDCWD);
        if (path == "file" || (path == "dangling" && flags == posix::at_SYMLINK_NOFOLLOW))
        {
            return 1;
        }
        return Status::not_found();
    }
};

template <P Profile>
void check_numbers(u32 first, u32 registration, u32 seconds)
{
    assert(xattr::first<Profile> == first);
    assert(rseq::number<Profile> == registration);
    assert(legacy_time::matches<Profile>(seconds) == (seconds != 0));
    assert(!legacy_time::matches<Profile>(~u64{}));
    Files files;
    hw::UserFrame frame{};
    constexpr auto profile = lu::Codec<Profile>::profile;
    auto call = [&](u32 index, uptr target)
    {
        if constexpr (Profile == P::x86_64)
        {
            frame.registers[14] = first + index;
            frame.registers[9] = target;
            frame.registers[10] = base + 32;
        }
        else if constexpr (Profile == P::i386)
        {
            frame.registers[7] = first + index;
            frame.registers[4] = target;
            frame.registers[6] = base + 32;
        }
        else
        {
            frame.registers[profile.number_register] = first + index;
            frame.registers[profile.argument_registers[0]] = target;
            frame.registers[profile.argument_registers[1]] = base + 32;
        }
        return xattr::dispatch<Profile>(files, space, frame);
    };
    page.fill(0);
    std::memcpy(page.data(), "file", 5);
    std::memcpy(page.data() + 32, "user.name", 10);
    frame.sp = base + 512;
    for (u32 index = 0; index < 12; ++index)
    {
        assert(call(index, index % 3 == 2 ? 3 : base) == -95);
    }
    assert(call(5, 4) == -9 && call(8, 99) == -9);
    assert(call(3, 0) == -14 && call(3, base + 100) == -2);
    std::memcpy(page.data(), "dangling", 9);
    assert(call(3, base) == -2 && call(4, base) == -95);
    page[32] = 0;
    assert(call(5, 3) == -34);
    std::memset(page.data() + 32, 'a', 256);
    assert(call(5, 3) == -34);
    page[287] = 0;
    assert(call(5, 3) == -95);
    if constexpr (Profile == P::mips)
    {
        page[531] = 4;
        assert(call(2, 3) == -22);
        frame.sp = 0;
        assert(call(2, 3) == -14 && call(5, 3) == -95);
    }
}

void check_time()
{
    page.fill(0xff);
    assert(legacy_time::result<P::ppc>(space, base, {0x11223344, 0}) == 0x11223344);
    assert(page[0] == 0x11 && page[3] == 0x44 && page[4] == 0xff);
    assert(legacy_time::result<P::i386>(space, base, {2147483648LL, 0}) == -75);
    assert(legacy_time::result<P::x86_64>(space, base, {2147483648LL, 0}) == 2147483648LL);
    assert(page[3] == 0x80 && !page[7]);
    assert(legacy_time::result<P::x86_64>(space, 0, {42, 0}) == 42);
    assert(legacy_time::result<P::x86_64>(space, 1, {42, 0}) == -14);
}

constexpr u32 signature = 0x53053053;

void check_rseq()
{
    rseq::Registration state;
    auto update = [&](u32 flags, uptr pointer = base, u32 length = 32, u32 sig = signature)
    { return state.update(space, pointer, length, flags, sig, 3); };
    page.fill(0);
    assert(update(1) == -22 && update(2) == -22);
    assert(update(0, base + 1) == -22 && update(0, base, 31) == -22);
    assert(update(0, 0) == -14 && update(0, base, ~0u) == -14);
    read_only = true;
    assert(update(0) == -14 && !state.address);
    read_only = false;
    page[28] = 123;
    assert(update(0) == 0 && page[0] == 3 && page[4] == 3 && page[28] == 123);
    assert(update(0) == -16 && update(0, base + 32) == -22 && update(1, base, 32, 42) == -1);
    uptr pc = base + 100;
    const u64 descriptor = base + 256;
    rseq::CriticalSection cs{0, 0, base + 96, 8, base + 204};
    std::memcpy(page.data() + 256, &cs, sizeof(cs));
    std::memcpy(page.data() + 8, &descriptor, 8);
    assert(!state.resume(space, pc, 4) && pc == base + 100);
    std::memcpy(page.data() + 200, &signature, 4);
    assert(state.resume(space, pc, 4) && pc == cs.abort && !page[9] && page[0] == 4 && page[4] == 4);
    pc = base + 104;
    std::memcpy(page.data() + 8, &descriptor, 8);
    assert(state.resume(space, pc, 4) && pc == base + 104 && !page[9]);
    read_only = true;
    assert(update(1) == -14 && state.address);
    read_only = false;
    assert(update(1) == 0 && !state.address && !page[0] && page[4] == 255);
}
} // namespace

namespace ok::arch::execution
{
bool user_range(const AddressSpace&, uptr address, usize size, bool write)
{
    return !(write && read_only) && address >= base && size <= page.size() && address - base <= page.size() - size;
}

Status copy_from_user(const AddressSpace& owner, void* destination, uptr source, usize size)
{
    if (!user_range(owner, source, size))
    {
        return Status::fault();
    }
    std::memcpy(destination, page.data() + (source - base), size);
    return {};
}

Status copy_to_user(const AddressSpace& owner, uptr destination, const void* source, usize size)
{
    if (!user_range(owner, destination, size, true))
    {
        return Status::fault();
    }
    std::memcpy(page.data() + (destination - base), source, size);
    return {};
}
} // namespace ok::arch::execution

int main()
{
    check_numbers<P::x86_64>(188, 334, 201);
    check_numbers<P::i386>(226, 386, 13);
    check_numbers<P::arm32>(226, 398, 0);
    check_numbers<P::aarch64>(5, 293, 0);
    check_numbers<P::rv32>(5, 293, 0);
    check_numbers<P::rv64>(5, 293, 0);
    check_numbers<P::loongarch64>(5, 293, 0);
    check_numbers<P::mips>(4224, 4367, 4013);
    check_numbers<P::mips64>(5180, 5327, 0);
    check_numbers<P::ppc>(209, 387, 13);
    check_time();
    check_rseq();
    std::puts("OK_LINUX_RSEQ_XATTR scope=model profiles=10");
}
