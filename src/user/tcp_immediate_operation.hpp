#pragma once
#include <ok/abi/linux_native.hpp>
#include <ok/abi/linux_tcp_accept_call.hpp>
#include <ok/abi/linux_tcp_data.hpp>
#include <ok/abi/linux_udp_call.hpp>
#include <ok/net/native_tcp_stream.hpp>
#include <ok/sched/scheduler.hpp>
#include <ok/syscall/syscall.hpp>
#include <ok/uapi/syscall.h>
#include <ok/user/unix_pathname_operation.hpp>
#include "tcp_socketcall.hpp"

namespace ok::user::native
{
[[nodiscard]] constexpr bool tcp_can_wait(abi::linux_user::TcpCall call)
{
    using Call = abi::linux_user::TcpCall;
    return call == Call::connect || call == Call::accept || call == Call::accept4 || call == Call::read
           || call == Call::write || call == Call::readv || call == Call::writev || call == Call::sendto
           || call == Call::recvfrom || call == Call::sendmsg || call == Call::recvmsg;
}

[[nodiscard]] inline bool canonical_tcp_fd(
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process,
    u64 fd
)
{
    if (fd > static_cast<u64>(__INT32_MAX__))
    {
        return false;
    }
    const auto* slot = process.fd_table().entry(static_cast<i32>(fd));
    const auto* description = slot && slot->used ? scheduler.open_description(slot->description) : nullptr;
    const auto* service = scheduler.native_tcp_service();
    return description && description->references && description->native_tcp_handle && service
           && service->valid(description->native_tcp_handle) && !description->native_udp_handle
           && !description->native_shared_file && !description->unix_endpoint && !description->node
           && description->pipe == sched::invalid_description
           && description->unix_write_pipe == sched::invalid_description && !description->console
           && !description->input_console;
}

[[nodiscard]] inline abi::linux_user::TcpCall native_tcp_call(
    const arch::execution::Syscall& call,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process
)
{
    if (native_unix_path_call(call, scheduler, process) != abi::linux_user::UnixPathCall::none)
    {
        return abi::linux_user::TcpCall::none;
    }
    using Call = abi::linux_user::TcpCall;
    using Number = syscall::Number;
    if (call.number == static_cast<uptr>(Number::socket))
    {
        return (call.arguments[1] & 0xf) == OK_SOCK_STREAM ? Call::socket : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::bind))
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? Call::bind : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::read))
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? Call::read : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::write))
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? Call::write : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::sendto))
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? Call::sendto : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::recvfrom))
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? Call::recvfrom : Call::none;
    }
    if (call.number == static_cast<uptr>(Number::connect))
    {
        return Call::connect;
    }
    if (call.number == static_cast<uptr>(Number::listen))
    {
        return Call::listen;
    }
    if (call.number == static_cast<uptr>(Number::accept))
    {
        return Call::accept;
    }
    if (call.number == static_cast<uptr>(Number::accept4))
    {
        return Call::accept4;
    }
    if (call.number == static_cast<uptr>(Number::shutdown))
    {
        return Call::shutdown;
    }
    if (call.number == static_cast<uptr>(Number::getsockname))
    {
        return Call::getsockname;
    }
    if (call.number == static_cast<uptr>(Number::getpeername))
    {
        return Call::getpeername;
    }
    if (call.number == static_cast<uptr>(Number::getsockopt))
    {
        return Call::getsockopt;
    }
    return Call::none;
}

template <abi::linux_user::Profile Selected>
requires abi::linux_user::SupportedProfile<Selected>
[[nodiscard]] abi::linux_user::TcpCall linux_tcp_direct_call(
    const arch::execution::UserFrame& frame,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process
)
{
    namespace lu = abi::linux_user;
    if (linux_unix_path_call<Selected>(frame, scheduler, process) != lu::UnixPathCall::none)
    {
        return lu::TcpCall::none;
    }
    const auto route = lu::TcpAcceptCall<Selected>::route(lu::NativeBridge<Selected>::snapshot(frame));
    auto decoded = lu::NativeBridge<Selected>::decode_call(frame, route.socketcall ? 2 : 3);
    if (!decoded)
    {
        return lu::TcpCall::none;
    }
    const auto& call = decoded.value();
    const auto operation = route.operation;
    using Call = lu::TcpCall;
    if (operation == Call::socket)
    {
        return (call.arguments[1] & lu::UdpConstants<Selected>::sock_type_mask)
                       == lu::UdpConstants<Selected>::sock_stream
                   ? Call::socket
                   : Call::none;
    }
    // Only selectors 5/18 reserve a TCP copied accept route. The register-only
    // classifier cannot read the fd array or infer a provider from its fd.
    if (route.socketcall)
    {
        return operation;
    }
    if (operation == Call::bind || operation == Call::connect || operation == Call::getsockname
        || operation == Call::getpeername || operation == Call::read || operation == Call::write
        || operation == Call::readv || operation == Call::writev || operation == Call::sendto
        || operation == Call::recvfrom || operation == Call::sendmsg || operation == Call::recvmsg)
    {
        return canonical_tcp_fd(scheduler, process, call.arguments[0]) ? operation : Call::none;
    }
    return operation;
}

// A legacy socketcall on a TCP stream (TcpSocketcall): the first two
// argument words, copied once through `read`, decide whether TCP owns it.
// A call TCP does not own stays with the UDP and UNIX paths, and so does an
// unreadable array: whoever decodes the selector answers EFAULT. TCP answers
// for the selectors only it decodes.
template <abi::linux_user::Profile Selected, class Read>
requires abi::linux_user::SupportedProfile<Selected> && requires(Read read, u64 address, std::span<std::byte> bytes) {
    { read(address, bytes) } -> std::same_as<bool>;
}
[[nodiscard]] abi::linux_user::TcpCall linux_tcp_socketcall_call(
    const arch::execution::UserFrame& frame,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process,
    Read&& read
)
{
    using Socketcall = TcpSocketcall<Selected>;
    const auto route = Socketcall::route(abi::linux_user::NativeBridge<Selected>::snapshot(frame));
    if (route.call == abi::linux_user::TcpCall::none)
    {
        return abi::linux_user::TcpCall::none;
    }
    std::array<std::byte, 8> head{};
    if (!Socketcall::interval(route) || !read(route.array, std::span<std::byte>{head}))
    {
        return Socketcall::tcp_only(route.selector) ? route.call : abi::linux_user::TcpCall::none;
    }
    const auto first = Socketcall::word(std::span<const std::byte>{head}.first(4));
    const auto second = Socketcall::word(std::span<const std::byte>{head}.subspan(4, 4));
    return Socketcall::owner(
        route,
        first,
        second,
        [&](u64 fd)
        {
            using D = typename Socketcall::Descriptor;
            if (canonical_tcp_fd(scheduler, process, fd))
            {
                return D::tcp;
            }
            if (fd > static_cast<u64>(__INT32_MAX__))
            {
                return D::other;
            }
            const auto* slot = process.fd_table().entry(static_cast<i32>(fd));
            const auto* description = slot && slot->used ? scheduler.open_description(slot->description) : nullptr;
            return description && description->references && description->native_udp_handle ? D::udp : D::other;
        }
    );
}
} // namespace ok::user::native
