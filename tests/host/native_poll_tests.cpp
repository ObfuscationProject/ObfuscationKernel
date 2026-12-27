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
} // namespace mock

namespace ok::arch
{
Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    return u64{3000000042};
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
        bool key_ready{};
        bool incoming{}, via_irq{}, race{};

        u32 capabilities() const override
        {
            return 1u << OK_INPUT_TYPE_KEY;
        }

        usize poll(std::span<display::InputSample> events) override
        {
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

    static Keyboard keyboard, other;
    static fs::DeviceFileSystem devfs;
    CHECK(display::seat().add_input(keyboard, "keyboard"));
    CHECK(display::seat().add_input(other, "other"));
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
    CHECK(!native::display_service(kernel, 1) && sequence() == wakes);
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
    CHECK(native::display_service(kernel, 2) && sequence() == wakes);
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
    deliver();
    CHECK(kicks == 1 && interrupt::events_posted());
    CHECK(smp::cpu_record(0).ipi_pending.exchange(0) & smp::ipi_device);
    CHECK(native::display_service(kernel, 1) && sequence() == ++wakes);
    CHECK(!interrupt::events_posted() && !keyboard.key_ready);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::interrupt);
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(kernel.posix().activate(process.pid()));
    read_input();
    CHECK(complete && result == sizeof(ok_input_event));
    ok_input_event event{};
    std::memcpy(&event, mock::memory.data(), sizeof(event));
    CHECK(event.code == 30 && event.timestamp_ns == 2);
    deliver();
    CHECK(kicks == 2 && interrupt::events_posted());
    CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
    CHECK(!interrupt::events_posted());
    // Servicing the seat between NIC completions must not add an IPI.
    for (usize n = 1; n <= 2; ++n)
    {
        deliver(7);
        CHECK(kicks == 2 + n && interrupt::take_event(interrupt::EventSource::network));
        CHECK(!interrupt::events_posted());
        CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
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
    CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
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
    CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::poll);
    CHECK(kernel.posix().activate(process.pid()));
    CHECK(interrupt::unbind_input_irq(second));
    read_input();
    CHECK(complete);
    read_input();
    CHECK(!complete);
    // The IRQ arrives inside poll(), after the pass cleared its marks.
    keyboard.race = true;
    CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::interrupt);
    CHECK(kernel.posix().activate(process.pid()));
    read_input();
    CHECK(complete);
    read_input();
    CHECK(!complete);
    keyboard.key_ready = true;
    CHECK(native::display_service(kernel, 2) && sequence() == ++wakes);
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
    CHECK(!native::display_service(kernel, 3) && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    read_input();
    CHECK(!complete && process.leader().wait_registration.active());
    CHECK(native::retire_display_owner(process.pid()));
    CHECK(!native::display_service(kernel, 4) && sequence() == ++wakes);
    CHECK(process.leader().wait_registration.source() == sched::WakeSource::thread);
    CHECK(process.leader().wait_registration.completion() == sched::WaitCompletion::ready);
    CHECK(kernel.posix().activate(process.pid()));
    CHECK(!native::display_service(kernel, 5) && sequence() == wakes);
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
    CHECK(!native::display_service(kernel, 6) && sequence() == wakes);
    CHECK(!native::display_service(kernel, 7) && sequence() == wakes);
    control(OK_SEAT_IOC_ACQUIRE);
    keyboard.rescue = true;
    CHECK(!native::display_service(kernel, 8) && sequence() == ++wakes);
    CHECK(!native::display_service(kernel, 9) && sequence() == wakes);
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
    seat_wakes(kernel, *process);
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
