#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/posix/posix.hpp"
#include "ok/syscall/linux.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::native
{
namespace xattr
{
namespace lu = abi::linux_user;

// musl's twelve consecutive entries use the same path, link and descriptor order.
template <lu::Profile P>
inline constexpr u32 first = P == lu::Profile::x86_64                            ? 188
                             : P == lu::Profile::i386 || P == lu::Profile::arm32 ? 226
                             : P == lu::Profile::ppc                             ? 209
                             : P == lu::Profile::mips                            ? 4224
                             : P == lu::Profile::mips64                          ? 5180
                                                                                 : 5;

enum class Action
{
    set,
    get,
    list,
    remove
};
enum class Target
{
    path,
    link,
    descriptor
};

template <lu::Profile P>
i64 dispatch(auto& service, const arch::execution::AddressSpace& space, const arch::execution::UserFrame& frame)
{
    using Bridge = lu::NativeBridge<P>;
    const auto index = Bridge::syscall_number(frame) - first<P>;
    if (index >= 12)
    {
        return -38;
    }
    const auto action = static_cast<Action>(index / 3);
    const auto target = static_cast<Target>(index % 3);
    const auto count = action == Action::set ? 5 : action == Action::get ? 4 : action == Action::list ? 3 : 2;
    const auto call = Bridge::decode_call_copying_stack(
        frame,
        count,
        [&](uptr source, std::span<u8> bytes)
        { return uaccess::copy_from_user(space, bytes.data(), source, bytes.size()); }
    );
    if (!call)
    {
        return -14;
    }
    const auto& args = call.value().arguments;
    if (action == Action::set && (static_cast<u32>(args[4]) & ~3u))
    {
        return -22;
    }
    if (action != Action::list)
    {
        FixedString<256> name;
        const auto copied = uaccess::copy_string(space, static_cast<uptr>(args[1]), name);
        if (!copied || !name.size())
        {
            return copied.code() == StatusCode::fault ? -14 : -34;
        }
    }
    if (action == Action::set)
    {
        if (args[3] > 65536)
        {
            return -7;
        }
        if (args[3] && !uaccess::user_range(space, static_cast<uptr>(args[2]), static_cast<usize>(args[3])))
        {
            return -14;
        }
    }
    if (target == Target::descriptor)
    {
        auto pinned = service.pin(static_cast<i32>(args[0]));
        if (!pinned.get() || (pinned.get()->flags & posix::o_PATH))
        {
            return -9;
        }
    }
    else
    {
        PathString path;
        if (const auto copied = uaccess::copy_pathname(space, static_cast<uptr>(args[0]), path); !copied)
        {
            return -syscall::ErrnoMapper::errno_for(copied);
        }
        const auto status =
            service.statat(posix::at_FDCWD, path.view(), target == Target::link ? posix::at_SYMLINK_NOFOLLOW : 0);
        if (!status)
        {
            return -syscall::ErrnoMapper::errno_for(status.status());
        }
    }
    // No provider exposes an attribute store. Never acknowledge a metadata change.
    return -95;
}
} // namespace xattr
} // namespace ok::user::native
