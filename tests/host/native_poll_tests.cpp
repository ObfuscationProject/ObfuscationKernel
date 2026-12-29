#include "unavailable_realtime.hpp"
// Actual runtime wait registration with a hosted user-copy backend; no CPU traps.
#include "native_runtime_units.hpp"
#include "ok/fs/devfs.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/uapi/job_control.h"
#include "ok/user/linux_bootstrap.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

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
sched::SchedulerState* exit_scheduler{};
sched::ProcessId exit_child{};
} // namespace mock

namespace ok::arch
{
Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    if (mock::exit_child)
    {
        const auto child = std::exchange(mock::exit_child, 0);
        CHECK(mock::exit_scheduler->exit_process(child, 0));
    }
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

void vblank_wait(Kernel& kernel, sched::ProcessControlBlock& process)
{
    struct Scanout final : display::ScanoutDevice
    {
        u32 pixel{};

        display::ScanoutMode mode() const override
        {
            return {1, 1, 4, 60000, false};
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

    static Scanout scanout;
    const auto index = display::seat().add_scanout(scanout, "model");
    CHECK(index && index.value() == 1);
    const auto fd = kernel.posix().open("/dev/display1", OK_O_RDWR);
    CHECK(fd);
    const auto wait = [&](u64 sequence, i64 expected, u64 timestamp)
    {
        ok_display_vblank request{sizeof(request), 0, sequence, 42};
        std::memcpy(mock::memory.data(), &request, sizeof(request));
        bool complete = true;
        i64 result{};
        CHECK(
            native::display_ioctl(
                kernel,
                process,
                {static_cast<uptr>(fd.value()), OK_DISPLAY_IOC_WAIT_VBLANK, hw::user_begin},
                complete,
                result
            )
        );
        CHECK(complete && result == expected && !process.leader().wait_registration.active());
        std::memcpy(&request, mock::memory.data(), sizeof(request));
        CHECK(request.sequence == sequence && request.timestamp_ns == timestamp);
    };
    wait(u64{1} << 63, -OK_EOVERFLOW, 42);
    wait(1'106'804'644'423, -OK_EOVERFLOW, 42);
    wait(180, 0, 3'000'000'000);
    CHECK(kernel.posix().close(fd.value()));
}

// Every level watches twelve duplicates of the next: 20,736 paths, five instances.
void nested_duplicates(Kernel& kernel, sched::ProcessControlBlock& process)
{
    auto& posix = kernel.posix();
    const auto pid = process.pid();
    const auto pipe = posix.pipe(posix::o_NONBLOCK);
    CHECK(pipe);
    std::vector<i32> open{pipe.value()[0], pipe.value()[1]};
    std::vector<i32> below{pipe.value()[0]};
    for (usize level = 0; level < sched::max_epoll_depth; ++level)
    {
        const auto epoll = static_cast<i32>(native::desktop_epoll_create(kernel, pid, false));
        CHECK(epoll >= 0);
        for (const auto fd : below)
        {
            CHECK(native::desktop_epoll_control(kernel, pid, epoll, 1, fd, OK_POLLIN, 1) == 0);
        }
        open.push_back(epoll);
        below = {epoll};
        while (level + 1 < sched::max_epoll_depth && below.size() < 12)
        {
            const auto copy = posix.duplicate(epoll);
            CHECK(copy);
            open.push_back(copy.value());
            below.push_back(copy.value());
        }
    }
    ok_pollfd watch{below.front(), OK_POLLIN, 0};
    const auto begin = [&](uptr timeout, bool& complete)
    {
        std::memcpy(mock::memory.data(), &watch, sizeof(watch));
        complete = true;
        return native::dispatch(kernel, pid, {OK_SYS_POLL, {hw::user_begin, 1, timeout}}, complete);
    };
    bool complete{};
    const auto start = std::chrono::steady_clock::now();
    for (usize i = 0; i < 200; ++i)
    {
        CHECK(begin(0, complete) == 0 && complete);
    }
    CHECK(begin(~uptr{0}, complete) == 0 && !complete);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
    const std::byte byte{1};
    CHECK(posix.write(pipe.value()[1], {&byte, 1}));
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(posix.activate(pid));
    complete = true;
    CHECK(native::resume_owned_wait(kernel, process, process.leader(), complete) == 1 && complete);
    std::memcpy(&watch, mock::memory.data(), sizeof(watch));
    CHECK(watch.revents == OK_POLLIN);
    for (const auto fd : open)
    {
        CHECK(posix.close(fd));
    }
}

void seat_wakes(Kernel& kernel, sched::ProcessControlBlock& process)
{
    struct Keyboard final : display::InputDevice
    {
        bool rescue{};
        u64 delay{};
        bool key_ready{};
        bool incoming{}, via_irq{}, race{};

        u32 capabilities() const override
        {
            return 1u << OK_INPUT_TYPE_KEY;
        }

        usize poll(std::span<display::InputSample> events) override
        {
            mock::now += delay;
            delay = 0;
            if (race)
            {
                race = false;
                const smp::ScopedHostedCpu secondary{1};
                ok_interrupt_top_half(5);
                CHECK(interrupt::drain_platform_irqs() == 1);
            }
            if (key_ready)
            {
                key_ready = false;
                events[0] = {
                    {OK_INPUT_TYPE_KEY, 30, 1},
                    via_irq ? display::InputOrigin::interrupt : display::InputOrigin::poll
                };
                via_irq = false;
                return 1;
            }
            if (!rescue)
            {
                return 0;
            }
            rescue = false;
            events[0] = {{OK_INPUT_TYPE_KEY, display::chord_left_ctrl, 1}, display::InputOrigin::poll};
            events[1] = {{OK_INPUT_TYPE_KEY, display::chord_left_alt, 1}, display::InputOrigin::poll};
            events[2] = {{OK_INPUT_TYPE_KEY, display::chord_key, 1}, display::InputOrigin::poll};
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
    static Keyboard keyboard, other;
    static fs::DeviceFileSystem devfs;
    CHECK(display::seat().add_input(keyboard, "keyboard"));
    CHECK(display::seat().add_input(other, "other"));
    CHECK(kernel.vfs().mount("/dev", devfs.root()));
    const auto seat = kernel.posix().open("/dev/seat0", OK_O_RDWR);
    const auto input = kernel.posix().open("/dev/input/event0", OK_O_RDONLY);
    CHECK(seat && input);
    const auto key = native::display_node_wait_key({fs::DisplayNodeKind::input, 0});
    // How often the channel's serial had moved when this looked.
    const auto serial = [&] { return kernel.scheduler().wake_sequence(sched::ThreadWaitReason::device_read, key); };
    auto sequence = [&, last = serial(), moves = usize{}]() mutable
    {
        const auto now = serial();
        moves += now != last;
        last = now;
        return moves;
    };
    usize wakes = 0;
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
    vblank_wait(kernel, process);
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
        nested_duplicates(kernel, process);
        CHECK(device.destroy_buffer(process.pid(), 0, handle, [](auto) { return Status{}; }));
        CHECK(kernel.posix().close(fd.value()));
        // A key is waiting at the device when housekeeping finds the poll overdue.
        ok_pollfd keys{input.value(), OK_POLLIN, 0};
        std::memcpy(mock::memory.data(), &keys, sizeof(keys));
        complete = true;
        CHECK(
            native::dispatch(kernel, process.pid(), {OK_SYS_POLL, {hw::user_begin, 1, 11}}, complete) == 0 && !complete
        );
        keyboard.key_ready = true;
        mock::now += 12'000'000;
        {
            native::StepLock lock;
            CHECK(!lock.held() && native::display_service_due());
            CHECK(native::housekeeping(kernel, lock, 0, mock::now));
        }
        CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
        CHECK(kernel.posix().activate(process.pid()));
        complete = true;
        CHECK(native::resume_owned_wait(kernel, process, process.leader(), complete) == 1 && complete);
        std::memcpy(&keys, mock::memory.data(), sizeof(keys));
        CHECK(keys.revents == OK_POLLIN && sequence() == ++wakes);
        read_input();
        CHECK(complete && result == sizeof(ok_input_event));

        const auto latest = mock::now;
        mock::now -= 12000000;
        keyboard.key_ready = true;
        const auto sample = native::display_service(kernel);
        CHECK(sample && sample.value() == mock::now && native::serviced_ns == latest && sequence() == ++wakes);
        std::array<ok_input_event, 1> events{};
        const auto read = device.read_input(process.pid(), 0, mock::now, events);
        CHECK(read && read.value() == 1 && events[0].timestamp_ns == latest);
    }
    mock::now = native::serviced_ns;
    CHECK(service() && sequence() == wakes);
    {
        const auto epfd = static_cast<i32>(native::desktop_epoll_create(kernel, process.pid(), false));
        CHECK(
            epfd >= 0 && native::desktop_epoll_control(kernel, process.pid(), epfd, 1, input.value(), OK_POLLIN, 1) == 0
        );
        const ok_pollfd probe{epfd, OK_POLLIN, 0};
        native::PollRequest request{};
        request.output = hw::user_begin;
        request.descriptors = {&probe, 1};
        request.immediate = true;
        {
            smp::FreeSyscallScope free;
            CHECK(native::begin_poll(kernel, process.pid(), request, complete) == 0);
            CHECK(smp::take_locked_retry() && !process.leader().wait_registration.active());
            free.retried();
        }
        CHECK(native::begin_poll(kernel, process.pid(), request, complete) == 0 && complete);
        CHECK(kernel.posix().close(epfd));
    }
    CHECK(interrupt::start_platform_irqs());
    static Keyboard foreign;
    static interrupt::InputIrq binding(
        keyboard,
        +[](interrupt::InputIrq& self)
        {
            auto& device = static_cast<Keyboard&>(self.device());
            if (device.incoming)
            {
                device.via_irq = device.key_ready = true;
                ok_interrupt_top_half(6);
                CHECK(interrupt::drain_platform_irqs() == 1);
                // A turn can start after both top halves but before the seat post.
                const smp::ScopedHostedCpu boot{0};
                smp::return_work[0].begin();
            }
            return interrupt::InputCount{device.incoming ? 1u : 0u};
        }
    );
    static_assert(!std::is_constructible_v<interrupt::InputIrq, Keyboard&, void (*)(interrupt::InputIrq&)>);
    static interrupt::InputIrq unrelated(foreign, +[](interrupt::InputIrq&) { return interrupt::InputCount{1}; });
    const auto peer = +[](interrupt::InputIrq&) { return interrupt::InputCount{1}; };
    static interrupt::InputIrq shared(foreign, peer);
    const auto nic = +[](void*, interrupt::IrqLine) { interrupt::post_event(interrupt::EventSource::network); };
    static interrupt::InputArm::Lock queue_lock;
    static usize used{}, recycled{};
    const interrupt::InputArm arm{
        queue_lock,
        *+[](interrupt::InputIrq&)
         {
             CHECK(queue_lock.owned_by_current_cpu());
             used = 64;
         },
        *+[](interrupt::InputIrq&)
         {
             CHECK(queue_lock.owned_by_current_cpu() && used == 64);
             recycled += used;
             used = 0;
         }
    };
    CHECK(interrupt::bind_input_irq(unrelated, 6, interrupt::IrqTrigger::level, arm));
    CHECK(interrupt::bind_input_irq(shared, 5, interrupt::IrqTrigger::level, arm));
    CHECK(interrupt::platform_irq_handlers_within(reinterpret_cast<uptr>(peer), 1) == 1);
    CHECK(interrupt::bind_input_irq(binding, 5, interrupt::IrqTrigger::level, arm));
    CHECK(!interrupt::bind_input_irq(binding, 6, interrupt::IrqTrigger::level, arm));
    CHECK(recycled == 3 * 64 && !used);
    CHECK(interrupt::bind_platform_irq(7, interrupt::IrqTrigger::level, nic, nullptr));
    static usize kicks{};
    smp::detail::online.store(3);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
    {
        CHECK(cpu == 0);
        ++kicks;
    };
    const auto deliver = [](interrupt::IrqLine line = 5)
    {
        const smp::ScopedHostedCpu secondary{1};
        ok_interrupt_top_half(line);
        CHECK(interrupt::drain_platform_irqs() == 1);
    };
    read_input();
    CHECK(!complete && process.leader().wait_registration.active());
    CHECK(!interrupt::events_posted());
    deliver(6);
    CHECK(!kicks && !interrupt::events_posted());
    deliver(); // A shared line with no records for the keyboard.
    CHECK(!kicks && !interrupt::events_posted());
    keyboard.incoming = true;
    deliver();
    CHECK(smp::return_work[0].pending());
    deliver();
    CHECK(kicks == 1 && interrupt::events_posted());
    CHECK(smp::cpu_record(0).ipi_pending.exchange(0) & smp::ipi_device);
    CHECK(service() && sequence() == ++wakes);
    CHECK(!interrupt::events_posted() && !keyboard.key_ready);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::interrupt);
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(kernel.posix().activate(process.pid()));
    read_input();
    CHECK(complete && result == sizeof(ok_input_event));
    ok_input_event event{};
    std::memcpy(&event, mock::memory.data(), sizeof(event));
    CHECK(event.code == 30 && event.timestamp_ns == mock::now);
    deliver();
    CHECK(kicks == 2 && interrupt::events_posted());
    CHECK(service() && sequence() == ++wakes);
    CHECK(!interrupt::events_posted());
    // Servicing the seat between NIC completions must not add an IPI.
    for (usize n = 1; n <= 2; ++n)
    {
        deliver(7);
        CHECK(kicks == 2 + n && interrupt::take_event(interrupt::EventSource::network));
        CHECK(!interrupt::events_posted());
        CHECK(service() && sequence() == ++wakes);
    }
#if defined(__x86_64__) || defined(__i386__)
    static usize keys{}, mouse{};
    static interrupt::Ps2Irqs ps2(
        foreign,
        keyboard,
        +[](interrupt::InputIrq&)
        {
            CHECK(interrupt::unbind_ps2_irqs(ps2).code() == StatusCode::busy);
            CHECK(interrupt::platform_irq_bound(1) && interrupt::platform_irq_bound(12));
            return interrupt::InputCount{keys, mouse};
        }
    );
    CHECK(interrupt::bind_platform_irq(12, interrupt::IrqTrigger::level, nic, nullptr));
    CHECK(!interrupt::bind_ps2_irqs(ps2) && !interrupt::platform_irq_bound(1));
    CHECK(interrupt::unbind_platform_irq(12, nic, nullptr));
    CHECK(interrupt::bind_ps2_irqs(ps2));
    deliver(1);
    keys = 1;
    deliver(12);
    CHECK(!interrupt::events_posted() && kicks == 4);
    mouse = 1;
    deliver(1);
    deliver(12);
    CHECK(interrupt::events_posted() && kicks == 5);
    CHECK(service() && sequence() == ++wakes);
    CHECK(interrupt::unbind_ps2_irqs(ps2));
#endif
    read_input();
    CHECK(complete && result == sizeof(ok_input_event));
    read_input();
    CHECK(!complete);
    interrupt::drive_events(interrupt::EventSource::input);
    interrupt::InputIrq second(
        other,
        +[](interrupt::InputIrq&)
        {
            other.via_irq = other.key_ready = true;
            return interrupt::InputCount{1};
        }
    );
    CHECK(interrupt::bind_input_irq(second, 8, interrupt::IrqTrigger::level, arm));
    deliver(8);
    keyboard.key_ready = true;
    CHECK(service() && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::poll);
    CHECK(kernel.posix().activate(process.pid()));
    CHECK(interrupt::unbind_input_irq(second));
    read_input();
    CHECK(complete);
    read_input();
    CHECK(!complete);
    // The IRQ arrives inside poll(), after the pass cleared its marks.
    keyboard.race = true;
    CHECK(service() && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::interrupt);
    CHECK(kernel.posix().activate(process.pid()));
    read_input();
    CHECK(complete);
    read_input();
    CHECK(!complete);
    keyboard.key_ready = true;
    CHECK(service() && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::poll);
    CHECK(kernel.posix().activate(process.pid()));
    const auto before_release = kicks;
    control(OK_SEAT_IOC_RELEASE);
    deliver();
    CHECK(kicks == before_release && !interrupt::events_posted());
    smp::detail::ipi_sender = nullptr;
    smp::detail::online.store(1);
    smp::cpu_record(0).ipi_pending.store(0);
    CHECK(interrupt::unbind_input_irq(binding));
    CHECK(interrupt::unbind_input_irq(shared));
    CHECK(!interrupt::platform_irq_handlers_within(reinterpret_cast<uptr>(peer), 1));
    CHECK(interrupt::unbind_input_irq(unrelated));
    CHECK(interrupt::unbind_platform_irq(7, nic, nullptr));
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    read_input();
    CHECK(!complete && process.leader().wait_registration.active());
    CHECK(native::retire_display_owner(process.pid()));
    CHECK(!service() && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::thread);
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(kernel.posix().activate(process.pid()));
    CHECK(!service() && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    keyboard.rescue = true;
    read_input();
    CHECK(result == -OK_EACCES && !display::seat().holder() && !native::display_service_due());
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

void child_events(Kernel& kernel)
{
    auto& scheduler = kernel.scheduler();
    auto& posix = kernel.posix();
    const auto context = kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096});
    const auto init = scheduler.create_init_process(context);
    CHECK(init && posix.activate(init.value()));
    const auto pid = init.value();
    auto& owner = *scheduler.find(pid);
    auto& thread = owner.leader();
    thread.native_active = true;
    auto call = [&](hw::Syscall request)
    {
        bool complete = true;
        const auto result = native::dispatch(kernel, pid, request, complete);
        CHECK(complete);
        return result;
    };
    auto collect = [&] { return call({OK_SYS_WAIT4, {~uptr{0}, 0, OK_WNOHANG}}); };
    auto fork_child = [&](sched::ProcessId parent)
    {
        const auto child = scheduler.fork_process(parent);
        CHECK(child);
        return child.value();
    };

    owner.resources().personality = sched::UserPersonality::linux;
    CHECK(call({OK_SYS_CHILD_EVENTS, {}}) == -OK_ENOSYS);
    owner.resources().personality = sched::UserPersonality::native;
    for (usize i = 0; i < 6; ++i)
    {
        hw::Syscall bad{OK_SYS_CHILD_EVENTS, {}};
        bad.arguments[i] = ~uptr{0};
        CHECK(call(bad) == -OK_EINVAL);
    }
    const auto before = scheduler.open_tables_usage().descriptions.used;
    auto& limit = owner.resources().limits.open_files;
    const auto saved = limit.current;
    limit.current = 0;
    CHECK(call({OK_SYS_CHILD_EVENTS, {}}) == -24);
    CHECK(scheduler.open_tables_usage().descriptions.used == before);
    limit.current = saved;
    const auto fd = static_cast<i32>(call({OK_SYS_CHILD_EVENTS, {}}));
    const auto other = static_cast<i32>(call({OK_SYS_CHILD_EVENTS, {}}));
    CHECK(fd >= 0 && other >= 0 && fd != other && owner.fd_table().entry(fd)->close_on_exec);
    const auto id = owner.fd_table().entry(fd)->description;
    const auto copy = posix.duplicate(fd);
    CHECK(copy && scheduler.open_description(id)->references == 2);
    const auto sockets = posix.unix_socketpair(posix::o_NONBLOCK);
    CHECK(sockets);
    const std::byte byte{42};

    struct Message
    {
        ok_msghdr header;
        ok_iovec vector;
        ok_cmsghdr control;
        std::array<i32, 2> rights;
        std::byte payload;
    };

    Message message{};
    message.header.vectors = hw::user_begin + offsetof(Message, vector);
    message.header.vector_count = 1;
    message.header.control = hw::user_begin + offsetof(Message, control);
    message.header.control_length = OK_CMSG_SPACE(sizeof(message.rights));
    message.vector = {hw::user_begin + offsetof(Message, payload), 1};
    message.control = {OK_CMSG_LEN(sizeof(message.rights)), OK_SOL_SOCKET, OK_SCM_RIGHTS};
    message.rights = {sockets.value()[1], copy.value()};
    message.payload = byte;
    std::memcpy(mock::memory.data(), &message, sizeof(message));
    CHECK(call({OK_SYS_SENDMSG, {static_cast<uptr>(sockets.value()[0]), hw::user_begin}}) == -OK_EINVAL);
    CHECK(!scheduler.open_description(owner.fd_table().entry(sockets.value()[1])->description)->unix_queue_references);
    CHECK(!scheduler.open_description(id)->unix_queue_references);
    std::byte received{};
    CHECK(posix.read(sockets.value()[1], {&received, 1}).status().code() == StatusCode::would_block);
    CHECK(posix.close(sockets.value()[0]) && posix.close(sockets.value()[1]));

    std::array<ok_pollfd, 3> fds{{{fd, OK_POLLIN, 99}, {other, OK_POLLIN, 99}, {copy.value(), OK_POLLOUT, 99}}};
    auto output = [&] { std::memcpy(fds.data(), mock::memory.data(), sizeof(fds)); };
    auto poll = [&](i32 ms, i64 expected, bool block = false, bool unwatched = false)
    {
        std::memcpy(mock::memory.data(), fds.data(), sizeof(fds));
        bool complete = true;
        const auto result =
            native::dispatch(kernel, pid, {OK_SYS_POLL, {hw::user_begin, fds.size(), static_cast<uptr>(ms)}}, complete);
        CHECK(result == expected && complete != block);
        if (block)
        {
            CHECK(thread.wait_registration.active());
            auto wait = native::poll_objects.resolve(native::poll_object(pid, thread.tid));
            CHECK(wait && wait.value()->unwatched == unwatched);
            scheduler.put_prev(0);
        }
        else
        {
            CHECK(!native::poll_object(pid, thread.tid).pool && !thread.wait_registration.active());
            CHECK(scheduler.resume_current(0));
            output();
        }
    };
    auto resume = [&](i64 expected, bool rearm = false)
    {
        const auto ticket = thread.wait_registration.ticket();
        CHECK(!thread.wait_registration.active() && posix.activate(pid));
        scheduler.settle_wait_links(0);
        bool complete = true;
        auto result = native::resume_owned_wait(kernel, owner, thread, complete);
        CHECK(result && *result == expected && complete != rearm);
        CHECK(!scheduler.complete_wait(ticket, sched::WaitCompletion::ready));
        if (rearm)
        {
            CHECK(thread.wait_registration.active() && thread.wait_registration.ticket() != ticket);
            scheduler.put_prev(0);
        }
        else
        {
            CHECK(!native::poll_object(pid, thread.tid).pool);
            output();
        }
    };

    {
        const auto job = static_cast<i32>(call({OK_SYS_JOB_CREATE, {OK_JOB_KILL_ON_CLOSE}}));
        CHECK(job >= 0);
        const auto duplicate = posix.duplicate(job);
        CHECK(duplicate);
        auto controller = scheduler.pin_descriptor(owner.resources(), job, true);
        CHECK(controller && controller->process_job);
        const auto pair = posix.unix_socketpair(posix::o_NONBLOCK);
        CHECK(pair);
        const std::array<i32, 1> rights{duplicate.value()};
        CHECK(
            scheduler.send_unix_rights(owner.resources(), pair.value()[0], {&byte, 1}, rights).status().code()
            == StatusCode::invalid_argument
        );
        CHECK(!controller->unix_queue_references && posix.close(pair.value()[0]) && posix.close(pair.value()[1]));
        const auto saved_fds = fds;
        fds = {{{job, OK_POLLIN, 0}, {duplicate.value(), OK_POLLIN, 0}, {job, OK_POLLOUT, 0}}};
        poll(0, 2);
        CHECK(fds[0].revents == OK_POLLIN && fds[1].revents == OK_POLLIN && !fds[2].revents);
        const auto spawn = [&]
        {
            const auto child = scheduler.fork_process(pid, false);
            CHECK(child && scheduler.publish_fork(pid, child.value(), &controller));
            return child.value();
        };
        const auto leader = spawn();
        const auto grandchild = fork_child(leader);
        CHECK(scheduler.exit_process(leader, 0));
        poll(-1, 0, true);
        CHECK(scheduler.earliest_deadline() == ~u64{});
        CHECK(scheduler.exit_process(grandchild, 0));
        resume(2);
        CHECK(fds[0].revents == OK_POLLIN && fds[1].revents == OK_POLLIN && !fds[2].revents);
        CHECK(collect() > 0 && collect() > 0);
        mock::exit_scheduler = &scheduler;
        mock::exit_child = spawn();
        poll(100, 2);
        CHECK(!mock::exit_child && collect() > 0);
        // A nested registration uses EPOLLRDNORM even under a native poll.
        const auto epoll = static_cast<i32>(native::desktop_epoll_create(kernel, pid, true));
        CHECK(epoll >= 0 && native::desktop_epoll_control(kernel, pid, epoll, 1, job, 0x40, 1) == 0);
        const auto watched = spawn();
        const auto direct = fds;
        fds = {{{epoll, OK_POLLIN, 0}, {-1, 0, 0}, {-1, 0, 0}}};
        poll(-1, 0, true);
        CHECK(scheduler.exit_process(watched, 0));
        CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
        resume(1);
        const auto before_ready = native::poll_objects.accounting().allocations;
        const auto ticket = thread.wait_registration.ticket();
        bool immediate = true;
        native::PollRequest timing{};
        timing.output = hw::user_begin;
        CHECK(
            native::desktop_epoll_wait(kernel, pid, epoll, timing, {sched::invalid_description, 1, 12, 4}, immediate)
            == 1
        );
        CHECK(
            immediate && native::poll_objects.accounting().allocations == before_ready
            && thread.wait_registration.ticket() == ticket
        );
        CHECK(fds[0].revents == OK_POLLIN && collect() == static_cast<i64>(watched));
        CHECK(posix.close(epoll));
        fds = direct;
        const auto doomed = spawn();
        poll(-1, 0, true);
        CHECK(scheduler.close_descriptor(owner.resources(), job) && !scheduler.job_work_pending());
        CHECK(scheduler.close_descriptor(owner.resources(), duplicate.value()));
        CHECK(controller.reset());
        auto delivery = scheduler.take_job_signal();
        CHECK(delivery && delivery->pid == doomed && delivery->signal == 9);
        CHECK(scheduler.terminate_process(doomed, 9));
        resume(2);
        CHECK(collect() == static_cast<i64>(doomed));
        fds = saved_fds;
        std::puts("PASS job poll: empty level, adoption, pre-link exit, pinned last close");
    }
    CHECK(collect() == -10);
    poll(0, 0);
    CHECK(!fds[0].revents && !fds[1].revents && !fds[2].revents);
    const auto child = fork_child(pid);
    const auto& inherited = scheduler.find(child)->fd_table();
    CHECK(!inherited.contains(fd) && !inherited.contains(other) && !inherited.contains(copy.value()));
    CHECK(scheduler.open_description(id)->references == 2);
    CHECK(collect() == 0);
    const auto allocations = native::poll_objects.accounting().allocations;
    std::memcpy(mock::memory.data(), fds.data(), sizeof(fds));
    bool complete = true;
    smp::set_cpu_mode(0, smp::mode_kernel_free);
    CHECK(native::dispatch(kernel, pid, {OK_SYS_POLL, {hw::user_begin, fds.size(), 0}}, complete, true) == 0);
    smp::clear_cpu_mode(0, smp::mode_kernel_free);
    CHECK(smp::take_locked_retry() && native::poll_objects.accounting().allocations == allocations);

    // The timeout clock is sampled after the first probe and before any link.
    mock::exit_scheduler = &scheduler;
    mock::exit_child = child;
    poll(100, 2);
    CHECK(!mock::exit_child && fds[0].revents == OK_POLLIN && fds[1].revents == OK_POLLIN && !fds[2].revents);
    CHECK(call({OK_SYS_READ, {static_cast<uptr>(fd), hw::user_begin, 1}}) == -OK_EINVAL);
    poll(0, 2);
    const auto second = fork_child(pid);
    CHECK(scheduler.terminate_process(second, 9));
    CHECK(collect() == static_cast<i64>(child));
    poll(0, 2);
    CHECK(collect() == static_cast<i64>(second) && collect() == -10);
    poll(0, 0);

    // Neither the unrelated parent nor its dead child belongs to init yet.
    const auto parent = scheduler.create_user_process("parent", context);
    CHECK(parent && scheduler.set_runnable(parent.value()));
    const auto dead = fork_child(parent.value());
    const auto live = fork_child(parent.value());
    CHECK(scheduler.exit_process(dead, 7));
    CHECK(posix.activate(parent.value()));
    bool done = true;
    const auto local = native::dispatch(kernel, parent.value(), {OK_SYS_CHILD_EVENTS, {}}, done);
    CHECK(done && local >= 0);
    const ok_pollfd watching{static_cast<i32>(local), OK_POLLIN, 0};
    std::memcpy(mock::memory.data(), &watching, sizeof(watching));
    CHECK(native::dispatch(kernel, parent.value(), {OK_SYS_POLL, {hw::user_begin, 1, 0}}, done) == 1 && done);
    CHECK(posix.activate(pid));
    poll(-1, 0, true);
    CHECK(scheduler.exit_process(parent.value(), 0));
    resume(2);
    CHECK(collect() == static_cast<i64>(dead) && collect() == 0);
    CHECK(scheduler.reap_process(parent.value()));

    auto pipe = posix.pipe(posix::o_NONBLOCK);
    CHECK(pipe);
    fds[2] = {pipe.value()[0], OK_POLLIN, 0};
    sched::idle_window.begin();
    smp::return_work[0].begin();
    poll(200, 0, true);
    CHECK(!sched::idle_window.valid() && smp::return_work[0].pending());
    sched::idle_window.end();
    const auto deadline = mock::now + 200'000'000;
    CHECK(scheduler.earliest_deadline() == deadline);
    mock::now += 50'000'000;
    CHECK(scheduler.stop_process(live, OK_SIGSTOP));
    resume(0, true);
    CHECK(scheduler.continue_process(live));
    resume(0, true);
    CHECK(scheduler.earliest_deadline() == deadline);
    std::array<u16, sched::max_processes> expired{};
    mock::now = deadline;
    scheduler.expire_deadlines(mock::now, expired);
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::timeout);
    resume(0);
    CHECK(!fds[0].revents && !fds[1].revents && !fds[2].revents && collect() == 0);
    // Native shutdown discovery needs no fork.
    CHECK(kernel.vfs().create("/proc", fs::NodeType::directory));
    const auto source = kernel_proc_source(kernel);
    CHECK(scheduler.total_dispatches() && source.system(source.context).switches == scheduler.total_dispatches());
    kernel_procfs.attach(source);
    CHECK(kernel.vfs().mount("/proc", kernel_procfs.root()));
    std::memcpy(mock::memory.data(), "/proc", 6);
    const auto directory = call({OK_SYS_OPEN, {hw::user_begin, OK_O_DIRECTORY}});
    CHECK(directory >= 0);
    const auto bytes = call({OK_SYS_GETDENTS64, {static_cast<uptr>(directory), hw::user_begin, mock::memory.size()}});
    CHECK(bytes > 0 && posix.close(static_cast<i32>(directory)));
    char name[16]{};
    std::snprintf(name, sizeof(name), "%llu", static_cast<unsigned long long>(live));
    bool listed = false;
    for (i64 offset = 0; offset < bytes;)
    {
        u16 length{};
        CHECK(bytes - offset >= 20);
        std::memcpy(&length, mock::memory.data() + offset + 16, sizeof(length));
        CHECK(length >= 20 && length <= bytes - offset);
        listed |=
            std::strncmp(reinterpret_cast<const char*>(mock::memory.data() + offset + 19), name, length - 19) == 0;
        offset += length;
    }
    CHECK(listed);
    std::snprintf(reinterpret_cast<char*>(mock::memory.data()), mock::memory.size(), "/proc/%s/status", name);
    const auto status = call({OK_SYS_OPEN, {hw::user_begin, OK_O_RDONLY}});
    CHECK(status >= 0);
    const auto size = call({OK_SYS_READ, {static_cast<uptr>(status), hw::user_begin, mock::memory.size()}});
    CHECK(size > 0 && posix.close(static_cast<i32>(status)));
    const std::string_view info{reinterpret_cast<const char*>(mock::memory.data()), static_cast<usize>(size)};
    CHECK(info.contains("\nPPid:\t1\n") && info.contains("\nState:\tR "));

    const auto writer = owner.fd_table().entry(pipe.value()[1])->description;
    auto write_pipe = [&] { CHECK(scheduler.write_pipe(scheduler.open_description(writer)->pipe, {&byte, 1})); };
    poll(-1, 0, true);
    write_pipe();
    resume(1);
    CHECK(!fds[0].revents && !fds[1].revents && fds[2].revents == OK_POLLIN);
    std::byte read{};
    CHECK(posix.read(pipe.value()[0], {&read, 1}));
    poll(100, 0, true);
    CHECK(scheduler.exit_process(live, 3));
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    write_pipe();
    mock::now += 100'000'000;
    scheduler.expire_deadlines(mock::now, expired);
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::ready);
    resume(3);
    CHECK(collect() == static_cast<i64>(live));
    CHECK(posix.close(pipe.value()[0]) && posix.close(pipe.value()[1]));
    fds[2].fd = -1;

    // A competing collector can take the status before the poll owner runs.
    const auto lost = fork_child(pid);
    const auto winner = fork_child(pid);
    poll(-1, 0, true);
    CHECK(scheduler.exit_process(lost, 1) && scheduler.wait_process(pid, lost));
    resume(0, true);
    CHECK(scheduler.exit_process(winner, 2));
    resume(2);
    CHECK(collect() == static_cast<i64>(winner));

    const auto delayed = fork_child(pid);
    auto& channels = scheduler.wait_channels();
    std::array<u16, sched::WaitChannels::capacity()> held{};
    for (auto& entry : held)
    {
        entry = channels.insert(0, 0, {});
        CHECK(entry != sched::WaitChannels::none);
    }
    // Even with no spare link, the child channel wakes the poll.
    poll(1, 0, true);
    mock::now += 1'000'000;
    scheduler.expire_deadlines(mock::now, expired);
    CHECK(thread.wait_registration.completion() == sched::WaitCompletion::timeout);
    resume(0);
    poll(-1, 0, true);
    CHECK(scheduler.earliest_deadline() == ~u64{});
    CHECK(scheduler.exit_process(delayed, 0) && !thread.wait_registration.active());
    CHECK(thread.wait_registration.source() != sched::WakeSource::timer);
    resume(2);
    CHECK(fds[0].revents == OK_POLLIN && fds[1].revents == OK_POLLIN);
    CHECK(collect() == static_cast<i64>(delayed));
    for (auto entry : held)
    {
        CHECK(channels.release(entry));
    }
    CHECK(posix.fcntl(fd, posix::f_SETFD, 0));
    CHECK(scheduler.replace_image(pid, context, {}));
    CHECK(
        !owner.fd_table().contains(fd) && !owner.fd_table().contains(other) && !owner.fd_table().contains(copy.value())
    );
    CHECK(!scheduler.open_description(id) && scheduler.open_tables_usage().descriptions.used == before);
    CHECK(posix.activate(pid));
    thread.native_active = true;
    fds[0].fd = static_cast<i32>(call({OK_SYS_CHILD_EVENTS, {}}));
    CHECK(fds[0].fd >= 0);
    fds[1].fd = -1;
    poll(-1, 0, true);
    native::release_process(kernel, pid);
    CHECK(scheduler.exit_process(pid, 0));
    CHECK(!native::poll_objects.accounting().live_objects && scheduler.open_tables_usage().descriptions.used == before);
    std::puts("PASS hosted child events: ownership, level, adoption, check/link race, mixed waits and deadlines");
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
    child_events(kernel);
    std::puts("PASS hosted native poll: frozen request, duplicate pins, fd reuse, copy fault, teardown and peer error");
    std::puts("PASS hosted Linux bootstrap adapter: shared close, x86 TLS, i386 user_desc, MIPS time64/errno");
}
