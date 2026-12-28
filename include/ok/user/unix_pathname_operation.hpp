#pragma once
#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_unix_pathname.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/syscall/syscall.hpp"

namespace ok::user::native
{
inline bool unix_path_fd(const sched::SchedulerState& scheduler, const sched::ProcessControlBlock& process, u64 fd)
{
    if (fd > static_cast<u64>(__INT32_MAX__))
    {
        return false;
    }
    return scheduler.socket_provider(process.resources(), static_cast<i32>(fd))
           == sched::SchedulerState::SocketProvider::unix_socket;
}

inline abi::linux_user::UnixPathCall native_unix_path_call(
    const arch::execution::Syscall& call,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process
)
{
    using C = abi::linux_user::UnixPathCall;
    using N = syscall::Number;
    if (call.number == static_cast<uptr>(N::socket))
    {
        return call.arguments[0] == 1 ? C::socket : C::none;
    }
    // Only a socket call reads the descriptor table (no other call does,
    // so one dispatched without the kernel lock never touches it here).
    C selected = C::none;
    if (call.number == static_cast<uptr>(N::bind))
    {
        selected = C::bind;
    }
    else if (call.number == static_cast<uptr>(N::connect))
    {
        selected = C::connect;
    }
    else if (call.number == static_cast<uptr>(N::listen))
    {
        selected = C::listen;
    }
    else if (call.number == static_cast<uptr>(N::accept))
    {
        selected = C::accept;
    }
    else if (call.number == static_cast<uptr>(N::accept4))
    {
        selected = C::accept4;
    }
    else if (call.number == static_cast<uptr>(N::getsockopt))
    {
        selected = C::getsockopt;
    }
    if (selected == C::none || !unix_path_fd(scheduler, process, call.arguments[0]))
    {
        return C::none;
    }
    return selected;
}

template <abi::linux_user::Profile Selected>
requires abi::linux_user::SupportedProfile<Selected>
abi::linux_user::UnixPathCall linux_unix_path_call(
    const arch::execution::UserFrame& frame,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process
)
{
    namespace lu = abi::linux_user;
    using C = lu::UnixPathCall;
    using T = lu::TcpCall;
    const auto saved = lu::NativeBridge<Selected>::decode_call(frame, 3);
    if (!saved)
    {
        return C::none;
    }
    const auto& call = saved.value();
    const auto operation = lu::tcp_call<Selected>(call.number);
    if (operation == T::socket)
    {
        return call.arguments[0] == 1 ? C::socket : C::none;
    }
    C selected = C::none;
    switch (operation)
    {
        case T::bind:
            selected = C::bind;
            break;
        case T::connect:
            selected = C::connect;
            break;
        case T::listen:
            selected = C::listen;
            break;
        case T::accept:
            selected = C::accept;
            break;
        case T::accept4:
            selected = C::accept4;
            break;
        case T::getsockname:
            selected = C::getsockname;
            break;
        case T::getpeername:
            selected = C::getpeername;
            break;
        case T::shutdown:
            selected = C::shutdown;
            break;
        case T::setsockopt:
            selected = C::setsockopt;
            break;
        case T::getsockopt:
            selected = C::getsockopt;
            break;
        // A stream socket's sendto/recvfrom (musl's send/recv): before UDP capture.
        case T::sendto:
            selected = C::sendto;
            break;
        case T::recvfrom:
            selected = C::recvfrom;
            break;
        case T::sendmsg:
            selected = C::sendmsg;
            break;
        case T::recvmsg:
            selected = C::recvmsg;
            break;
        default:
            return C::none;
    }
    // Only a socket call reads the descriptor table.
    return unix_path_fd(scheduler, process, call.arguments[0]) ? selected : C::none;
}
} // namespace ok::user::native
