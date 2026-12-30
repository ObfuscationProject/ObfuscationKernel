#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/abi/linux_udp_connected_data.hpp"
#include "ok/abi/linux_udp_name_data.hpp"
#include "ok/abi/linux_unix_rights_data.hpp"
#include "ok/sched/scheduler.hpp"

#include <array>
#include <optional>
#include <utility>

namespace ok::user::native
{
enum class LinuxUdpImmediateOperation : u8
{
    none,
    socket,
    bind,
    sendto,
    recvfrom,
    socketcall,
    getsockname,
    connect,
    getpeername,
    sendmsg,
    recvmsg,
    // On a UDP descriptor only; the numbers belong to every kind of file.
    read,
    write,
    readv,
    writev
};

[[nodiscard]] constexpr bool linux_udp_file_operation(LinuxUdpImmediateOperation operation)
{
    using Op = LinuxUdpImmediateOperation;
    return operation == Op::read || operation == Op::write || operation == Op::readv || operation == Op::writev;
}

// Calls that name a UDP socket by their descriptor, not by their number.
[[nodiscard]] constexpr bool linux_udp_descriptor_operation(LinuxUdpImmediateOperation operation)
{
    using Op = LinuxUdpImmediateOperation;
    return operation == Op::sendmsg || operation == Op::recvmsg || linux_udp_file_operation(operation);
}

// Numeric classification from the pinned Linux/musl inventory; no IO authority.
template <abi::linux_user::Profile Selected>
[[nodiscard]] constexpr LinuxUdpImmediateOperation linux_udp_immediate_operation(u32 number)
{
    static_assert(abi::linux_user::SupportedProfile<Selected>);
    if (number == abi::linux_user::udp_getsockname_numbers[static_cast<usize>(Selected)])
    {
        return LinuxUdpImmediateOperation::getsockname;
    }
    if (number == abi::linux_user::udp_connect_numbers[static_cast<usize>(Selected)])
    {
        return LinuxUdpImmediateOperation::connect;
    }
    if (number == abi::linux_user::udp_getpeername_numbers[static_cast<usize>(Selected)])
    {
        return LinuxUdpImmediateOperation::getpeername;
    }
    constexpr auto messages = abi::linux_user::unix_message_numbers[static_cast<usize>(Selected)];
    if (number == messages.sendmsg || number == messages.recvmsg)
    {
        return number == messages.sendmsg ? LinuxUdpImmediateOperation::sendmsg : LinuxUdpImmediateOperation::recvmsg;
    }
    using Codec = abi::linux_user::Codec<Selected>;
    using File = abi::linux_user::Operation;
    using Op = LinuxUdpImmediateOperation;
    constexpr std::array<std::pair<std::optional<u32>, Op>, 4> transfers{{
        {Codec::syscall_number(File::read), Op::read},
        {Codec::syscall_number(File::write), Op::write},
        {Codec::syscall_number(File::readv), Op::readv},
        {Codec::syscall_number(File::writev), Op::writev},
    }};
    for (const auto& [transfer, operation] : transfers)
    {
        if (transfer == number)
        {
            return operation;
        }
    }
    constexpr std::array<std::array<u32, 5>, 10> numbers{{
        {359, 361, 369, 371, 102},                                     // i386
        {41, 49, 44, 45, abi::linux_user::unavailable_number},         // x86_64
        {198, 200, 206, 207, abi::linux_user::unavailable_number},     // aarch64
        {281, 282, 290, 292, abi::linux_user::unavailable_number},     // arm32
        {198, 200, 206, 207, abi::linux_user::unavailable_number},     // rv64
        {198, 200, 206, 207, abi::linux_user::unavailable_number},     // rv32
        {198, 200, 206, 207, abi::linux_user::unavailable_number},     // loongarch64
        {4183, 4169, 4180, 4176, 4102},                                // mips
        {5040, 5048, 5043, 5044, abi::linux_user::unavailable_number}, // mips64
        {326, 327, 335, 337, 102},                                     // ppc
    }};
    const auto& row = numbers[static_cast<usize>(Selected)];
    for (usize i = 0; i < row.size(); ++i)
    {
        if (row[i] != abi::linux_user::unavailable_number && row[i] == number)
        {
            return static_cast<LinuxUdpImmediateOperation>(i + 1);
        }
    }
    return LinuxUdpImmediateOperation::none;
}

// A legacy socketcall selector is a saved register value, not user-memory input.
// TCP capture already claimed Internet getsockopt. Leave selector 15 for
// Unix along with socketpair and message calls.
template <abi::linux_user::Profile Selected>
[[nodiscard]] LinuxUdpImmediateOperation linux_udp_immediate_operation_for_frame(
    const arch::execution::UserFrame& frame
)
{
    const auto raw = abi::linux_user::NativeBridge<Selected>::decode_call(frame, 1);
    if (!raw)
    {
        return LinuxUdpImmediateOperation::none;
    }
    const auto operation = linux_udp_immediate_operation<Selected>(raw.value().number);
    if (operation == LinuxUdpImmediateOperation::socketcall
        && (raw.value().arguments[0] == 5 || raw.value().arguments[0] == 18 || raw.value().arguments[0] == 8
            || raw.value().arguments[0] == 15 || raw.value().arguments[0] == 16 || raw.value().arguments[0] == 17))
    {
        return LinuxUdpImmediateOperation::none;
    }
    // The number alone does not name the socket of these calls.
    if (linux_udp_descriptor_operation(operation))
    {
        return LinuxUdpImmediateOperation::none;
    }
    return operation;
}

// The same with the caller's descriptors at hand: sendmsg, recvmsg, read, write,
// readv and writev belong to UDP when their descriptor does. A legacy socketcall keeps its message
// selectors with Unix, since its descriptor is in user memory; musl calls
// sendmsg and recvmsg by their own numbers everywhere.
template <abi::linux_user::Profile Selected>
[[nodiscard]] LinuxUdpImmediateOperation linux_udp_immediate_operation_for_call(
    const arch::execution::UserFrame& frame,
    const sched::SchedulerState& scheduler,
    const sched::ProcessControlBlock& process
)
{
    const auto operation = linux_udp_immediate_operation_for_frame<Selected>(frame);
    const auto raw = abi::linux_user::NativeBridge<Selected>::decode_call(frame, 1);
    using Op = LinuxUdpImmediateOperation;
    if (raw
        && ((operation == Op::socket && raw.value().arguments[0] == 16)
            || ((operation == Op::sendto || operation == Op::recvfrom || operation == Op::bind
                 || operation == Op::connect || operation == Op::getsockname || operation == Op::getpeername)
                && scheduler.socket_provider(process.resources(), static_cast<i32>(raw.value().arguments[0]))
                       == sched::SchedulerState::SocketProvider::route)))
    {
        return Op::none;
    }
    if (operation != LinuxUdpImmediateOperation::none || !raw)
    {
        return operation;
    }
    const auto message = linux_udp_immediate_operation<Selected>(raw.value().number);
    if (!linux_udp_descriptor_operation(message))
    {
        return LinuxUdpImmediateOperation::none;
    }
    const u64 fd = raw.value().arguments[0];
    return fd <= static_cast<u64>(__INT32_MAX__)
                   && scheduler.socket_provider(process.resources(), static_cast<i32>(fd))
                          == sched::SchedulerState::SocketProvider::udp
               ? message
               : LinuxUdpImmediateOperation::none;
}
} // namespace ok::user::native
