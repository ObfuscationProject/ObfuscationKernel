#include "unavailable_realtime.hpp"
// Actual runtime wait registration with a hosted user-copy backend; no CPU traps.
#include "native_runtime_units.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/user/linux_bootstrap.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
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
bool writable = true;
u64 now = 3000000042;
} // namespace mock

namespace ok::arch
{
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
    return false;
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
    return Status::unsupported();
}

Result<AddressSpace> create_space(MappingView)
{
    return Status::unsupported();
}

Status update_space(const AddressSpace&, MappingView, MappingView)
{
    return Status::unsupported();
}

Status destroy_space(AddressSpace& space)
{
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

bool user_range(const AddressSpace&, uptr address, usize size, bool write)
{
    return size == 0
           || ((mock::writable || !write) && address >= user_begin && address - user_begin <= mock::memory.size()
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
    if (!user_range(space, address, size, true))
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

void seat_wakes(Kernel& kernel, sched::ProcessControlBlock& process)
{
    struct Keyboard final : display::InputDevice
    {
        bool rescue{};
        u64 delay{};
        bool key{};

        u32 capabilities() const override
        {
            return 1u << OK_INPUT_TYPE_KEY;
        }

        usize poll(std::span<display::InputRecord> events) override
        {
            mock::now += delay;
            delay = 0;
            if (key)
            {
                key = false;
                events[0] = {OK_INPUT_TYPE_KEY, 30, 1};
                return 1;
            }
            if (!rescue)
            {
                return 0;
            }
            rescue = false;
            events[0] = {OK_INPUT_TYPE_KEY, display::chord_left_ctrl, 1};
            events[1] = {OK_INPUT_TYPE_KEY, display::chord_left_alt, 1};
            events[2] = {OK_INPUT_TYPE_KEY, display::chord_key, 1};
            return 3;
        }
    };

    struct Screen final : display::ScanoutDevice
    {
        u32 pixel{};

        display::ScanoutMode mode() const override
        {
            return {1, 1, 4, 100000, false};
        }

        u32* framebuffer() override
        {
            return &pixel;
        }

        Status activate() override
        {
            return {};
        }

        Status flush(u32, u32, u32, u32) override
        {
            return {};
        }

        Status deactivate() override
        {
            return {};
        }
    };

    static Screen screen;
    CHECK(display::seat().add_scanout(screen, "test"));
    static Keyboard keyboard;
    static fs::DeviceFileSystem devfs;
    CHECK(display::seat().add_input(keyboard, "keyboard"));
    CHECK(kernel.vfs().mount("/dev", devfs.root()));
    const auto seat = kernel.posix().open("/dev/seat0", OK_O_RDWR);
    const auto input = kernel.posix().open("/dev/input/event0", OK_O_RDONLY);
    CHECK(seat && input);
    const auto key = native::display_node_wait_key({fs::DisplayNodeKind::input, 0});
    const auto sequence = [&] { return kernel.scheduler().wake_sequence(sched::ThreadWaitReason::device_read, key); };
    auto wakes = sequence();
    bool complete = true;
    i64 result{};
    const auto control = [&](uptr request)
    {
        const ok_seat_lease lease{sizeof(ok_seat_lease), OK_SEAT_UAPI_VERSION, 0, 0, 0};
        std::memcpy(mock::memory.data(), &lease, sizeof(lease));
        CHECK(
            native::display_ioctl(
                kernel,
                process,
                {static_cast<uptr>(seat.value()), request, hw::user_begin},
                complete,
                result
            )
        );
        CHECK(!result && sequence() == ++wakes);
    };
    const auto read_input = [&]
    {
        complete = true;
        const std::array<uptr, 6> args{static_cast<uptr>(input.value()), hw::user_begin, sizeof(ok_input_event)};
        CHECK(native::display_read(kernel, process, args, complete, result));
    };
    const auto service = [&]
    {
        CHECK(native::display_service(kernel));
        return native::display_service_due();
    };
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    // A repeated acquire that cannot store its answer keeps the lease it had.
    {
        const ok_seat_lease lease{sizeof(ok_seat_lease), OK_SEAT_UAPI_VERSION, 0, 0, 0};
        std::memcpy(mock::memory.data(), &lease, sizeof(lease));
        mock::writable = false;
        CHECK(
            native::display_ioctl(
                kernel,
                process,
                {static_cast<uptr>(seat.value()), OK_SEAT_IOC_ACQUIRE, hw::user_begin},
                complete,
                result
            )
        );
        mock::writable = true;
        CHECK(result == -OK_EFAULT && display::seat().holds(process.pid()));
    }
    CHECK(service() && sequence() == wakes);
    {
        // Device polling crosses both vblank and the later poll timeout.
        auto& device = display::seat();
        const auto fd = kernel.posix().open("/dev/display0", OK_O_RDONLY);
        CHECK(fd);
        auto buffer = device.reserve_buffer(process.pid(), 0, 1, 1, OK_DISPLAY_FORMAT_XRGB8888, 0);
        CHECK(buffer && device.commit_buffer(*buffer.value(), {}));
        const auto handle = buffer.value()->handle;
        CHECK(device.present(
            process.pid(),
            0,
            handle,
            OK_DISPLAY_PRESENT_EVENT,
            mock::now,
            [](auto, usize) { return mock::memory.data(); }
        ));
        const ok_pollfd watch{fd.value(), OK_POLLIN, 0};
        std::memcpy(mock::memory.data(), &watch, sizeof(watch));
        CHECK(
            native::dispatch(kernel, process.pid(), {OK_SYS_POLL, {hw::user_begin, 1, 11}}, complete) == 0 && !complete
        );
        keyboard.delay = 12000000;
        native::started = true;
        {
            native::StepLock lock;
            CHECK(native::housekeeping(kernel, lock, 0, mock::now - 1));
        }
        CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
        CHECK(kernel.posix().activate(process.pid()));
        complete = true;
        auto resumed = native::resume_owned_wait(kernel, process, process.leader(), complete);
        CHECK(resumed && *resumed == 1 && complete);
        std::array<ok_display_event, 1> flips{};
        CHECK(device.read_display_events(process.pid(), 0, mock::now, flips).value() == 1);
        // A timer setter wins the channel wake, then the owner misses a vblank.
        const auto timer = static_cast<i32>(native::desktop_timerfd_create(kernel, process.pid(), 1, true, true));
        const auto epoll = static_cast<i32>(native::desktop_epoll_create(kernel, process.pid(), false));
        CHECK(timer >= 0 && epoll >= 0);
        CHECK(native::desktop_epoll_control(kernel, process.pid(), epoll, 1, fd.value(), OK_POLLIN, 1) == 0);
        const auto timer_id = process.fd_table().entry(timer)->description;
        for (const auto watched : {fd.value(), epoll})
        {
            mock::now = (mock::now / 10000000 + 1) * 10000000;
            CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, 0, 0));
            CHECK(device.present(
                process.pid(),
                0,
                handle,
                OK_DISPLAY_PRESENT_EVENT,
                mock::now,
                [](auto, usize) { return mock::memory.data(); }
            ));
            std::array<ok_pollfd, 2> pair{{{watched, OK_POLLIN, 0}, {timer, OK_POLLIN, 0}}};
            std::memcpy(mock::memory.data(), pair.data(), sizeof(pair));
            complete = true;
            CHECK(
                native::dispatch(kernel, process.pid(), {OK_SYS_POLL, {hw::user_begin, 2, 11}}, complete) == 0
                && !complete
            );
            mock::now += 8000000;
            CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, mock::now + 1000000000, 0));
            CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
            mock::now += 1000000;
            CHECK(service() && native::serviced_ns == mock::now);
            mock::now += 3000000;
            CHECK(kernel.posix().activate(process.pid()));
            complete = true;
            CHECK(native::resume_owned_wait(kernel, process, process.leader(), complete) == 1 && complete);
            std::memcpy(pair.data(), mock::memory.data(), sizeof(pair));
            CHECK(pair[0].revents == OK_POLLIN && !pair[1].revents);
            CHECK(device.read_display_events(process.pid(), 0, mock::now, flips).value() == 1);
        }
        CHECK(kernel.posix().close(timer) && kernel.posix().close(epoll));
        CHECK(device.destroy_buffer(process.pid(), 0, handle, [](auto) { return Status{}; }));
        CHECK(kernel.posix().close(fd.value()));
        const auto latest = mock::now;
        mock::now -= 12000000;
        keyboard.key = true;
        const auto sample = native::display_service(kernel);
        CHECK(sample && sample.value() == mock::now && native::serviced_ns == latest && sequence() == ++wakes);
        std::array<ok_input_event, 1> events{};
        const auto read = device.read_input(process.pid(), 0, mock::now, events);
        CHECK(read && read.value() == 1 && events[0].timestamp_ns == latest);
    }
    control(OK_SEAT_IOC_RELEASE);
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    read_input();
    CHECK(!complete && process.leader().wait_registration.active());
    CHECK(native::retire_display_owner(process.pid()));
    CHECK(!service() && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(kernel.posix().activate(process.pid()));
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    keyboard.rescue = true;
    read_input();
    CHECK(result == -OK_EACCES && display::seat().revoked() == process.pid());
    // The read that found the chord wakes the nodes itself, before the next pass.
    CHECK(sequence() == ++wakes);
    {
        // Without POLLIN asked, only an error can end the revoked owner's poll.
        const auto& opened = *process.fd_table().entry(input.value());
        u16 events{};
        CHECK(native::display_poll_events(kernel, process.pid(), opened.description, 0, events));
        CHECK(events == OK_POLLERR);
    }
    CHECK(!service() && sequence() == wakes);
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    keyboard.rescue = true;
    CHECK(!service() && sequence() == ++wakes);
    CHECK(!service() && sequence() == wakes);
    CHECK(kernel.posix().close(input.value()) && kernel.posix().close(seat.value()));
}

int main()
{
    static Kernel kernel;
    CHECK(kernel.boot({}));
    auto created = kernel.scheduler().create_user_process(
        "poll-fixture",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(created);
    const auto pid = created.value();
    CHECK(kernel.posix().activate(pid));
    auto* process = kernel.scheduler().find(pid);
    process->leader().native_active = true;
    const auto initial_time = mock::now;
    seat_wakes(kernel, *process);
    mock::now = initial_time;
    // Exercise actual personality adapters against the shared native boundary.
    // Register/byte layouts are explicit golden inputs, not generated by the adapter.
    using Profile = abi::linux_user::Profile;
    auto shared = [&](hw::Syscall call, bool& done) { return native::dispatch(kernel, pid, call, done); };
    hw::UserFrame linux{};
    bool linux_done = true;
    linux.registers[14] = 3;
    linux.registers[9] = ~uptr{0}; // x86_64 close(-1)
    CHECK(user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared) == -9);
    linux.registers[14] = 0; // read(-1, unmapped, 1) validates the descriptor first.
    linux.registers[10] = 0;
    linux.registers[11] = 1;
    CHECK(user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared) == -9);
    linux.registers[9] = 1; // stdout is not readable.
    CHECK(user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared) == -9);
    linux.registers[14] = 218;
    linux.registers[9] = ~uptr{0};
    CHECK(
        user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared)
        == static_cast<i64>(pid)
    );
    CHECK(process->leader().tls.clear_tid_address == ~uptr{0});
    linux.registers[14] = 158;
    linux.registers[9] = 0x1002;
    linux.registers[10] = hw::user_begin + 512;
    CHECK(user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared) == 0);
    CHECK(linux.fs_base == hw::user_begin + 512);
    linux.registers[14] = 205;
    CHECK(user::linux_bootstrap::dispatch<Profile::x86_64>(kernel, pid, linux, linux_done, shared) == -38);
    linux = {};
    linux.registers[2] = 4403;
    linux.registers[4] = 1;
    linux.registers[5] = hw::user_begin + 128;
    CHECK(user::linux_bootstrap::dispatch<Profile::mips>(kernel, pid, linux, linux_done, shared) == 0);
    const std::array<u8, 16> time64{0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 42};
    CHECK(std::memcmp(mock::memory.data() + 128, time64.data(), time64.size()) == 0);
    CHECK(user::linux_bootstrap::complete<Profile::mips>(linux, -38));
    CHECK(linux.registers[2] == 89 && linux.registers[7] == 1);
    CHECK(!user::linux_bootstrap::complete<Profile::mips>(linux, INT64_MIN));
    CHECK(linux.registers[2] == 89 && linux.registers[7] == 1);
    linux = {};
    linux.registers[7] = 243;
    linux.registers[4] = hw::user_begin + 256;
    std::array<u32, 4> user_desc{~u32{0}, static_cast<u32>(hw::user_begin + 512), 0xfffff, 0x51};
    std::memcpy(mock::memory.data() + 256, user_desc.data(), sizeof(user_desc));
    CHECK(user::linux_bootstrap::dispatch<Profile::i386>(kernel, pid, linux, linux_done, shared) == 0);
    std::memcpy(user_desc.data(), mock::memory.data() + 256, sizeof(user_desc));
    CHECK(user_desc[0] == 7 && linux.gs_base == hw::user_begin + 512 && linux.registers[8] == 0x3b);
    linux.registers[7] = 90;
    CHECK(user::linux_bootstrap::dispatch<Profile::i386>(kernel, pid, linux, linux_done, shared) == -38);
    auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipes);
    const auto readfd = pipes.value()[0], writefd = pipes.value()[1];
    const auto reader = process->fd_table().entry(readfd)->description;
    const auto writer = process->fd_table().entry(writefd)->description;
    std::array<ok_pollfd, 2> input{{{readfd, OK_POLLIN, 99}, {readfd, OK_POLLIN, 88}}};
    std::memcpy(mock::memory.data(), input.data(), sizeof(input));
    bool complete = true;
    CHECK(
        native::dispatch(kernel, pid, {OK_SYS_POLL, {hw::user_begin, 2, ~uptr{0}, 0, 0, 0}}, complete) == 0 && !complete
    );
    CHECK(process->state() == sched::ProcessState::blocked);
    CHECK(kernel.scheduler().open_description(reader)->references == 3);
    const auto object = native::poll_waits[0].object;
    auto resolved = native::poll_objects.resolve(object);
    CHECK(resolved);
    auto& wait = *resolved.value();
    CHECK(wait.pid == pid && wait.count == 2);
    // Request mutation and descriptor reuse cannot redirect the retained wait.
    input[0] = {writefd, OK_POLLOUT, 77};
    std::memcpy(mock::memory.data(), input.data(), sizeof(input));
    CHECK(kernel.scheduler().close_descriptor(process->resources(), readfd));
    CHECK(kernel.scheduler().install_descriptor(process->resources(), readfd, writer));
    CHECK(kernel.scheduler().open_description(reader)->references == 2);
    CHECK(native::poll_ready(kernel, wait).value() == 0);
    const std::byte byte{42};
    CHECK(kernel.scheduler().write_pipe(kernel.scheduler().open_description(writer)->pipe, {&byte, 1}, true));
    CHECK(native::poll_ready(kernel, wait).value() == 2);
    CHECK(native::poll_output(process->resources().native_space, wait));
    std::memcpy(input.data(), mock::memory.data(), sizeof(input));
    CHECK(input[0].fd == writefd && input[0].events == OK_POLLOUT && input[0].revents == OK_POLLIN);
    CHECK(input[1].revents == OK_POLLIN);
    mock::writable = false;
    CHECK(!native::poll_output(process->resources().native_space, wait));
    mock::writable = true;
    // Teardown releases both reader pins; the reused fd remains a writer.
    native::release_process(kernel, pid);
    CHECK(!native::poll_objects.resolve(object) && !process->leader().native_active);
    CHECK(native::page_pool.object_count() == 0);
    CHECK(kernel.scheduler().open_description(reader) == nullptr);
    auto ready = kernel.posix().ready_description(writer, posix::ReadyEvents::none);
    CHECK(ready && ready.value().events == posix::ReadyEvents::error);
    native::release_process(kernel, pid);
    CHECK(kernel.scheduler().open_description(writer)->references == 2);
    CHECK(kernel.scheduler().terminate_process(pid, 9));
    CHECK(kernel.scheduler().open_description(writer) == nullptr);
    CHECK(native::poll_waits[0].pid == 0);
    std::puts("PASS hosted native poll: frozen request, duplicate pins, fd reuse, copy fault, teardown and peer error");
    std::puts("PASS hosted Linux bootstrap adapter: shared close, x86 TLS, i386 user_desc, MIPS time64/errno");
}
