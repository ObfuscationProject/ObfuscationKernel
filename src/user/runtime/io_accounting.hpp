#pragma once

#include "ok/abi/linux_profile_data.hpp"
#include "ok/syscall/syscall.hpp"

namespace ok::user::native
{
enum class IoCall : u8
{
    none,
    read,
    write,
    copy
};

constexpr IoCall io_call(abi::linux_user::Operation op)
{
    using O = abi::linux_user::Operation;
    switch (op)
    {
        case O::read:
        case O::pread64:
        case O::readv:
        case O::preadv:
        case O::preadv2:
            return IoCall::read;
        case O::write:
        case O::pwrite64:
        case O::writev:
        case O::pwritev:
        case O::pwritev2:
            return IoCall::write;
        case O::sendfile:
        case O::sendfile64:
        case O::copy_file_range:
            return IoCall::copy;
        default:
            return IoCall::none;
    }
}

constexpr IoCall io_call(syscall::Number op)
{
    using N = syscall::Number;
    switch (op)
    {
        case N::read:
        case N::pread64:
        case N::readv:
            return IoCall::read;
        case N::write:
        case N::pwrite64:
        case N::writev:
            return IoCall::write;
        default:
            return IoCall::none;
    }
}

inline void complete_io(sched::ThreadControlBlock& thread, IoCall call, i64 result)
{
    if (call == IoCall::read || call == IoCall::copy)
    {
        thread.io.complete(false, result);
    }
    if (call == IoCall::write || call == IoCall::copy)
    {
        thread.io.complete(true, result);
    }
}
} // namespace ok::user::native
