#pragma once
// Actual Linux adapter/common native copy boundary with hosted mappings only.
#ifndef OK_MODEL_REALTIME_SAMPLE
#define OK_CLOCK_MODEL_SAMPLE
#endif
#include "native_runtime_units.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread> // calls ::syscall unqualified: has to come before the directive below
#include <tuple>
#include <utility>
using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
namespace lu = ok::abi::linux_user;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace mock
{
#ifndef OK_NATIVE_MODEL_MEMORY_BYTES
#define OK_NATIVE_MODEL_MEMORY_BYTES 8192
#endif
alignas(16) std::array<std::byte, OK_NATIVE_MODEL_MEMORY_BYTES> memory{};
uptr forbidden{};
uptr write_forbidden{};
usize copies{};
#ifdef OK_HOSTED_LOCK_MODEL
void (*before_input)(uptr){};
#endif
u64 copy_clock_step{};
usize outputs{};
usize partial_output{};
// What the start of the clock and of the execution backend answers.
Status clock_start{}, backend_start{Status::unsupported()};
// The copy-out, counted from 1, that meets a page aged after its range check.
usize withdraw_output{};
uptr last_input{};
usize last_input_size{};
#ifdef OK_FILE_IRQ_MODEL
const void* input_destination{};
const void* output_source{};
#endif
void (*input_hook)(uptr, usize){};
u64 now = 3000000042;
bool clock_fail{};
#ifdef OK_SHUTDOWN_RUNTIME_MODEL
usize shutdown_backend_owners{};
bool shutdown_backend_executing{};
Status shutdown_backend_failure{};
#endif
StatusCode clock_failure = StatusCode::io_error;
usize clock_reads{};
u64 after_sample_ns{};
#if defined(OK_NATIVE_POWER_MODEL) || defined(OK_TIMER_SIGNAL_MODEL) || defined(OK_ROUTE_WAIT_MODEL)
void (*clock_hook)(){};
#endif
bool realtime_fail = true;
StatusCode realtime_failure = StatusCode::not_initialized;
time::EpochTime epoch{1709210096, 123456789};
usize realtime_reads{};
bool setting_enabled{};
usize setting_calls{};
time::EpochTime last_setting{};
time::MonotonicPoint setting_point{};
Status setting_status{};
usize entries{};
hw::UserFrame last_frame{};
#ifdef OK_SYSCALL_ORIGIN_MODEL
hw::Trap entry_trap{hw::TrapKind::timer};
void (*owned_hook)(hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&){};
bool invalid_capture{};
bool spaces_enabled{};
void (*space_hook)(){};
u32 space_generation{100};
uptr fail_destroy_root{};
bool fail_update{};
#endif
} // namespace mock

namespace ok::arch
{
Status initialize_realtime()
{
    return Status::not_initialized("hosted RTC unavailable");
}

Result<time::MonotonicPoint> monotonic_sample()
{
    auto value = monotonic_nanoseconds();
    return value ? Result<time::MonotonicPoint>(time::MonotonicPoint{value.value(), 1})
                 : Result<time::MonotonicPoint>(value.status());
}

Status set_realtime(time::EpochTime epoch, time::MonotonicPoint point)
{
    ++mock::setting_calls;
    if (!mock::setting_enabled)
    {
        return Status::unsupported("this hosted regression does not exercise clock setting");
    }
    if (!mock::setting_status)
    {
        return mock::setting_status;
    }
    mock::last_setting = epoch;
    mock::setting_point = point;
    return Status::success();
}

// The kernel samples inside the realtime lock; a hosted model is serialized.
Status set_realtime_now(time::EpochTime epoch)
{
    return time::commit_realtime_setting(epoch, [] { return monotonic_sample(); }, set_realtime);
}

time::AnchorInfo realtime_info()
{
    return {};
}

Result<time::EpochTime> realtime()
{
    ++mock::realtime_reads;
    if (mock::realtime_fail)
    {
        return Status{mock::realtime_failure};
    }
    return mock::epoch;
}

Status initialize_clock()
{
    return mock::clock_start;
}

Result<u64> monotonic_nanoseconds()
{
    ++mock::clock_reads;
#if defined(OK_NATIVE_POWER_MODEL) || defined(OK_TIMER_SIGNAL_MODEL) || defined(OK_ROUTE_WAIT_MODEL)
    if (auto hook = std::exchange(mock::clock_hook, nullptr))
    {
        hook();
    }
#endif
    const auto sample = mock::now;
    mock::now += mock::after_sample_ns;
    mock::after_sample_ns = 0;
    return mock::clock_fail ? Result<u64>(Status{mock::clock_failure}) : Result<u64>(sample);
}

u64 clock_resolution_ns()
{
    return mock::clock_fail ? 0 : 1;
}
} // namespace ok::arch

namespace ok::arch::execution
{
Status release_idle_tables() noexcept
{
    return {};
}

OwnershipReport ownership_report() noexcept
{
#ifdef OK_SHUTDOWN_RUNTIME_MODEL
#ifdef OK_NATIVE_POWER_MODEL
    // The ownership scan may take the signal gate below net_service.
    CHECK(!net::service_gate.owned_by_current_cpu());
#endif
    return {
        .failure = mock::shutdown_backend_failure,
        .address_spaces = mock::shutdown_backend_owners,
        .executing = mock::shutdown_backend_executing
    };
#else
    return {}; // Hosted mapping mock only; ordinary fixtures do not qualify shutdown.
#endif
}

bool supported() noexcept
{
    return false;
}

Status initialize()
{
    return mock::backend_start;
}

Result<AddressSpace> create_space(MappingView)
{
#ifdef OK_SYSCALL_ORIGIN_MODEL
    if (mock::space_hook)
    {
        mock::space_hook();
    }
    if (mock::spaces_enabled)
    {
        const auto generation = ++mock::space_generation;
        return AddressSpace{0x1000 + generation * 0x1000, static_cast<u32>(generation % 16), generation};
    }
#endif
    return Status::unsupported();
}

Status update_space(const AddressSpace& space, MappingView, MappingView next)
{
#ifdef OK_SYSCALL_ORIGIN_MODEL
    if (mock::spaces_enabled)
    {
        return !mock::fail_update && space.root && next.valid() ? Status::success()
                                                                : Status::no_memory("hosted table update control");
    }
#endif
    static_cast<void>(space);
    static_cast<void>(next);
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
#ifdef OK_SYSCALL_ORIGIN_MODEL
    if (space.root && space.root == mock::fail_destroy_root)
    {
        mock::fail_destroy_root = 0;
        return Status::io_error("hosted table retirement control");
    }
#endif
#ifdef OK_SHUTDOWN_RUNTIME_MODEL
    if (space.root && mock::shutdown_backend_owners)
    {
        --mock::shutdown_backend_owners;
    }
#endif
    space = {};
    return Status::success();
}

Result<Trap> enter_owned(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& view)
{
    if (!view.valid())
    {
        return Status::invalid_argument("hosted entry requires a live lease");
    }
    auto result = enter(space, frame);
    if (result)
    {
        result.value().kernel_stack_pointer = view.lower(); // Synthetic hosted capture only.
    }
#ifdef OK_SYSCALL_ORIGIN_MODEL
    if (result && mock::invalid_capture)
    {
        result.value().kernel_stack_pointer = view.top() + 8;
    }
    if (mock::owned_hook)
    {
        mock::owned_hook(space, frame, view);
    }
#endif
    return result;
}

Result<Trap> enter(AddressSpace&, UserFrame& frame)
{
    ++mock::entries;
    mock::last_frame = frame;
#ifdef OK_SYSCALL_ORIGIN_MODEL
    return mock::entry_trap;
#endif
    return Trap{TrapKind::timer};
}

UserFrame initial_frame(uptr pc, uptr sp)
{
    UserFrame f{};
    f.pc = pc;
    f.sp = sp;
    return f;
}

Syscall syscall(const UserFrame& frame)
{
#if defined(OK_POLL_TEMP_MASK_MODEL) || defined(OK_CHILD_WAIT_SIGNAL_MODEL) || defined(OK_PIPE_WRITE_SIGNAL_MODEL)     \
    || defined(OK_NATIVE_POWER_MODEL) || defined(OK_FRAME_SYSCALL_MODEL)
    return {
        frame.registers[14],
        {frame.registers[9],
         frame.registers[10],
         frame.registers[11],
         frame.registers[5],
         frame.registers[7],
         frame.registers[6]}
    };
#else
    static_cast<void>(frame);
    return {};
#endif
}

void set_return_value(UserFrame& f, i64 v)
{
    f.registers[0] = static_cast<uptr>(v);
}

std::byte* user_bytes([[maybe_unused]] const AddressSpace& space, uptr address, usize size, bool write)
{
#ifdef OK_NATIVE_POWER_MODEL
    // Named memory tests exercise the record permissions and the actual backing.
    if (mock::spaces_enabled)
    {
        if (auto* owner = native::space_owner(space))
        {
            for (const auto& page : owner->resources().native_pages)
            {
                const auto offset = address - page.virtual_address;
                if (offset < page_size && size <= page_size - offset && (page.flags & (write ? page_write : page_read)))
                {
                    return reinterpret_cast<std::byte*>(page.physical_address) + offset;
                }
            }
        }
        return nullptr;
    }
#endif
    if (address >= user_begin && address - user_begin < mock::memory.size()
        && size <= mock::memory.size() - (address - user_begin)
        && (!write || !mock::write_forbidden || address > mock::write_forbidden
            || size <= mock::write_forbidden - address)
        && (!mock::forbidden || address >= mock::forbidden + 1 || size <= mock::forbidden - address))
    {
        return mock::memory.data() + (address - user_begin);
    }
    return nullptr;
}

bool user_range(const AddressSpace& space, uptr address, usize size, bool write)
{
    return !size || user_bytes(space, address, size, write);
}

Status copy_from_user(const AddressSpace& s, void* out, uptr address, usize size)
{
#ifdef OK_HOSTED_LOCK_MODEL
    if (mock::before_input)
    {
        mock::before_input(address);
    }
#endif
#ifdef OK_FILE_IRQ_MODEL
    mock::input_destination = out;
#endif
    ++mock::copies;
    mock::now += mock::copy_clock_step;
    mock::last_input = address;
    mock::last_input_size = size;
    if (mock::input_hook)
    {
        mock::input_hook(address, size);
    }
    auto* bytes = user_bytes(s, address, size, false);
    if (size && !bytes)
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(out, bytes, size);
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& s, uptr address, const void* in, usize size)
{
#ifdef OK_FILE_IRQ_MODEL
    mock::output_source = in;
#endif
    ++mock::outputs;
    if (mock::withdraw_output && !--mock::withdraw_output)
    {
        return Status::fault();
    }
    auto* bytes = user_bytes(s, address, size, true);
    if (size && !bytes)
    {
        return Status::fault();
    }
    if (mock::partial_output)
    {
        std::memcpy(bytes, in, mock::partial_output);
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(bytes, in, size);
    }
    return Status::success();
}

Result<u32*> user_word(const AddressSpace& s, uptr address, bool write)
{
    // A word access stands in for the copy it replaced: a read counts and
    // advances the clock like copy_from_user, a write counts as an output.
    if (write)
    {
        ++mock::outputs;
    }
    else
    {
        ++mock::copies;
        mock::now += mock::copy_clock_step;
        mock::last_input = address;
        mock::last_input_size = sizeof(u32);
    }
    if (address % sizeof(u32))
    {
        return Status::invalid_argument();
    }
    auto* bytes = user_bytes(s, address, sizeof(u32), write);
    if (!bytes)
    {
        return Status::fault();
    }
    return reinterpret_cast<u32*>(bytes);
}
} // namespace ok::arch::execution
