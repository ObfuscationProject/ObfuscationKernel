#include "unavailable_realtime.hpp"
// Module files (docs/modules/module-files.md) through the actual Linux
// bootstrap and native runtime with a hosted user-copy backend, as
// linux_desktop_tests.cpp does; no CPU traps (scope=model). A test module
// object registers the DRM major's card0 and renderD128 nodes; both
// personalities open them, ioctl with user pointers (copies in and out, a bad
// pointer is EFAULT), read and write (a blocking read parks and the module's
// wake completes it), poll and epoll readiness, anonymous files installed by
// an ioctl and got back by fget, dup, SCM_RIGHTS, close and process exit
// releasing every file exactly once.
#include "../kernel/model/audio.hpp"
#include "native_runtime_units.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/module_loader.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/fs/sysfs.hpp"
#include "ok/uapi/audio.h"
#include "ok/uapi/event_queue.h"
#include "ok/uapi/window.h"
#include "ok/user/linux_bootstrap.hpp"
#include "ok/window/node.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>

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
alignas(16) std::array<std::byte, 4096> memory{};
u64 now = 3000000042;
bool fail_copy{};
audio::model::Fake output;
bool finish_drain{};
sched::AddressSpaceGate* fork_parent{};
} // namespace mock

// Distribution modules/boot preloads drivers while selecting the root.
extern "C" Status ok_boot_filesystem(fs::VirtualFileSystem& vfs)
{
    CHECK(vfs.stat("/dev/windows") && !vfs.stat("/dev/audio0") && !audio::lifecycle);
    CHECK(audio::attach_playback(mock::output, "fake"));
    CHECK(audio::lifecycle && !vfs.stat("/dev/audio0"));
    return {};
}

namespace ok::arch
{
Result<time::EpochReading> read_epoch_source()
{
    return Status::not_initialized();
}

Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    return mock::now;
}

u64 clock_resolution_ns()
{
    return 1;
}
} // namespace ok::arch

namespace ok::arch::execution
{
bool supported() noexcept
{
    return true;
}

OwnershipReport ownership_report() noexcept
{
    return {};
}

Status release_idle_tables() noexcept
{
    return {};
}

Status initialize()
{
    return {};
}

Result<AddressSpace> create_space(MappingView)
{
    if (mock::fork_parent)
    {
        return AddressSpace{1, 0, 1};
    }
    return Status::unsupported();
}

Status update_space(const AddressSpace&, MappingView, MappingView)
{
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
    if (mock::fork_parent)
    {
        CHECK(!mock::fork_parent->owned_by_current_cpu());
        mock::fork_parent = nullptr;
    }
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
        result.value().kernel_stack_pointer = view.lower();
    }
    return result;
}

Result<Trap> enter(AddressSpace&, UserFrame&)
{
    return Status::unsupported();
}

UserFrame initial_frame(uptr pc, uptr sp)
{
    UserFrame f{};
    f.pc = pc;
    f.sp = sp;
    return f;
}

Syscall syscall(const UserFrame&)
{
    return {};
}

void set_return_value(UserFrame& frame, i64 value)
{
    frame.registers[0] = static_cast<uptr>(value);
}

bool user_range(const AddressSpace&, uptr address, usize size, bool)
{
    return size == 0
           || (address >= user_begin && address - user_begin <= mock::memory.size()
               && size <= mock::memory.size() - (address - user_begin));
}

Status copy_from_user(const AddressSpace& space, void* out, uptr address, usize size)
{
    if (!user_range(space, address, size, false))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(out, mock::memory.data() + address - user_begin, size);
    }
    return Status::success();
}

Status copy_to_user(const AddressSpace& space, uptr address, const void* in, usize size)
{
    if (mock::finish_drain && size == sizeof(ok_audio_status))
    {
        mock::finish_drain = false;
        while (mock::output.depth)
        {
            CHECK(mock::output.consume());
        }
        CHECK(audio::poll_device());
    }
    if (mock::fail_copy || !user_range(space, address, size, true))
    {
        return Status::fault();
    }
    if (size)
    {
        std::memcpy(mock::memory.data() + address - user_begin, in, size);
    }
    return Status::success();
}

Result<u32*> user_word(const AddressSpace& s, uptr address, bool write)
{
    if (address % sizeof(u32))
    {
        return Status::invalid_argument();
    }
    if (!user_range(s, address, sizeof(u32), write))
    {
        return Status::fault();
    }
    return reinterpret_cast<u32*>(mock::memory.data() + (address - user_begin));
}
} // namespace ok::arch::execution

namespace
{
Kernel* kernel_ptr{};
sched::ProcessId pid{};
bool done = true;
using O = lu::Operation;
using Codec = lu::Codec<lu::Profile::x86_64>;

u64 number(O operation)
{
    return *Codec::syscall_number(operation);
}

// x86_64 frame slots: rax 14, rdi 9, rsi 10, rdx 11, r10 5, r8 7, r9 6.
hw::UserFrame frame_of(u64 call, u64 a0, u64 a1, u64 a2, u64 a3 = 0)
{
    hw::UserFrame frame{};
    frame.registers[14] = call;
    frame.registers[9] = a0;
    frame.registers[10] = a1;
    frame.registers[11] = a2;
    frame.registers[5] = a3;
    return frame;
}

i64 linux_call(O operation, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0)
{
    auto frame = frame_of(number(operation), a0, a1, a2, a3);
    auto shared = [](hw::Syscall call, bool& complete) { return native::dispatch(*kernel_ptr, pid, call, complete); };
    done = true;
    return user::linux_bootstrap::dispatch<lu::Profile::x86_64>(*kernel_ptr, pid, frame, done, shared);
}

i64 desktop(u32 call, u64 a0, u64 a1, u64 a2, u64 a3 = 0)
{
    hw::UserFrame frame = frame_of(call, a0, a1, a2, a3);
    auto shared = [](hw::Syscall c, bool& complete) { return native::dispatch(*kernel_ptr, pid, c, complete); };
    done = true;
    return user::linux_bootstrap::dispatch<lu::Profile::x86_64>(*kernel_ptr, pid, frame, done, shared);
}

i64 native_call(syscall::Number call, uptr a0 = 0, uptr a1 = 0, uptr a2 = 0)
{
    done = true;
    return native::dispatch(*kernel_ptr, pid, hw::Syscall{static_cast<uptr>(call), {a0, a1, a2, 0, 0, 0}}, done);
}

uptr ua(usize offset)
{
    return hw::user_begin + offset;
}

template <typename T>
void put(usize offset, const T& value)
{
    std::memcpy(mock::memory.data() + offset, &value, sizeof(value));
}

template <typename T>
T get(usize offset)
{
    T value{};
    std::memcpy(&value, mock::memory.data() + offset, sizeof(value));
    return value;
}

void put_string(usize offset, const char* text)
{
    std::memcpy(mock::memory.data() + offset, text, std::strlen(text) + 1);
}

constexpr u32 echo = 0xc0084d01, make_anon = 0x4d02, get_anon = 0x4d03, scalar = 0xc0044d04;
constexpr u32 anon_token = 0x5eed1234;

struct Anonymous final : ModuleFileOperations
{
    usize releases{};

    void release(ModuleFile&) override
    {
        ++releases;
    }

    i64 ioctl(ModuleFile& file, const ModuleCall&, u32 command, uptr) override
    {
        return command == 0x4d10 ? static_cast<i64>(*static_cast<const u32*>(file.private_data) & 0xff) : -25;
    }

    u32 poll(ModuleFile&, const ModuleCall*) override
    {
        return module_poll_in;
    }
} anonymous;

void check_mapping_fork(Kernel& kernel, sched::ProcessControlBlock& process)
{
    auto& parent = process.resources();
    CHECK(native::allocate(parent.native_pages, hw::user_begin, hw::page_read));
    Anonymous operations;
    auto file = fs::kernel_module_files.create_anonymous(0, operations, nullptr, OK_O_RDWR, "fork");
    CHECK(file);
    auto& mappings = native::module_mappings;
    const usize before = native::page_pool.object_count();
    const auto saved = process.credentials();
    process.set_credentials(user::default_user_credentials());
    const u32 uid = process.credentials().euid;
    constexpr usize count = user::module_mapping_owner_limit;
    for (usize i = 0; i < count; ++i)
    {
        CHECK(!i || mappings.backend().reference(file.value()));
        CHECK(
            native::native_mmap_module(
                parent,
                hw::user_begin + (i + 1) * hw::page_size,
                hw::page_size,
                false,
                file.value(),
                nullptr,
                i,
                hw::page_read,
                false,
                uid
            )
        );
    }
    // Publication exposes one child with all of its mappings in place.
    {
        mock::fork_parent = &parent.mm;
        bool complete = true;
        const auto result = native::fork_process(kernel, process.pid(), &process, process.leader().tid, complete);
        CHECK(complete && result > 0 && process.children().size() == 1);
        const auto child_pid = static_cast<sched::ProcessId>(result);
        auto* child = kernel.scheduler().find(child_pid);
        CHECK(child && child->parent_pid() == process.pid() && mappings.areas_of(&child->resources()) == count);
        CHECK(kernel.posix().activate(child_pid));
        native::finish(kernel, child_pid, 0);
        CHECK(!mock::fork_parent && native::runtime_status() && kernel.posix().activate(process.pid()));
        CHECK(kernel.posix().wait(process.pid(), child_pid) && process.children().empty());
    }
    static sched::ProcessResources peers[user::module_mapping_capacity / count - 1];
    const auto refused = [&]
    {
        CHECK(process.children().empty());
        const auto wakes =
            kernel.scheduler().wake_sequence(sched::ThreadWaitReason::child, native::child_wait_key(native::any_exit));
        mock::fork_parent = &parent.mm;
        bool complete = true;
        CHECK(native::fork_process(kernel, process.pid(), &process, process.leader().tid, complete) == -12);
        CHECK(complete && process.children().empty());
        CHECK(
            kernel.scheduler().wake_sequence(sched::ThreadWaitReason::child, native::child_wait_key(native::any_exit))
            == wakes
        );
        CHECK(!mock::fork_parent && native::runtime_status() && mappings.areas_of(&parent) == count);
    };
    for (auto& peer : peers)
    {
        const u32 owner = &peer == peers ? uid : 0;
        CHECK(mappings.drain([&](auto& pending, usize& at)
                             { return mappings.copy(&parent, &peer, pending, at, owner); }));
        if (&peer == peers)
        {
            // Only this user is full. The real fork path must charge its child.
            refused();
        }
    }
    CHECK(native::page_pool.object_count() == before + user::module_mapping_capacity / user::module_mapping_chunk);
    process.set_credentials(user::root_credentials());
    refused();
    process.set_credentials(saved);

    // The reserve follows the node's grant, even for MAP_FIXED.
    static sched::ProcessResources view;
    ModuleFile window{&operations, nullptr, nullptr, fs::window_major, fs::window_minor, 0, 0};
    const auto place = [&](ModuleFile* source, bool read_only, bool fixed, bool service_picture = false)
    {
        return native::native_mmap_module(
            view,
            hw::user_begin + hw::page_size,
            hw::page_size,
            fixed,
            source,
            nullptr,
            0,
            hw::page_read,
            read_only,
            uid,
            service_picture
        );
    };
    CHECK(!place(file.value(), true, false) && !place(&window, false, true));
    for (bool fixed : {false, true})
    {
        CHECK(!place(file.value(), false, fixed, true));
        CHECK(place(&window, false, fixed, true));
        CHECK(!mappings.detach(&view) && mappings.areas_of(&view) == 0);
        CHECK(place(&window, true, fixed));
        // The synthetic node has no file table reference to put.
        CHECK(!mappings.detach(&view) && mappings.areas_of(&view) == 0);
    }
    for (auto& peer : peers)
    {
        CHECK(mappings.detach(&peer));
    }
    CHECK(mappings.detach(&parent) && operations.releases == 1);
    CHECK(native::page_pool.object_count() == before);
    native::release(parent.native_space, parent.native_pages);
}

u32 token_storage = anon_token;

struct Device final : ModuleFileOperations
{
    usize opens{}, releases{}, refused{};
    u32 seen_pid{}, seen_flags{};
    ModuleFile* last{};
    std::array<ModuleFile*, 8> opened{};
    std::array<u8, 64> queue{};
    usize queued{};

    Status open(ModuleFile& file, const ModuleCall& call) override
    {
        if (file.minor == 7)
        {
            ++refused;
            return Status::denied("the test refuses minor 7");
        }
        if (opens < opened.size())
        {
            opened[opens] = &file;
        }
        ++opens;
        file.private_data = this;
        last = &file;
        seen_pid = call.pid;
        seen_flags = call.flags;
        return Status::success();
    }

    void release(ModuleFile& file) override
    {
        CHECK(file.private_data == this);
        ++releases;
    }

    i64 ioctl(ModuleFile&, const ModuleCall& call, u32 command, uptr argument) override
    {
        if (command == echo)
        {
            u32 pair[2]{};
            if (!native_module_copy_from_user(call, pair, argument, sizeof(pair)))
            {
                return -14;
            }
            pair[1] = pair[0] * 3 + 1;
            return native_module_copy_to_user(call, argument, pair, sizeof(pair)) ? 0 : -14;
        }
        if (command == scalar)
        {
            u32 value{};
            if (auto status = native_module_get_user(call, argument, &value, sizeof(value)); !status)
            {
                return status.code() == StatusCode::fault ? -14 : -22;
            }
            ++value;
            return native_module_put_user(call, argument, &value, sizeof(value)) ? 0 : -14;
        }
        if (command == make_anon)
        {
            auto file = fs::kernel_module_files.create_anonymous(0, anonymous, &token_storage, OK_O_RDWR, "[test]");
            if (!file)
            {
                return -24;
            }
            auto fd = native_module_file_install(call, file.value(), (argument & 1) ? OK_O_CLOEXEC : 0);
            CHECK(native_module_file_put(file.value())); // The module keeps no reference.
            return fd ? fd.value() : -24;
        }
        if (command == get_anon)
        {
            auto file = native_module_file_get(call, static_cast<i32>(argument), &anonymous);
            if (!file)
            {
                return file.status().code() == StatusCode::invalid_argument ? -22 : -9;
            }
            const auto value = *static_cast<const u32*>(file.value()->private_data);
            CHECK(native_module_file_put(file.value()));
            return value == anon_token ? 1 : 0;
        }
        return -25;
    }

    i64 read(ModuleFile&, const ModuleCall& call, uptr buffer, usize size, u64&) override
    {
        if (!queued)
        {
            return -11;
        }
        const usize count = size < queued ? size : queued;
        if (!native_module_copy_to_user(call, buffer, queue.data(), count))
        {
            return -14;
        }
        std::memmove(queue.data(), queue.data() + count, queued - count);
        queued -= count;
        return static_cast<i64>(count);
    }

    i64 write(ModuleFile& file, const ModuleCall& call, uptr buffer, usize size, u64&) override
    {
        const usize count = size < queue.size() - queued ? size : queue.size() - queued;
        if (!native_module_copy_from_user(call, queue.data() + queued, buffer, count))
        {
            return -14;
        }
        queued += count;
        native_module_file_wake(&file);
        return static_cast<i64>(count);
    }

    u32 poll(ModuleFile&, const ModuleCall*) override
    {
        return (queued ? module_poll_in : 0) | module_poll_out;
    }
} device;

// A failed exit flush belongs to seat housekeeping, even with no lease left.
// The producer runs on a second hosted CPU after the waiter has parked.
// No deadline or audit can rescue a missing notification.
void watch_level(Kernel& kernel, i32 fd, u32 interest, i64 expected, auto produce)
{
    using N = syscall::Number;
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(pid);
    auto& thread = process.leader();
    auto& posix = kernel.posix();
    const auto queue = posix.open("/dev/events", posix::o_RDWR);
    CHECK(queue);
    put(512, eq_setup{{sizeof(eq_setup), EQ_VERSION, 0}, 1, 0});
    CHECK(!native_call(N::ioctl, queue.value(), EQ_COMMAND + EQ_SETUP, ua(512)));
    const auto enter = [&] { return native_call(N::ioctl, queue.value(), EQ_COMMAND + EQ_ENTER, ua(512)); };
    const auto check = [&](u64 id, i32 target, i64 answer, auto wake)
    {
        eq_op op{};
        op.op = EQ_WATCH;
        op.fd = target;
        op.id = id;
        op.aux = interest;
        put(576, op);
        put(512, eq_batch{sizeof(eq_batch), EQ_VERSION, 0, 1, 1, ua(576), ua(640), ~u64{0}});
        if constexpr (!std::is_same_v<decltype(wake), std::nullptr_t>)
        {
            CHECK(enter() == -OK_EAGAIN && !done && thread.wait_registration.active());
            scheduler.put_prev(0);
            std::thread remote(
                [&]
                {
                    const smp::ScopedHostedCpu cpu{1};
                    wake();
                }
            );
            remote.join();
            CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
            CHECK(posix.activate(pid));
            scheduler.settle_wait_links(0);
        }
        CHECK(enter() == 1 && done);
        thread.module_read = {};
        const auto result = get<eq_result>(640);
        CHECK(result.id == id && result.result == answer);
    };
    const auto alias = posix.duplicate(fd);
    CHECK(alias);
    const auto description = process.fd_table().entry(fd)->description;
    check(
        1,
        alias.value(),
        -OK_EBADF,
        [&]
        {
            CHECK(scheduler.close_descriptor(process.resources(), alias.value()));
            CHECK(scheduler.install_descriptor(process.resources(), alias.value(), description));
        }
    );
    CHECK(posix.close(alias.value()));
    check(2, fd, expected, produce);
    check(3, fd, expected, nullptr);
    put(512, ok_pollfd{fd, static_cast<i16>(interest == EQ_OUT ? OK_POLLOUT : OK_POLLIN), 0});
    CHECK(native_call(N::poll, ua(512), 1, 0) == 1 && done);
    CHECK(
        static_cast<u16>(get<ok_pollfd>(512).revents)
        == ((expected & EQ_IN ? OK_POLLIN : 0) | (expected & EQ_OUT ? OK_POLLOUT : 0)
            | (expected & EQ_HUP ? OK_POLLHUP : 0) | (expected & EQ_ERR ? OK_POLLERR : 0))
    );
    CHECK(posix.close(queue.value()));
}

void child_watch(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    const auto parent = scheduler.create_user_process(
        "child-watch",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(parent && kernel.posix().activate(parent.value()));
    pid = parent.value();
    scheduler.find(pid)->leader().native_active = true;
    const auto child = scheduler.fork_process(pid);
    const auto events = native_call(syscall::Number::child_events);
    CHECK(child && events >= 0);
    watch_level(kernel, events, EQ_IN, EQ_IN, [&] { CHECK(scheduler.exit_process(child.value(), 7)); });
    CHECK(scheduler.wait_process(pid, child.value()));
    CHECK(kernel.posix().close(events));
    const auto pair = kernel.posix().unix_socketpair(0);
    CHECK(pair);
    auto& resources = scheduler.find(pid)->resources();
    watch_level(
        kernel,
        pair.value()[0],
        EQ_IN,
        EQ_IN | EQ_HUP | EQ_ERR,
        [&] { CHECK(scheduler.close_descriptor(resources, pair.value()[1])); }
    );
    CHECK(kernel.posix().close(pair.value()[0]));
    native::finish(kernel, pid, 0);
    std::puts("PASS hosted child event and native Unix peer close watches");
}

struct ExitScreen final : display::ScanoutDevice
{
    u32 pixel{};
    bool fail{};
    bool busy{};
    usize deactivations{};
    usize flushes{};

    display::ScanoutMode mode() const override
    {
        return {1, 1, 4};
    }

    u32* framebuffer() override
    {
        return &pixel;
    }

    Status activate() override
    {
        return {};
    }

    Status deactivate() override
    {
        ++deactivations;
        return busy ? Status::io_error("command pending") : Status::success();
    }

    Status flush(u32, u32, u32, u32) override
    {
        ++flushes;
        return fail ? Status::io_error("exit flush") : Status::success();
    }
};

struct TestKeyboard final : display::InputDevice
{
    bool pending{};

    u32 capabilities() const override
    {
        return 1U << OK_INPUT_TYPE_KEY;
    }

    usize poll(std::span<display::InputSample> events) override
    {
        if (!pending)
        {
            return 0;
        }
        pending = false;
        events[0] = {{OK_INPUT_TYPE_KEY, 30, OK_INPUT_KEY_PRESSED}, display::InputOrigin::poll};
        return 1;
    }
};

void display_exit(Kernel& kernel)
{
    auto created = kernel.scheduler().create_user_process(
        "display-exit",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(created);
    const auto owner = created.value();
    pid = owner;
    static ExitScreen screen;
    auto& seat = display::seat();
    static TestKeyboard keyboard;
    CHECK(seat.add_scanout(screen, "test") && seat.add_input(keyboard, "test"));
    CHECK(kernel.posix().activate(owner));
    auto& process = *kernel.scheduler().find(owner);
    const auto control = kernel.posix().open("/dev/seat0", posix::o_RDWR);
    CHECK(control);
    const auto lease = [&](uptr command)
    {
        put(0, ok_seat_lease{sizeof(ok_seat_lease), OK_SEAT_UAPI_VERSION, 0, 0, 0});
        i64 result{};
        bool complete = true;
        CHECK(
            native::display_ioctl(
                kernel,
                process,
                {static_cast<uptr>(control.value()), command, ua(0)},
                complete,
                result
            )
        );
        CHECK(complete && !result);
    };
    lease(OK_SEAT_IOC_ACQUIRE);
    CHECK(native::display_service_due());
    lease(OK_SEAT_IOC_RELEASE);
    CHECK(!native::display_service_due());
    lease(OK_SEAT_IOC_ACQUIRE);
    native::runtime_kernel = &kernel;
    native::started = true;
    process.leader().native_active = true;
    const auto input = kernel.posix().open("/dev/input/event0", posix::o_RDONLY);
    CHECK(input);
    watch_level(
        kernel,
        input.value(),
        EQ_IN,
        EQ_IN,
        [&]
        {
            keyboard.pending = true;
            CHECK(native::display_service(kernel));
        }
    );
    ok_input_event first{};
    CHECK(seat.read_input(owner, 0, mock::now, {&first, 1}) && kernel.posix().close(input.value()));
    // The step sampled its deadline clock before another CPU read input.
    const auto deadline_sample = mock::now;
    ok_input_event key{};
    ++mock::now;
    keyboard.pending = true;
    CHECK(seat.read_input(owner, 0, mock::now, {&key, 1}) && key.timestamp_ns == mock::now);
    ++mock::now;
    keyboard.pending = true;
    {
        native::StepLock lock;
        CHECK(native::housekeeping(kernel, lock, 0, deadline_sample));
    }
    CHECK(seat.read_input(owner, 0, mock::now, {&key, 1}) && key.timestamp_ns == mock::now);
    const auto fd = kernel.posix().open("/dev/display0", posix::o_RDWR);
    CHECK(fd);
    const auto id = kernel.scheduler().find(owner)->fd_table().entry(fd.value())->description;
    watch_level(
        kernel,
        fd.value(),
        EQ_IN,
        EQ_IN,
        [&]
        {
            CHECK(seat.revoke(mock::now) == owner && seat.take_revocation() == owner);
            CHECK(native::display_service(kernel));
        }
    );
    const auto alive = [](display::SeatPid) { return true; };
    CHECK(seat.acquire(owner + 1, alive));
    u16 ready{};
    CHECK(native::display_poll_events(kernel, owner, id, OK_POLLIN, ready) && ready == OK_POLLIN);
    // A sibling consumes the revocation, then faults on the user copy.
    const ok_pollfd poll{fd.value(), 0, 0};
    bool complete = true;
    CHECK(native::begin_poll(kernel, owner, {ua(0), {&poll, 1}}, complete) == 0 && !complete);
    CHECK(process.state() == sched::ProcessState::blocked);
    {
        const auto pin = kernel.scheduler().pin_descriptor(process.resources(), fd.value(), true);
        CHECK(pin && kernel.posix().duplicate_to(control.value(), fd.value()));
        const posix::PosixService::FileBinding binding(kernel.posix(), fd.value(), &pin);
        mock::fail_copy = true;
        complete = true;
        i64 result{};
        CHECK(
            native::display_read(
                kernel,
                process,
                {static_cast<uptr>(fd.value()), ua(0), sizeof(ok_display_event)},
                complete,
                result
            )
        );
        mock::fail_copy = false;
        CHECK(complete && result == -OK_EFAULT && process.state() != sched::ProcessState::blocked);
        native::cancel_poll(kernel, owner);
        CHECK(native::display_poll_events(kernel, owner, id, OK_POLLIN, ready) && ready == OK_POLLERR);
    }
    CHECK(seat.release(owner + 1) && seat.acquire(owner, alive));
    auto buffer = seat.reserve_buffer(owner, 0, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0);
    CHECK(buffer);
    auto storage = native::allocate_storage(buffer.value()->length, 0, 0);
    CHECK(storage && seat.commit_buffer(*buffer.value(), storage.value()));
    CHECK(seat.present(owner, 0, buffer.value()->handle, 0, mock::now, native::storage_page));
    screen.fail = screen.busy = true;
    native::release_process(kernel, owner);
    CHECK(native::runtime_failure && !seat.holder() && !seat.buffer_count());
    CHECK(kernel.scheduler().exit_process(owner, 0));
    smp::return_work[0].begin(); // Start the idle turn after processing the exit.
    CHECK(kernel.scheduler().enter_idle(0) == sched::SchedulerState::IdleCheck::halt && native::idle());
    CHECK(native::display_service_due() && native::display_service(kernel) && native::display_service_due());
    CHECK(!screen.deactivations && seat.active(0));
    screen.fail = false;
    CHECK(
        native::display_service(kernel) && native::display_service_due() && screen.deactivations == 1 && seat.active(0)
    );
    const auto flushed = screen.flushes;
    CHECK(native::display_service(kernel) && native::display_service_due() && native::runtime_failure);
    screen.busy = false;
    CHECK(native::display_service(kernel) && !native::display_service_due() && !seat.retirement_pending());
    CHECK(!seat.active(0) && screen.deactivations == 3 && screen.flushes == flushed);
    CHECK(native::idle());
    kernel.scheduler().leave_idle(0);
    native::started = false;
    native::runtime_kernel = nullptr;
    std::puts("PASS hosted display exit with deferred blank and deactivation");
}

void boot_services(Kernel& kernel)
{
    constexpr usize pages = 512;
    alignas(65536) static std::byte ram[pages * 4096];
    static memory::FrameMetadataStorage<pages> metadata;
    static memory::FrameAllocator frames;
    static memory::SlabAllocator slab;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(ram), sizeof(ram), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes) && slab.initialize(frames, 128, 0));
    CHECK(native_module_loader().module_memory().bind(frames, &slab, 0));
    CHECK(window::start_service());

    // Empty archive. Reach init lookup without executing a user image.
    static constexpr unsigned char archive[16]{'O', 'K', 'A', 'R', 1};
    auto status = native::start(kernel, {reinterpret_cast<const std::byte*>(archive), sizeof(archive), "/init"});
    CHECK(status.code() == StatusCode::not_found && !native::secondary_admission.load());
    CHECK(audio::lifecycle && kernel.vfs().stat("/dev/audio0"));
    std::puts("PASS hosted audio boot: window, filesystem driver preload, playback and init lookup");
}

// Exercise real window files in a nonzero task slot, including last close at exit.
void window_waits(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    auto& posix = kernel.posix();
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    auto manager = scheduler.create_user_process("manager", context);
    CHECK(manager);
    std::array<sched::ProcessId, sched::max_processes> peers{};
    usize count = 0;
    auto client = scheduler.create_user_process("client", context);
    CHECK(client);
    while (scheduler.process_count() < sched::max_processes)
    {
        auto next = scheduler.create_user_process("peer", context);
        CHECK(next);
        if (scheduler.find(next.value())->process_slot() == sched::max_processes - 1)
        {
            std::swap(client, next);
        }
        peers[count++] = next.value();
    }
    CHECK(scheduler.find(client.value())->process_slot() == sched::max_processes - 1);
    CHECK(posix.activate(manager.value()));
    pid = manager.value();
    scheduler.find(pid)->set_credentials(user::root_credentials());
    auto control = posix.open("/dev/windows", posix::o_RDWR);
    CHECK(control);
    put(0, ok_window_connect{sizeof(ok_window_connect), OK_WINDOW_UAPI_VERSION, OK_WINDOW_ROLE_MANAGER, 0, {}});
    CHECK(native_call(syscall::Number::ioctl, control.value(), OK_WINDOW_IOC_CONNECT, ua(0)) == 0);
    auto& process = *scheduler.find(client.value());
    process.set_credentials(user::default_user_credentials());
    auto& thread = process.leader();
    CHECK(process.process_slot() != 0);
    thread.native_active = true;
    for (int kind : {0, 1, 2})
    {
        const bool epoll = kind == 1;
        put(0, ok_window_desktop{sizeof(ok_window_desktop), process.credentials().euid, 0, 0});
        CHECK(native_call(syscall::Number::ioctl, control.value(), OK_WINDOW_IOC_CREATE_DESKTOP, ua(0)) == 0);
        const auto number = get<ok_window_desktop>(0).desktop;
        put(0,
            ok_window_designate{
                sizeof(ok_window_designate),
                number,
                static_cast<u32>(client.value()),
                OK_WINDOW_DESIGNATE_NEXT_OPEN
            });
        CHECK(!native_call(syscall::Number::ioctl, control.value(), OK_WINDOW_IOC_DESIGNATE_SHELL, ua(0)));
        pid = client.value();
        std::array<u16, sched::max_open_descriptions> occupied{};
        usize held = 0;
        // Exhaust ordinary slots without exhausting the designated client's UID quota.
        for (u32 i = 0; i < 2; ++i)
        {
            const auto uid = user::default_user_uid + 1 + i;
            scheduler.find(peers[i])->set_credentials({uid, uid, uid, uid});
            CHECK(posix.activate(peers[i]));
            while (auto slot = scheduler.allocate_description({}))
            {
                CHECK(scheduler.retain_description(slot.value()));
                occupied[held++] = slot.value();
            }
        }
        CHECK(posix.activate(pid));
        auto panel = posix.open("/dev/windows", posix::o_RDWR);
        CHECK(panel);
        put(0, ok_window_connect{sizeof(ok_window_connect), OK_WINDOW_UAPI_VERSION, OK_WINDOW_ROLE_SHELL, number, {}});
        CHECK(!native_call(syscall::Number::ioctl, panel.value(), OK_WINDOW_IOC_CONNECT, ua(0)));
        CHECK(!posix.open("/dev/windows", posix::o_RDWR));
        put(128, ok_pollfd{panel.value(), OK_POLLIN, 0});
        CHECK(!native_call(syscall::Number::poll, ua(128), 1, 0));
        CHECK(posix.close(panel.value()));
        while (held)
        {
            CHECK(scheduler.release_description(occupied[--held]));
        }
        auto window = posix.open("/dev/windows", posix::o_RDWR);
        CHECK(window);
        const auto fd = window.value();
        // The same open description is a manager only for its live opener.
        constexpr i32 inherited = 61;
        const auto id = scheduler.find(manager.value())->fd_table().entry(control.value())->description;
        CHECK(scheduler.install_descriptor(process.resources(), inherited, id));
        put(128, ok_pollfd{inherited, OK_POLLIN, 0});
        CHECK(native_call(syscall::Number::poll, ua(128), 1, 0) == 1 && get<ok_pollfd>(128).revents == OK_POLLERR);
        CHECK(native_call(syscall::Number::read, inherited, ua(128), sizeof(ok_window_event)) == -OK_EPERM);
        CHECK(native_call(syscall::Number::ioctl, inherited, OK_WINDOW_IOC_END_DESKTOP, number) == -OK_EPERM);
        CHECK(posix.close(inherited));
        put(0,
            ok_window_connect{sizeof(ok_window_connect), OK_WINDOW_UAPI_VERSION, OK_WINDOW_ROLE_PROGRAM, number, {}});
        CHECK(native_call(syscall::Number::ioctl, fd, OK_WINDOW_IOC_CONNECT, ua(0)) == 0);
        if (kind == 2)
        {
            watch_level(
                kernel,
                fd,
                EQ_IN,
                EQ_IN | EQ_HUP,
                [&]
                {
                    pid = manager.value();
                    CHECK(posix.activate(pid));
                    CHECK(!native_call(syscall::Number::ioctl, control.value(), OK_WINDOW_IOC_END_DESKTOP, number));
                    scheduler.put_prev(1);
                    pid = client.value();
                }
            );
            CHECK(posix.close(fd));
            pid = manager.value();
            CHECK(posix.activate(pid));
            continue;
        }
        std::mt19937 orders(number);
        for (unsigned trial = 0; trial < 12; ++trial)
        {
            const bool replace = trial < 2 ? trial : orders() % 2;
            const auto original = posix.duplicate(fd);
            CHECK(original);
            if (!replace)
            {
                CHECK(posix.close(original.value()));
            }
            put(256, std::array<native::PipeVector, 2>{{{}, {ua(128), sizeof(ok_window_event)}}});
            const auto result = epoll ? linux_call(O::read, fd, ua(128), sizeof(ok_window_event))
                                      : native_call(syscall::Number::readv, fd, ua(256), 2);
            CHECK(result == -OK_EAGAIN && !done && thread.wait_registration.active());
            if (replace)
            {
                const auto next = posix.open("/dev/windows", posix::o_RDWR);
                CHECK(next && posix.duplicate_to(next.value(), fd) && posix.close(next.value()));
            }
            else
            {
                CHECK(posix.close(fd));
                const auto next = posix.open("/dev/windows", posix::o_RDWR);
                CHECK(next && next.value() == fd);
            }
            CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
            scheduler.settle_wait_links(0);
            CHECK(scheduler.resume_current(0));
            native::SyscallRoute retry;
            CHECK(!native::resume_module_read(kernel, process, thread, retry));
            thread.module_read = {};
            if (replace)
            {
                CHECK(posix.duplicate_to(original.value(), fd) && posix.close(original.value()));
            }
            else
            {
                CHECK(native_call(syscall::Number::ioctl, fd, OK_WINDOW_IOC_CONNECT, ua(0)) == 0);
            }
        }
        if (epoll)
        {
            process.resources().personality = sched::UserPersonality::linux;
            using D = lu::DesktopCodec<lu::Profile::x86_64>;
            const auto epfd = desktop(D::epoll_create1, 0, 0, 0);
            put<u32>(0, D::epollin);
            put<u64>(4, 42);
            CHECK(epfd >= 0 && desktop(D::epoll_ctl, epfd, D::epoll_ctl_add, fd, ua(0)) == 0);
            const auto child = scheduler.create_child_events(pid);
            CHECK(child && desktop(D::epoll_ctl, epfd, D::epoll_ctl_add, child.value(), ua(0)) == 0);
            put(128, ok_pollfd{static_cast<i32>(epfd), OK_POLLIN, 0});
            const auto allocations = native::poll_objects.accounting().allocations;
            smp::set_cpu_mode(0, smp::mode_kernel_free);
            CHECK(native_call(syscall::Number::poll, ua(128), 1, 0) == 0);
            smp::clear_cpu_mode(0, smp::mode_kernel_free);
            CHECK(smp::take_locked_retry() && native::poll_objects.accounting().allocations == allocations);
            CHECK(desktop(D::epoll_wait, epfd, ua(128), 1, 0) == 0);
            const auto window_file = scheduler.open_description(process.fd_table().entry(fd)->description)->module_file;
            auto file = fs::kernel_module_files.acquire(window_file);
            CHECK(file);
            native_module_file_wake(file.value());
            CHECK(fs::kernel_module_files.put(file.value()));
            {
                sched::EpollSnapshot pending;
                sched::EpollCursor delivery{.delivery = true};
                const auto set = process.fd_table().entry(epfd)->description;
                CHECK(scheduler.epoll_registrations(set, pending, &delivery).value() == 2);
                CHECK(pending[1].fd == fd && !pending.ticket(1).scan);
            }
            CHECK(desktop(D::epoll_wait, epfd, ua(128), 1, -1) == 0 && !done);
            sched::EpollSnapshot entries;
            sched::EpollCursor cursor{.delivery = true};
            const auto instance = process.fd_table().entry(epfd)->description;
            CHECK(scheduler.epoll_registrations(instance, entries, &cursor).value() == 1 && !cursor.more);
            CHECK(entries.ticket(0).scan && entries[0].fd == child.value());
        }
        else
        {
            const auto child = native_call(syscall::Number::child_events);
            CHECK(child >= 0);
            put(128, ok_pollfd{static_cast<i32>(child), OK_POLLIN, 0});
            put(136, ok_pollfd{fd, OK_POLLIN, 0});
            CHECK(native_call(syscall::Number::poll, ua(128), 2, ~uptr{0}) == 0 && !done);
        }
        const auto object = native::poll_object(pid, thread.tid);
        const auto wait = native::poll_objects.resolve(object);
        CHECK(wait && !wait.value()->unwatched && wait.value()->ticket.index == process.thread_index(thread));
        const auto watched = process.fd_table().entry(fd)->description;
        CHECK(posix.close(fd));
        if (epoll)
        {
            // Only the child watch survives. Reuse the fd before the manager's hangup.
            CHECK(!scheduler.open_description(watched));
            const auto instance = wait.value()->epoll_description;
            std::array<sched::EpollEntry, 2> entries{};
            CHECK(scheduler.epoll_registrations(instance, entries).value() == 1);
            CHECK(native::desktop_eventfd(kernel, pid, 1, false, true, false) == fd);
            CHECK(scheduler.epoll_control(instance, 1, process.fd_table().entry(fd)->description, fd, OK_POLLIN, 43));
        }
        scheduler.put_prev(0);
        pid = manager.value();
        CHECK(posix.activate(pid));
        CHECK(native_call(syscall::Number::ioctl, control.value(), OK_WINDOW_IOC_END_DESKTOP, number) == 0);
        CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
        pid = client.value();
        CHECK(posix.activate(pid));
        scheduler.settle_wait_links(0);
        bool complete = true;
        const auto resumed = native::resume_owned_wait(kernel, process, thread, complete);
        CHECK(resumed && *resumed == 1 && complete && !native::poll_objects.resolve(object));
        if (epoll)
        {
            CHECK(get<u32>(128) == OK_POLLIN && get<u64>(132) == 43);
            CHECK(posix.close(fd));
        }
        else
        {
            CHECK(!get<ok_pollfd>(128).revents && get<ok_pollfd>(136).revents == (OK_POLLIN | OK_POLLHUP));
        }
        pid = manager.value();
        CHECK(posix.activate(pid));
    }
    native::finish(kernel, pid, 0);
    CHECK(posix.activate(client.value()));
    native::finish(kernel, client.value(), 0);
    while (count)
    {
        const auto peer = peers[--count];
        CHECK(scheduler.exit_process(peer, 0) && scheduler.reap_process(peer));
    }
    CHECK(native::runtime_status() && fs::kernel_module_files.statistics().files == 0);
    std::puts("PASS hosted windows: task slots, poll with child events, epoll, close during wait and exit");
}

void audio_waits(Kernel& kernel)
{
    using N = syscall::Number;
    auto& output = mock::output;
    auto& scheduler = kernel.scheduler();
    auto& posix = kernel.posix();
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    auto manager = scheduler.create_user_process("manager", context);
    auto mixer = scheduler.create_user_process("mixer", context);
    CHECK(manager && mixer);
    auto activate = [&](sched::ProcessId caller)
    {
        pid = caller;
        CHECK(posix.activate(pid));
    };
    activate(manager.value());
    scheduler.find(pid)->set_credentials(user::root_credentials());
    auto windows = posix.open("/dev/windows", posix::o_RDWR);
    CHECK(windows);
    put(0, ok_window_connect{sizeof(ok_window_connect), OK_WINDOW_UAPI_VERSION, OK_WINDOW_ROLE_MANAGER, 0, {}});
    CHECK(native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_CONNECT, ua(0)) == 0);
    const auto create = [&](u32 flags)
    {
        put(0, ok_window_desktop{sizeof(ok_window_desktop), 42, flags, 0});
        CHECK(native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_CREATE_DESKTOP, ua(0)) == 0);
        return get<ok_window_desktop>(0).desktop;
    };
    const auto greeter = create(OK_WINDOW_DESKTOP_GREETER);
    const auto desktop_id = create(0);
    CHECK(native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_SHOW_DESKTOP, desktop_id) == 0);
    auto authority = posix.open("/dev/audio0", posix::o_RDONLY);
    CHECK(authority);
    auto& process = *scheduler.find(mixer.value());
    auto& thread = process.leader();
    thread.native_active = true;
    process.set_credentials({42, 42, 42, 42});
    activate(mixer.value());
    CHECK(!posix.open("/dev/audio0", posix::o_WRONLY));
    activate(manager.value());
    put_string(0, "/dev/audio0");
    CHECK(!native_call(N::chown, ua(0), 42, 42));
    const auto play = [&](bool start = true)
    {
        ok_audio_info info{};
        info.size = sizeof(info);
        info.version = 1;
        put(0, info);
        CHECK(!native_call(N::ioctl, authority.value(), OK_AUDIO_IOC_GET_INFO, ua(0)));
        const auto session = get<ok_audio_info>(0).session + 1;
        put(0, ok_audio_session{sizeof(ok_audio_session), 1, session, 1, 0});
        CHECK(!native_call(N::ioctl, authority.value(), OK_AUDIO_IOC_SESSION, ua(0)));
        activate(mixer.value());
        const auto mixer_fd = posix.open("/dev/audio0", posix::o_WRONLY | posix::o_NONBLOCK);
        CHECK(mixer_fd);
        const auto fd = mixer_fd.value();
        put(0, ok_audio_lease{sizeof(ok_audio_lease), 1, session, 0, {}});
        CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_ACQUIRE, ua(0)));
        auto lease = get<ok_audio_lease>(0);
        put(64, ok_audio_config{sizeof(ok_audio_config), 1, session, lease.generation, 1, 48000, 2, 960, 6, 0});
        CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_CONFIGURE, ua(64)));
        CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_PREPARE, ua(0)));
        const auto depth = start ? audio::target : audio::periods;
        for (u32 i = 0; i < depth; ++i)
        {
            CHECK(native_call(N::write, fd, ua(256), 3840) == 3840);
        }
        if (start)
        {
            CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_START, ua(0)));
        }
        ok_audio_status snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = 1;
        snapshot.session = session;
        snapshot.generation = lease.generation;
        put(64, snapshot);
        CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_GET_STATUS, ua(64)));
        CHECK(get<ok_audio_status>(64).queued_periods == depth);
        return fd;
    };

    const auto watched = play();
    watch_level(
        kernel,
        watched,
        EQ_OUT,
        EQ_OUT,
        [&]
        {
            CHECK(output.consume() && output.consume());
            CHECK(audio::poll_device());
        }
    );
    CHECK(posix.close(watched));
    activate(manager.value());

    // A full prefill cannot drain. The parked poll holds the description alive.
    auto fd = play(false);
    auto alias = posix.duplicate(fd);
    CHECK(alias);
    put(128, ok_pollfd{fd, OK_POLLOUT, 0});
    CHECK(!native_call(N::poll, ua(128), 1, ~uptr{0}) && !done);
    scheduler.put_prev(0);
    activate(manager.value());
    CHECK(scheduler.close_descriptor(process.resources(), fd) && output.depth == audio::periods);
    // A closed slot wakes blocked readers. The poll finds nothing and parks again.
    activate(mixer.value());
    scheduler.settle_wait_links(0);
    bool complete = true;
    auto resumed = native::resume_owned_wait(kernel, process, thread, complete);
    CHECK(resumed && !*resumed && !complete);
    CHECK(thread.wait_registration.completion() != sched::WaitCompletion::ready);
    scheduler.put_prev(0);
    activate(manager.value());
    CHECK(scheduler.close_descriptor(process.resources(), alias.value()));
    CHECK(!output.depth && !audio::playback().owner().file);
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    activate(mixer.value());
    scheduler.settle_wait_links(0);
    complete = true;
    resumed = native::resume_owned_wait(kernel, process, thread, complete);
    CHECK(resumed && *resumed == 1 && complete && get<ok_pollfd>(128).revents == OK_POLLHUP);

    for (bool replace : {false, true})
    {
        activate(manager.value());
        fd = play();
        auto pin = scheduler.pin_descriptor(process.resources(), fd, true);
        CHECK(pin);
        if (replace)
        {
            CHECK(posix.duplicate_to(0, fd));
            CHECK(posix.close(fd));
        }
        else
        {
            CHECK(posix.close_range(fd, fd));
        }
        CHECK(!output.depth && !audio::playback().owner().file);
    }
    activate(manager.value());
    fd = play();
    put(128, ok_pollfd{fd, OK_POLLOUT, 0});
    CHECK(native_call(N::poll, ua(128), 1, ~uptr{0}) == 0 && !done);
    scheduler.put_prev(0);
    activate(manager.value());
    CHECK(output.consume());
    audio::poll_device();
    CHECK(thread.wait_registration.completion() != sched::WaitCompletion::ready);
    CHECK(output.consume());
    audio::poll_device();
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    activate(mixer.value());
    scheduler.settle_wait_links(0);
    complete = true;
    resumed = native::resume_owned_wait(kernel, process, thread, complete);
    CHECK(resumed && *resumed == 1 && complete && get<ok_pollfd>(128).revents == OK_POLLOUT);
    process.resources().personality = sched::UserPersonality::linux;
    using D = lu::DesktopCodec<lu::Profile::x86_64>;
    const auto epfd = desktop(D::epoll_create1, 0, 0, 0);
    const auto lease = get<ok_audio_lease>(0);
    put<u32>(0, D::epollin | D::epollet);
    put<u64>(4, 42);
    CHECK(epfd >= 0 && desktop(D::epoll_ctl, epfd, D::epoll_ctl_add, fd, ua(0)) == 0);
    put(0, lease);
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_DRAIN, ua(0)));
    CHECK(desktop(D::epoll_wait, epfd, ua(128), 1, 0) == 1 && get<u32>(128) == D::epollin);
    mock::finish_drain = true;
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_GET_STATUS, ua(64)));
    CHECK(!mock::finish_drain && get<ok_audio_status>(64).state == OK_AUDIO_DRAINING);
    CHECK(desktop(D::epoll_wait, epfd, ua(128), 1, 0) == 1 && get<u32>(128) == D::epollin);
    CHECK(audio::poll_device() && desktop(D::epoll_wait, epfd, ua(128), 1, 0) == 0);
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_GET_STATUS, ua(64)));
    CHECK(get<ok_audio_status>(64).state == OK_AUDIO_CONFIGURED);
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_PREPARE, ua(0)));
    for (u32 i = 0; i < audio::target; ++i)
    {
        CHECK(native_call(N::write, fd, ua(256), 3840) == 3840);
    }
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_START, ua(0)));
    CHECK(!native_call(N::ioctl, fd, OK_AUDIO_IOC_GET_STATUS, ua(64)));
    CHECK(desktop(D::epoll_wait, epfd, ua(128), 1, -1) == 0 && !done);
    scheduler.put_prev(0);
    activate(manager.value());
    CHECK(!native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_LOCK, desktop_id));
    CHECK(!output.depth && output.last_discard && !audio::playback().admitted());
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    activate(mixer.value());
    scheduler.settle_wait_links(0);
    complete = true;
    resumed = native::resume_owned_wait(kernel, process, thread, complete);
    CHECK(resumed && *resumed == 1 && complete && get<u32>(128) == OK_POLLHUP);
    CHECK(posix.close(epfd) && posix.close(fd));
    activate(manager.value());
    CHECK(!native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_UNLOCK, desktop_id));
    CHECK(!native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_SHOW_DESKTOP, desktop_id));
    CHECK(!audio::playback().admitted());
    fd = play();
    activate(manager.value());
    CHECK(!native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_SHOW_DESKTOP, greeter));
    CHECK(!output.depth && !audio::playback().admitted());
    activate(mixer.value());
    CHECK(posix.close(fd));
    activate(manager.value());
    CHECK(!native_call(N::ioctl, windows.value(), OK_WINDOW_IOC_SHOW_DESKTOP, desktop_id));
    CHECK(display::seat().acquire(pid, [](display::SeatPid) { return true; }));
    fd = play();
    activate(manager.value());
    CHECK(display::seat().revoke(mock::now) == pid && !audio::playback().admitted() && !output.depth);
    CHECK(display::seat().take_revocation() == pid);
    activate(mixer.value());
    CHECK(posix.close(fd));
    activate(manager.value());
    fd = play();

    // Exec retains the descriptor and reuses the native_space storage.
    auto invalid = context;
    invalid.architecture = arch::Architecture::arm32;
    CHECK(!posix.exec(pid, invalid, {}) && output.running);
    CHECK(posix.exec(pid, context, {}) && process.fd_table().contains(fd));
    {
        auto& resources = process.resources();
        const sched::AddressSpaceGate::Hold hold(resources.mm);
        sched::publish_native_space(resources, {0x1000, 1, 2});
    }
    CHECK(!output.running && !audio::playback().owner().file);
    scheduler.put_prev(0);
    activate(mixer.value());
    CHECK(native_call(N::write, fd, ua(256), 3840) == -OK_ENXIO);
    CHECK(native_call(N::ioctl, fd, OK_AUDIO_IOC_ACQUIRE, ua(0)) == -OK_ENXIO);
    put(128, ok_pollfd{fd, OK_POLLOUT, 0});
    CHECK(native_call(N::poll, ua(128), 1, 0) == 1 && get<ok_pollfd>(128).revents == OK_POLLHUP);
    CHECK(posix.close(fd));
    activate(manager.value());
    fd = play();

    auto pair = posix.unix_socketpair(0);
    CHECK(pair);
    const std::array<i32, 1> rights{fd};
    const std::array<std::byte, 1> payload{std::byte{1}};
    CHECK(posix.send_unix_rights(pair.value()[0], payload, rights).value() == 1);
    const auto child = scheduler.fork_process(pid);
    CHECK(child);
    activate(child.value());
    CHECK(native_call(N::write, fd, ua(256), 3840) == -OK_EACCES);
    CHECK(posix.close(fd) && output.running);
    std::array<std::byte, 1> data{};
    auto received = posix.prepare_unix_receive(pair.value()[1], data, 1);
    CHECK(received);
    auto passed = received.value().descriptors()[0];
    CHECK(received.value().commit().value() == 1);
    CHECK(native_call(N::write, passed, ua(256), 3840) == -OK_EACCES);
    activate(mixer.value());
    CHECK(output.running);
    native::finish(kernel, pid, 0);
    CHECK(native::runtime_status() && !output.running && !output.depth && !audio::playback().owner().file);
    activate(child.value());
    put(128, ok_pollfd{passed, OK_POLLOUT, 0});
    CHECK(native_call(N::poll, ua(128), 1, 0) == 1 && get<ok_pollfd>(128).revents == OK_POLLHUP);
    native::finish(kernel, pid, 0);
    activate(manager.value());
    CHECK(audio::lifecycle.shutdown && audio::lifecycle.shutdown() && output.resets == 1);
    native::finish(kernel, pid, 0);
    CHECK(native::runtime_status() && !fs::kernel_module_files.statistics().files);
    std::puts("PASS hosted audio dispatch, poll refill, epoll lock, switch, rescue, fork, SCM_RIGHTS and exit");
}

constexpr i64 at_fdcwd = -100;
constexpr u64 o_rdwr = 2, o_nonblock = 0x800, o_cloexec = 0x80000;
} // namespace

int main()
{
    static Kernel kernel;
    kernel_ptr = &kernel;
    CHECK(kernel.boot({}));
    static fs::DeviceFileSystem devfs;
    CHECK(kernel.vfs().mount("/dev", devfs.root()));
    boot_services(kernel);
    auto created = kernel.scheduler().create_user_process(
        "module-files",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(created);
    pid = created.value();
    CHECK(kernel.posix().activate(pid));
    auto* process = kernel.scheduler().find(pid);
    process->leader().native_active = true;
    process->resources().personality = sched::UserPersonality::linux;
    check_mapping_fork(kernel, *process);
    auto& table = fs::kernel_module_files;

    // Row 12: regions and nodes.
    CHECK(table.register_region(0, 240, 0, 4, "display", device, nullptr).status().code() == StatusCode::denied);
    CHECK(table.register_region(0, 13, 0, 4, "input", device, nullptr).status().code() == StatusCode::denied);
    CHECK(table.register_region(0, 226, 0, 0, "drm", device, nullptr).status().code() == StatusCode::invalid_argument);
    auto region = table.register_region(0, 226, 0, 256, "drm", device, &kernel);
    CHECK(region);
    CHECK(table.register_region(0, 226, 128, 1, "drm2", device, nullptr).status().code() == StatusCode::already_exists);
    CHECK(native_module_chrdev_major(region.value()) == 226);
    CHECK(table.add_node(0, region.value(), 0, "dri/card0", 0666));
    CHECK(table.add_node(0, region.value(), 128, "dri/renderD128", 0666));
    CHECK(table.add_node(0, region.value(), 7, "dri/card7", 0666));
    CHECK(table.add_node(0, region.value(), 128, "dri/other", 0666).code() == StatusCode::already_exists);
    CHECK(table.add_node(0, region.value(), 1, "dri/card0", 0666).code() == StatusCode::already_exists);
    CHECK(table.add_node(0, region.value(), 1, "dri/../x", 0666).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(0, region.value(), 1, "a/b/c", 0666).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(0, region.value(), 300, "big", 0666).code() == StatusCode::invalid_argument);
    CHECK(table.add_node(1, region.value(), 1, "foreign", 0666).code() == StatusCode::invalid_argument);
    auto render = kernel.vfs().stat("/dev/dri/renderD128");
    CHECK(
        render && render.value().type == fs::NodeType::device
        && render.value().attributes.special == (fs::FilesystemDevice{226, 128}) && (render.value().mode & 0777) == 0666
    );
    auto listing = kernel.vfs().list("/dev/dri");
    CHECK(listing && listing.value().count == 3);
    auto root = kernel.vfs().list("/dev");
    CHECK(root && root.value().count == fs::DeviceFileSystem::root_entry_count + 3); // windows, audio0 and dri.
    std::puts("PASS hosted module character devices: majors, ranges, nodes and paths under /dev/dri");

    // Open in the Linux personality.
    put_string(0, "/dev/dri/renderD128");
    const auto fd = linux_call(O::openat, static_cast<u64>(at_fdcwd), ua(0), o_rdwr | o_cloexec);
    CHECK(fd >= 3 && device.opens == 1 && device.seen_pid == pid && (device.seen_flags & module_call_linux));
    CHECK(process->fd_table().entry(static_cast<i32>(fd))->close_on_exec);
    const auto id = process->fd_table().entry(static_cast<i32>(fd))->description;
    CHECK(kernel.scheduler().open_description(id)->module_file && kernel.scheduler().open_description(id)->node);
    CHECK(device.last->major == 226 && device.last->minor == 128 && device.last->driver_data == &kernel);
    put_string(64, "/dev/dri/card7");
    CHECK(linux_call(O::openat, static_cast<u64>(at_fdcwd), ua(64), o_rdwr) == -13 && device.refused == 1);
    CHECK(table.statistics().files == 1); // The refused open left nothing behind.

    // Row 13: copies in and out of the caller; a bad pointer is EFAULT.
    put<u32>(128, 41);
    CHECK(linux_call(O::ioctl, fd, echo, ua(128)) == 0 && get<u32>(132) == 124);
    CHECK(linux_call(O::ioctl, fd, echo, hw::user_end) == -14);
    CHECK(linux_call(O::ioctl, fd, echo, ua(4092)) == -14); // Crosses the end of the mock window.
    put<u32>(136, 9);
    CHECK(linux_call(O::ioctl, fd, scalar, ua(136)) == 0 && get<u32>(136) == 10);
    CHECK(linux_call(O::ioctl, fd, scalar, ua(137)) == -22);
    CHECK(linux_call(O::ioctl, fd, 0x1234, 0) == -25);
    std::puts("PASS hosted module user copies: copy_from_user, copy_to_user, get_user, put_user, EFAULT, alignment");

    // read and write; a blocking read parks until the module wakes the file.
    const auto other = linux_call(O::openat, static_cast<u64>(at_fdcwd), ua(0), o_rdwr | o_nonblock);
    CHECK(other >= 3 && device.opens == 2);
    CHECK(linux_call(O::read, other, ua(256), 16) == -11 && done);
    CHECK(linux_call(O::read, fd, ua(256), 16) == -11 && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    // Another producer (an interrupt, a task) fills the queue and wakes the file.
    std::memcpy(device.queue.data(), "hello", 5);
    device.queued = 5;
    native_module_file_wake(device.opened[0]);
    CHECK(process->state() != sched::ProcessState::blocked);
    process->leader().state = sched::ProcessState::running; // The scheduler would run it again.
    CHECK(linux_call(O::read, fd, ua(256), 16) == 5 && done && std::memcmp(mock::memory.data() + 256, "hello", 5) == 0);
    const native::PipeVector vectors[]{{0, 0}, {ua(256), 1}};
    put(320, vectors);
    CHECK(linux_call(O::readv, other, ua(320), 2) == -OK_EAGAIN && done);
    CHECK(linux_call(O::readv, fd, ua(320), 2) == -OK_EAGAIN && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    device.queue[0] = 'v';
    device.queued = 1;
    native_module_file_wake(device.opened[0]);
    CHECK(process->state() != sched::ProcessState::blocked);
    process->leader().state = sched::ProcessState::running;
    CHECK(linux_call(O::readv, fd, ua(320), 2) == 1 && done && get<char>(256) == 'v');
    // A write through the other descriptor wakes the file it names.
    put_string(512, "hey");
    {
        const auto r = linux_call(O::write, other, ua(512), 3);
        if (r != 3)
        {
            std::fprintf(
                stderr,
                "write %lld queued=%zu state=%d\n",
                static_cast<long long>(r),
                device.queued,
                static_cast<int>(process->state())
            );
        }
        CHECK(r == 3);
    }
    CHECK(device.queued == 3);
    CHECK(linux_call(O::read, other, ua(256), 16) == 3 && done);
    std::puts("PASS hosted module read and write: non-blocking EAGAIN, blocking park, module wake, re-dispatched read");

    // poll and epoll readiness from the module's poll.
    put<i32>(1024, static_cast<i32>(fd));
    put<i16>(1028, 1);
    put<i16>(1030, 0);
    CHECK(linux_call(O::poll, ua(1024), 1, 0) == 0);
    using D = lu::DesktopCodec<lu::Profile::x86_64>;
    const auto epfd = desktop(D::epoll_create1, 0, 0, 0);
    CHECK(epfd >= 3);
    put<u32>(1100, D::epollin);
    put<u64>(1104, 0xabcdef);
    CHECK(desktop(D::epoll_ctl, epfd, D::epoll_ctl_add, fd, ua(1100)) == 0);
    CHECK(desktop(D::epoll_wait, epfd, ua(1200), 4, 0) == 0);
    CHECK(linux_call(O::write, other, ua(512), 3) == 3);
    CHECK(linux_call(O::poll, ua(1024), 1, 0) == 1 && get<i16>(1030) == 1);
    CHECK(
        desktop(D::epoll_wait, epfd, ua(1200), 4, 0) == 1 && get<u32>(1200) == D::epollin && get<u64>(1204) == 0xabcdef
    );
    CHECK(linux_call(O::read, fd, ua(256), 16) == 3);
    CHECK(desktop(D::epoll_wait, epfd, ua(1200), 4, 0) == 0);
    std::puts("PASS hosted module poll and epoll: the module's mask, the file's wake channel");

    // Row 14: an anonymous file installed by an ioctl and got back by fget.
    const auto anon = linux_call(O::ioctl, fd, make_anon, 1);
    CHECK(anon >= 3 && process->fd_table().entry(static_cast<i32>(anon))->close_on_exec);
    CHECK(linux_call(O::ioctl, anon, 0x4d10, 0) == (anon_token & 0xff));
    {
        auto& leader = process->leader();
        const auto saved = leader.native_frame;
        leader.native_frame = frame_of(number(O::read), anon, ua(256), 1);
        native::SyscallRoute held{.family = smp::KernelFamily::file_io};
        native::refine_held_route(kernel, *process, leader, held, false);
        CHECK(held.pinned && held.pinned->get()->module_file);
        leader.native_frame = saved;
    }
    CHECK(linux_call(O::ioctl, fd, get_anon, static_cast<u64>(anon)) == 1);
    CHECK(linux_call(O::ioctl, fd, get_anon, static_cast<u64>(fd)) == -22);  // Another kind of module file.
    CHECK(linux_call(O::ioctl, fd, get_anon, static_cast<u64>(epfd)) == -9); // Not a module file.
    CHECK(linux_call(O::ioctl, fd, get_anon, 30) == -9);                     // Closed.
    put<i32>(1024, static_cast<i32>(anon));
    CHECK(linux_call(O::poll, ua(1024), 1, 0) == 1);
    // dup shares the description: release comes with the last close.
    const auto duplicate = linux_call(O::dup, anon);
    CHECK(duplicate >= 3 && kernel.posix().close(static_cast<i32>(anon)) && anonymous.releases == 0);
    CHECK(linux_call(O::ioctl, fd, get_anon, static_cast<u64>(duplicate)) == 1);
    CHECK(kernel.posix().close(static_cast<i32>(duplicate)) && anonymous.releases == 1);
    // SCM_RIGHTS: the description travels; the receiver's close releases it.
    const auto carried = linux_call(O::ioctl, fd, make_anon, 0);
    CHECK(carried >= 3);
    auto pair = kernel.posix().unix_socketpair(0);
    CHECK(pair);
    const std::array<i32, 1> rights{static_cast<i32>(carried)};
    const std::array<std::byte, 1> payload{std::byte{'x'}};
    CHECK(kernel.posix().send_unix_rights(pair.value()[0], payload, rights).value() == 1);
    CHECK(kernel.posix().close(static_cast<i32>(carried)) && anonymous.releases == 1); // In flight.
    std::array<std::byte, 1> received{};
    auto receive = kernel.posix().prepare_unix_receive(pair.value()[1], received, 1);
    CHECK(receive);
    const auto arrived = receive.value().descriptors()[0];
    CHECK(receive.value().commit().value() == 1);
    CHECK(arrived >= 3 && linux_call(O::ioctl, arrived, 0x4d10, 0) == (anon_token & 0xff));
    CHECK(kernel.posix().close(arrived) && anonymous.releases == 2);
    std::puts(
        "PASS hosted module anonymous files: install, close-on-exec, fget with kind check, dup, poll, SCM_RIGHTS"
    );

    // The route (module-files.md, "Locking"): ioctl, read and write on a
    // module file run free, with the description pinned, even beside a
    // sibling thread; the same ioctl on an epoll descriptor of a threaded
    // caller goes to the kernel lock.
    {
        auto& leader = process->leader();
        const auto saved = leader.native_frame;
        leader.native_frame = frame_of(number(O::ioctl), static_cast<u64>(fd), echo, ua(128));
        const auto alone = native::route_linux<lu::Profile::x86_64>(kernel, *process, leader);
        CHECK(alone.free && !alone.bail_out && alone.family == smp::KernelFamily::fd && alone.pinned);
        CHECK(kernel.scheduler()
                  .create_thread(pid, kernel.arch().make_user_context({hw::user_begin, hw::user_end - 8192})));
        CHECK(process->live_count() == 2);
        const auto threaded = native::route_linux<lu::Profile::x86_64>(kernel, *process, leader);
        CHECK(threaded.free && !threaded.bail_out && threaded.pinned && threaded.pinned->referenced());
        leader.native_frame = frame_of(number(O::read), static_cast<u64>(fd), ua(256), 16);
        native::SyscallRoute held{.family = smp::KernelFamily::file_io};
        native::refine_held_route(kernel, *process, leader, held, false);
        CHECK(held.pinned && held.pinned->get() == threaded.pinned->get());
        const auto reading = native::route_linux<lu::Profile::x86_64>(kernel, *process, leader);
        CHECK(reading.free && reading.pinned && reading.pinned->referenced());
        // A sibling closes the descriptor after routing. The module still gets the write.
        const auto copy = kernel.posix().duplicate(static_cast<i32>(fd));
        CHECK(copy);
        put<posix::IoVector>(1536, {ua(512), 3});
        leader.native_frame = frame_of(number(O::writev), copy.value(), ua(1536), 1);
        auto writing = native::route_linux<lu::Profile::x86_64>(kernel, *process, leader);
        CHECK(writing.free && !writing.bail_out && writing.pinned && writing.pinned->referenced());
        CHECK(kernel.posix().close(copy.value()));
        {
            const posix::PosixService::FileBinding binding(kernel.posix(), writing.fd, &*writing.pinned);
            CHECK(native::free_call(kernel, *process, leader, writing, done) == 3 && done);
        }
        CHECK(linux_call(O::read, fd, ua(256), 3) == 3);
        leader.native_frame = frame_of(number(O::ioctl), static_cast<u64>(epfd), 0x5401, 0);
        const auto other_kind = native::route_linux<lu::Profile::x86_64>(kernel, *process, leader);
        CHECK(!other_kind.free && other_kind.bail_out);
        // Reuse the routed slot before either dispatcher sees the call.
        const auto saved_fd = kernel.posix().duplicate(fd);
        CHECK(saved_fd && kernel.posix().duplicate_to(epfd, fd));
        {
            const posix::PosixService::FileBinding binding(kernel.posix(), fd, &*threaded.pinned);
            put<u32>(128, 7);
            CHECK(linux_call(O::ioctl, fd, echo, ua(128)) == 0 && get<u32>(132) == 22);
            CHECK(native_call(syscall::Number::write, fd, ua(512), 1) == 1);
            CHECK(linux_call(O::read, fd, ua(256), 1) == 1);
            CHECK(native_call(syscall::Number::write, fd, ua(512), 1) == 1);
            CHECK(linux_call(O::read, (u64{1} << 32) | fd, ua(256), 1) == 1);
        }
        CHECK(kernel.posix().duplicate_to(saved_fd.value(), fd) && kernel.posix().close(saved_fd.value()));
        leader.native_frame = saved;
    }
    std::puts("PASS hosted module file route: free ioctl, read and write beside a sibling thread, pinned description");

    // The native personality reaches the same files.
    process->resources().personality = sched::UserPersonality::native;
    put<u32>(128, 5);
    CHECK(native_call(syscall::Number::ioctl, static_cast<uptr>(fd), echo, ua(128)) == 0 && get<u32>(132) == 16);
    CHECK(native_call(syscall::Number::write, static_cast<uptr>(other), ua(512), 2) == 2);
    CHECK(native_call(syscall::Number::read, static_cast<uptr>(fd), ua(256), 8) == 2);
    const auto native_anon = native_call(syscall::Number::ioctl, static_cast<uptr>(fd), make_anon, 0);
    CHECK(
        native_anon >= 3
        && native_call(syscall::Number::ioctl, static_cast<uptr>(native_anon), 0x4d10, 0) == (anon_token & 0xff)
    );
    {
        bool complete = true;
        const auto mapped = native::dispatch(
            kernel,
            pid,
            hw::Syscall{
                static_cast<uptr>(syscall::Number::mmap),
                {0, 4096, 3, OK_MAP_SHARED, static_cast<uptr>(fd), 0}
            },
            complete
        );
        CHECK(mapped == -19); // Row 15 is not built.
    }
    process->resources().personality = sched::UserPersonality::linux;
    std::puts("PASS hosted module files, native personality: ioctl, read, write, anonymous install");

    // Row 16: sysfs as libdrm's drmGetDevice2 walks it.
    {
        static fs::CpuSysFileSystem sysfs;
        static_cast<void>(kernel.vfs().create("/sys", fs::NodeType::directory));
        CHECK(kernel.vfs().mount("/sys", sysfs.root()));
        CHECK(kernel.vfs().list("/sys").value().count == 1); // No device described yet: devices only.
        const ModuleSysfsDevice
            gpu{ModuleBus::pci, "0000:00:02.0", "virtio-pci", 0x1af4, 0x1050, 0x1af4, 0x1100, 1, 0x030000};
        CHECK(table.set_sysfs(0, region.value(), gpu));
        CHECK(kernel.vfs().list("/sys").value().count == 4);
        auto text = [&](std::string_view path)
        {
            auto bytes = kernel.vfs().read_file(path);
            CHECK(bytes);
            return std::string(reinterpret_cast<const char*>(bytes.value().data.data()), bytes.value().size);
        };
        auto link = [&](const char* path)
        {
            std::array<std::byte, 256> out{};
            auto size = kernel.posix().readlinkat(posix::at_FDCWD, path, out);
            CHECK(size);
            return std::string(reinterpret_cast<const char*>(out.data()), size.value());
        };
        // drmNodeIsDRM, the subsystem, the PCI bus and device information.
        auto drm = kernel.vfs().stat("/sys/dev/char/226:128/device/drm");
        CHECK(drm && drm.value().type == fs::NodeType::directory);
        CHECK(link("/sys/dev/char/226:128") == "../../devices/pci0000:00/0000:00:02.0/drm/renderD128");
        CHECK(link("/sys/dev/char/226:128/device/subsystem") == "../../../bus/pci");
        CHECK(
            kernel.vfs().stat("/sys/bus/pci")
            && kernel.vfs().stat("/sys/bus/pci").value().type == fs::NodeType::directory
        );
        const auto uevent = text("/sys/dev/char/226:128/device/uevent");
        CHECK(
            uevent.find("PCI_SLOT_NAME=0000:00:02.0\n") != std::string::npos
            && uevent.find("PCI_ID=1AF4:1050\n") != std::string::npos
            && uevent.find("PCI_SUBSYS_ID=1AF4:1100\n") != std::string::npos
            && uevent.find("PCI_CLASS=30000\n") != std::string::npos && uevent.find("DRIVER=virtio-pci\n") == 0
        );
        CHECK(text("/sys/dev/char/226:128/device/vendor") == "0x1af4\n");
        CHECK(text("/sys/dev/char/226:128/device/device") == "0x1050\n");
        CHECK(text("/sys/dev/char/226:128/device/subsystem_vendor") == "0x1af4\n");
        CHECK(text("/sys/dev/char/226:128/device/subsystem_device") == "0x1100\n");
        CHECK(text("/sys/dev/char/226:128/device/revision") == "0x01\n");
        CHECK(text("/sys/dev/char/226:128/device/class") == "0x030000\n");
        CHECK(text("/sys/dev/char/226:0/dev") == "226:0\n");
        CHECK(
            text("/sys/class/drm/renderD128/uevent")
            == "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\nDEVTYPE=drm_minor\n"
        );
        CHECK(link("/sys/class/drm/card0/subsystem") == "../../../../../class/drm");
        CHECK(kernel.vfs().stat("/sys/class/drm/card0/device/vendor"));
        const auto classes = kernel.vfs().list("/sys/class/drm");
        CHECK(classes && classes.value().count == 3); // card0, renderD128 and the card7 node.
        const auto device_dir = kernel.vfs().list("/sys/devices/pci0000:00/0000:00:02.0");
        CHECK(device_dir && device_dir.value().count == 9);
        CHECK(kernel.vfs().list("/sys/devices/pci0000:00/0000:00:02.0/drm").value().count == 3);
        CHECK(kernel.vfs().stat("/sys/devices/system/cpu")); // The CPU part stays.
        // A sysfs attribute is read-only for everyone (kernfs).
        CHECK(kernel.posix().open("/sys/class/drm/card0/dev", posix::o_RDWR).status().code() == StatusCode::denied);
    }
    std::puts("PASS hosted module sysfs: /sys/dev/char, class/drm, the PCI device's ids, uevent and subsystem links");

    // Lifetime: a region with open files stays; an unload is refused while a
    // file lives; exit releases what the process still holds.
    CHECK(table.unregister_region(0, region.value()).code() == StatusCode::busy);
    CHECK(table.begin_unload(0).code() == StatusCode::busy);
    const usize releases_before = device.releases;
    native::release_process(kernel, pid);
    CHECK(kernel.scheduler().terminate_process(pid, 9));
    CHECK(device.releases == releases_before + 2 && device.releases == device.opens);
    CHECK(anonymous.releases == 3);
    CHECK(table.statistics().files == 0);
    CHECK(table.begin_unload(0));
    table.end_unload(0);
    CHECK(table.unregister_region(0, region.value()));
    CHECK(!kernel.vfs().stat("/dev/dri/renderD128"));
    CHECK(kernel.vfs().list("/dev").value().count == fs::DeviceFileSystem::root_entry_count + 2);
    CHECK(!kernel.vfs().stat("/sys/dev/char/226:128") && kernel.vfs().list("/sys").value().count == 1);
    std::puts(
        "PASS hosted module file lifetime: busy region and unload, exit releases each file once, nodes withdrawn"
    );
    CHECK(event::start_service());
    CHECK(kernel.scheduler().configure_cpus(2) && kernel.scheduler().set_online_cpus(3));
    child_watch(kernel);
    display_exit(kernel);
    window_waits(kernel);
    audio_waits(kernel);
    std::puts("PASS hosted event queue: child, input, display, window, audio, remote wake, close and reuse");
}
