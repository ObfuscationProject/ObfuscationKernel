// Real step, scheduler and Linux dispatch with synthetic entries and a stepped clock.
#include "net_cost.hpp"

#include <functional>
#include <memory>

namespace
{
enum class Point : unsigned
{
    checking,
    admitted,
    resume,
    owner,
    lease,
    abi,
    translations,
    capture,
    restart,
    vfs,
    epoch,
    frame,
    backend,
    account,
    space,
    rcu,
    enter,
    hardware,
    count
};
void return_point(Point);
bool copy_callback();

struct
{
    unsigned pinned_signals{}, unqueued_signals{}, mapping_pins{}, scalar{}, paths{}, path_words{}, ram_reads{},
        ram_writes{}, tty{}, udp{}, display{}, storage{}, clock{}, owners{}, polls{}, descriptions{}, signal_scans{};
} services;
} // namespace

#define OK_NET_COPY_CALLBACK() ::copy_callback()
#define OK_GPR_ENTRY 1
#define OK_SERVICE_POINT(name) ++::services.name
#define OK_RETURN_POINT(point) ::return_point(::Point::point)
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#define OK_NATIVE_MODEL_MEMORY_BYTES (17 * 4096)
#include "../../src/arch/tlb_tags.hpp"
#include "../../src/core/shutdown_commit.hpp"
#include "../../src/smp/cpu_time.hpp"
#include "native_child_exit_runtime_fixture.hpp"
#include "ok/arch/smp.hpp"
#include "ok/core/module_services.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "tcp_test_storage.hpp"
#undef OK_RETURN_POINT
#undef OK_SERVICE_POINT

namespace ok::arch::execution
{
usize loads{}, spills{};
bool live{};

void ok_spill_user_fp(UserFrame*)
{
    CHECK(live);
    live = false;
    ++spills;
}

Result<Trap> enter_batched(AddressSpace& space, UserFrame& frame, const KernelEntryStackView& view, u32* resident)
{
    CHECK(live == bool(resident && *resident));
    loads += !live;
    live = true;
    auto trap = enter_owned(space, frame, view);
    if (!resident || !trap || trap.value().kind != TrapKind::syscall)
    {
        ok_spill_user_fp(&frame);
    }
    if (resident)
    {
        *resident = live;
    }
    return trap;
}
} // namespace ok::arch::execution

namespace
{
std::string_view refused{};
std::string console_text;
} // namespace

extern "C" void ok_platform_console_write_char(char value)
{
    console_text += value;
}

namespace ok::arch::smp
{
// Four CPUs, of which bring-up uses only the first.
Status discover(boot::CpuTopologyMap& map)
{
    map.count = 4;
    map.method = boot::CpuStartMethod::x86_sipi;
    for (usize i = 0; i < map.count; ++i)
    {
        map.cpus[i] = {.hardware_id = i, .enabled = true};
    }
    return {};
}

std::string_view start_method_name(const boot::CpuTopologyMap&) noexcept
{
    return "sipi";
}

Status prepare_boot_cpu(const boot::CpuTopologyMap&)
{
    constexpr std::string_view reason{"local-timer-uncalibrated"};
    return refused == reason ? Status::io_error(reason) : Status::success();
}

u64 current_hardware_id() noexcept
{
    return 0;
}

std::string_view clock_sync_name() noexcept
{
    return {};
}

void send_ipi(ok::smp::CpuId, u64) noexcept
{
}
} // namespace ok::arch::smp

namespace ok::arch::execution
{
TlbTagReport tlb_tag_report(u32) noexcept
{
    return {};
}
} // namespace ok::arch::execution

namespace
{
Kernel kernel;
constexpr u64 quantum = 250'000;
u64 cost = quantum;
usize calls{};
usize captures{};
u64 number{228}; // x86_64 clock_gettime
void (*post)(){};
i32 pipe_fd{};
i32 poll_timeout{};
uptr select_mask{};
std::array<u64, 9> seen_left{};
bool mismatch{};
uptr mask_how{1}, mask_out{};
bool bad_return{};
usize pipe_bytes{1};
std::array<i32, 2> sockets{};
bool benchmark_round{}, stream_write{}, pipe_round{}, mask_round{};

bool copy_callback()
{
    return mock::input_hook != nullptr;
}

void trap(hw::AddressSpace&, hw::UserFrame& f, const hw::KernelEntryStackView&)
{
    return_point(Point::hardware);
    CHECK(!smp::kernel_lock.owned_by_current_cpu());
    const auto cpu = smp::current_cpu();
    CHECK(native::runtime_step_active[cpu] && native::entry_stacks.active_on(cpu));
    CHECK(kernel.scheduler().cpu_slot(cpu).occupied());
    mock::now += cost;
    if (mock::entry_trap.kind == hw::TrapKind::syscall)
    {
        CHECK(++calls <= 256);
        f.pc = site + 2;
        if (number == 44 && calls > 1)
        {
            CHECK(f.registers[14] == (benchmark_round && calls == 3 ? 1u : 64u));
        }
        if (number == 257 && calls > 1)
        {
            CHECK(f.registers[14] == (calls % 2 ? 0u : 4u));
        }
        f.registers[14] = number;
        f.registers[9] = number == 35 || number == 99 ? info_address : 1;
        f.registers[10] = number == 35 ? 0 : info_address;
        if (number == 3 || number == 16)
        {
            f.registers[9] = pipe_fd;
            f.registers[10] = 0x5414; // x86_64 TIOCSWINSZ
            f.registers[11] = info_address;
        }
        if (number == 44)
        {
            f.registers[14] = calls % 2 ? 44 : 45;
            f.registers[9] = sockets[calls % 4 == 2 || calls % 4 == 3];
            f.registers[10] = info_address + (calls % 2 ? 0 : 64);
            f.registers[11] = 64;
            f.registers[5] = f.registers[7] = f.registers[6] = 0;
            if (benchmark_round)
            {
                if (calls == 1)
                {
                    f.registers[14] = stream_write ? 1 : 44;
                    f.registers[7] = info_address + 128;
                    f.registers[6] = 16;
                }
                else if (calls == 2)
                {
                    f.registers[14] = 7;
                    f.registers[9] = info_address + 160;
                    f.registers[10] = 1;
                    f.registers[11] = 1000;
                }
                else if (calls == 3)
                {
                    f.registers[14] = 45;
                    f.registers[10] = info_address + 64;
                }
                else
                {
                    f.registers[14] = 39;
                }
            }
        }
        if (number == 232 || number == 281 || number == 7 || number == 271)
        {
            const bool epoll = number == 232 || number == 281;
            f.registers[9] = epoll ? pipe_fd : info_address;
            f.registers[10] = epoll ? info_address : 1;
            f.registers[11] = epoll ? 1 : number == 271 ? info_address + 64 : poll_timeout;
            f.registers[5] = epoll ? poll_timeout : 0;
            f.registers[7] = 0;
            f.registers[6] = 8;
        }
        if (number == 23 || number == 270)
        {
            f.registers[9] = pipe_fd + 1;
            f.registers[10] = select_mask;
            f.registers[11] = f.registers[5] = f.registers[6] = 0;
            f.registers[7] = info_address + 64;
        }
        if (number == 17 || number == 18)
        {
            f.registers[9] = 3;
            f.registers[11] = hw::page_size;
            f.registers[5] = 0;
        }
        if (number == 262)
        {
            f.registers[9] = -100;
            f.registers[11] = info_address + 256;
            f.registers[5] = 0;
        }
        if (number == 257)
        {
            f.registers[14] = calls % 2 ? 257 : 3;
            f.registers[9] = calls % 2 ? -100 : 4;
            f.registers[10] = info_address;
            f.registers[11] = f.registers[5] = 0;
        }
        if (number == 202)
        {
            f.registers[9] = info_address;
            f.registers[10] = mismatch ? 128 : 129;
            f.registers[11] = 1;
            f.registers[5] = 0;
        }
        if (number == 14)
        {
            f.registers[9] = mask_how;
            f.registers[11] = mask_out;
            f.registers[5] = 8;
            if (mask_round)
            {
                f.registers[9] = calls % 2 ? 0 : 2;
                f.registers[10] = calls % 2 ? info_address : info_address + 16;
                f.registers[11] = calls % 2 ? info_address + 16 : 0;
            }
        }
        if (number == 62)
        {
            const auto& slot = kernel.scheduler().cpu_slot(cpu);
            if (mock::last_frame.pc == handler)
            {
                using Frame = native::X86SignalFrame;
                CHECK(slot.thread->native_signal_mask.contains(sigchld));
                CHECK(
                    mock::last_frame.registers[9] == sigchld
                    && mock::last_frame.registers[10] == f.sp + Frame::info_offset
                );
                CHECK(mock::last_frame.registers[11] == f.sp + 8 && !mock::last_frame.fp_state[160]);
                auto* bytes = mock::memory.data() + (f.sp - hw::user_begin);
                u32 sender{};
                std::memcpy(&sender, bytes + Frame::info_offset + Frame::InfoCodec::pid_offset, sizeof(sender));
                CHECK(sender == slot.pid);
                // Edit the saved RAX, or refuse the return through a bad CS.
                const u64 edited = 0x1234;
                std::memcpy(bytes + Frame::context_offset + (bad_return ? 144 : 13 * 8), &edited, sizeof(edited));
                f.sp += 8;
                f.registers[14] = 15;
            }
            else
            {
                CHECK(!slot.thread->native_signal_mask.contains(sigchld) && f.fp_state[160] == 0x58);
                f.registers[9] = slot.pid;
                f.registers[10] = sigchld;
            }
        }
        if (number <= 1)
        {
            f.registers[9] = pipe_fd;
            f.registers[11] = 1;
            if (pipe_round)
            {
                CHECK(calls == 1 || mock::last_frame.registers[14] == pipe_bytes);
                if (pipe_bytes == hw::page_size)
                {
                    f.registers[10] = hw::user_begin + (calls % 2 ? 0 : hw::page_size);
                    f.registers[11] = pipe_bytes;
                }
                f.registers[14] = calls % 2;
                f.registers[9] = sockets[calls % 2];
            }
        }
    }
    if (post)
    {
        post();
    }
}

void pass(bool direct = true)
{
    smp::bkl_lock();
    if (direct)
    {
        static_cast<void>(native::step_from_kernel_loop(kernel));
    }
    else
    {
        // Same loop handoff with the original one-trap policy.
        smp::bkl_unlock();
        static_cast<void>(native::step(kernel));
        interrupt::lock_kernel_serving_interrupts();
        smp::bkl_mark_work();
    }
    CHECK(smp::kernel_lock.owned_by_current_cpu());
    smp::bkl_unlock();
    CHECK(native::runtime_status() && !native::any_step_active() && !native::entry_stacks.active_on(0));
    CHECK(!hw::live && hw::loads == hw::spills);
    CHECK(!kernel.scheduler().cpu_slot(0).occupied());
}

void measure(const char* name, usize count, bool direct)
{
    auto& s = kernel.scheduler();
    const auto locks = smp::bkl_cpus[0].acquired.load();
    const auto dispatches = s.cpu_slot(0).times.read().dispatches;
    const auto entries = mock::entries;
    const auto clocks = mock::clock_reads;
    const auto outputs = mock::outputs;
    usize passes = 0;
    do
    {
        pass(direct);
        CHECK(++passes <= 32);
    } while (mock::entries - entries < count);
    CHECK(mock::entries - entries == count);
    std::printf(
        "%s %s entries=%zu passes=%zu picks=%llu bkl=%zu clocks=%zu outputs=%zu\n",
        direct ? "bounded" : "single",
        name,
        count,
        passes,
        static_cast<unsigned long long>(s.cpu_slot(0).times.read().dispatches - dispatches),
        static_cast<usize>(smp::bkl_cpus[0].acquired.load() - locks),
        mock::clock_reads - clocks,
        mock::outputs - outputs
    );
    std::fflush(stdout);
    CHECK(passes == (direct || !count ? 1 : count));
    CHECK(s.cpu_slot(0).times.read().dispatches - dispatches == (count ? passes : 0u));
}

void costs(bool direct)
{
    auto& s = kernel.scheduler();
    measure("idle", 0, direct);
    CHECK(s.cpu_idle(0));
    CHECK(native::idle());
    smp::return_work[0].post();
    CHECK(!native::idle());
    auto pid = create(kernel);
    auto& t = s.find(pid)->leader();
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto outputs = mock::outputs;
    const auto queued = t.queue_sequence;
    const auto fast_clocks = services.clock;
    const auto scalar = services.scalar;
    const auto activations = native::entry_stacks.accounting().activations;
    const auto reads = mock::clock_reads;
    measure("clock", 8, direct);
    CHECK(!direct || mock::clock_reads - reads <= 14);
    CHECK(native::entry_stacks.accounting().activations - activations == (direct ? 1 : 8));
    CHECK(services.clock == fast_clocks + 8);
    CHECK(services.scalar - scalar == (direct ? 7u : 0u));
    CHECK(t.queue_sequence == queued + (direct ? 1 : 8) && t.queued_cpu == 0);
    CHECK(t.fair_lag_ns == (direct ? 8 : 1) * static_cast<i64>(quantum));
    u64 result[2]{};
    std::memcpy(result, mock::memory.data() + info_address - hw::user_begin, sizeof(result));
    CHECK(result[0] * 1'000'000'000 + result[1] == mock::now);
    CHECK(mock::outputs == outputs + 8 && !t.syscall_pending && t.native_frame.registers[14] == 0);
    CHECK(s.process_cpu_ns(*s.find(pid)) == 8 * quantum);
    mock::entry_trap = {hw::TrapKind::timer};
    measure("tick", 1, direct);
    number = 35; // nanosleep
    const u64 request[2]{1, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, request, sizeof(request));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    measure("block", 1, direct);
    CHECK(t.syscall_pending && t.wait_registration.active() && t.state == sched::ProcessState::blocked);
    release(kernel, pid);
    number = 228;
}

void identities(bool direct)
{
    auto& scheduler = kernel.scheduler();
    for (const auto personality : {sched::UserPersonality::linux, sched::UserPersonality::native})
    {
        const auto pid = create(kernel);
        auto& owner = *scheduler.find(pid);
        auto& t = owner.leader();
        owner.resources().personality = personality;
        mock::entry_trap = {hw::TrapKind::syscall, 256};
        for (const auto call : {39u, 186u})
        {
            calls = captures = 0;
            number = call;
            const auto before = native::entry_stacks.accounting().activations;
            const auto entries = native::entry_total();
            const auto total = smp::free_cpus[0].free_syscalls.load();
            const auto time = t.user_ns;
            const auto fp = t.native_frame.fp_state;
            const auto loads = hw::loads;
            const auto scalar = services.scalar;
            measure(call == 39 ? "getpid" : "gettid", 8, direct);
            CHECK(services.scalar - scalar == (direct && personality == sched::UserPersonality::linux ? 7u : 0u));
            CHECK(captures == (direct ? 1u : 8u));
            CHECK(hw::loads - loads == (direct ? 2u : 8u));
            CHECK(native::entry_stacks.accounting().activations == before + captures);
            CHECK(native::entry_total() == entries + 8 && smp::free_cpus[0].free_syscalls.load() == total + 8);
            CHECK(t.user_ns == time + 8 * quantum && t.native_frame.fp_state == fp);
            CHECK(
                !t.syscall_pending
                && t.native_frame.registers[personality == sched::UserPersonality::linux ? 14 : 0]
                       == (call == 39 ? pid : t.tid)
            );
        }
        if (direct)
        {
            calls = captures = 0;
            number = 39;
            const auto loads = hw::loads;
            post = []
            {
                if (calls == 2)
                {
                    mock::entry_trap = {hw::TrapKind::timer};
                }
            };
            pass();
            CHECK(calls == 2 && captures == 1 && hw::loads == loads + 2);
            mock::entry_trap = {hw::TrapKind::syscall, 256};
            // The last trap alone reaches the observers, even when it blocks.
            calls = captures = 0;
            number = 39;
            post = [] { number = 35; };
            pass();
            post = nullptr;
            CHECK(calls == 2 && captures == 1 && t.syscall_pending && t.wait_registration.active());
        }
        release(kernel, pid);
    }
    number = 228;
    calls = 0;
}

void ordinary()
{
    const auto pid = create(kernel);
    auto& s = kernel.scheduler();
    auto& t = s.find(pid)->leader();
    CHECK(kernel.posix().activate(pid));
    const auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipes && kernel.posix().activate(0));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto run = [&](u64 n, const char* name)
    {
        number = n;
        calls = captures = 0;
        const auto before = native::entry_stacks.accounting().activations;
        const auto time = t.user_ns;
        measure(name, 8, true);
        CHECK(native::entry_stacks.accounting().activations == before + 1);
        CHECK(t.user_ns == time + 8 * quantum && !t.syscall_pending);
        CHECK(static_cast<i64>(t.native_frame.registers[14]) == (mismatch ? -11 : n <= 1 ? 1 : 0));
        CHECK(captures == (n <= 1 || n == 202 || n == 14 ? 1 : 8));
    };
    run(102, "getuid");
    const auto futex_locks = smp::lock_stat_total(smp::LockStat::futex, false);
    const auto scalar = services.scalar;
    run(202, "futex-wake");
    CHECK(services.scalar == scalar + 7);
    CHECK(smp::lock_stat_total(smp::LockStat::futex, false) == futex_locks + 8);
    mismatch = true;
    std::memset(mock::memory.data() + info_address - hw::user_begin, 0, sizeof(u32));
    run(202, "futex-mismatch");
    mismatch = false;
    const auto clocks = mock::clock_reads;
    const auto out = mock::outputs;
    const auto in = mock::copies;
    mask_round = true;
    run(14, "sigprocmask");
    CHECK(services.scalar == scalar + 14);
    mask_round = false;
    // The terminal staged input is discarded and read again under dispatch.
    CHECK(mock::outputs == out + 4 && mock::copies == in + 9 && !t.native_signal_mask.words[0]);
    CHECK(mock::clock_reads - clocks <= 14);
    mock::input_hook = [](uptr, usize) { mock::now += 2'000'000; };
    calls = 0;
    pass();
    CHECK(calls == 1 && !t.syscall_pending);
    mock::input_hook = nullptr;
    s.find(pid)->resources().personality = sched::UserPersonality::native;
    number = 102;
    calls = captures = 0;
    const auto native_turn = native::entry_stacks.accounting().activations;
    measure("native-getuid", 8, true);
    CHECK(captures == 8 && native::entry_stacks.accounting().activations == native_turn + 1);
    CHECK(!t.native_frame.registers[0] && !t.syscall_pending);
    s.find(pid)->resources().personality = sched::UserPersonality::linux;
    pipe_fd = pipes.value()[1];
    auto& byte = mock::memory[info_address - hw::user_begin];
    byte = std::byte{67};
    net_cost::counts = {};
    const auto buckets = smp::lock_stat_total(smp::LockStat::wait_hash, false);
    sockets = pipes.value();
    pipe_round = true;
    run(1, "pipe1");
    pipe_round = false;
    run(1, "write");
    pipe_fd = pipes.value()[0];
    byte = std::byte{};
    run(0, "read");
    CHECK(byte == std::byte{67});
    CHECK(!net_cost::counts.rights_scans && !net_cost::counts.page_scans && net_cost::counts.owner_checks == 3);
    CHECK(smp::lock_stat_total(smp::LockStat::wait_hash, false) == buckets);
    // A post during a transfer cannot dispatch or defer the same byte again.
    mock::input_hook = [](uptr, usize) { smp::return_work[0].post(); };
    pipe_fd = pipes.value()[1];
    number = 1;
    calls = 0;
    pass();
    CHECK(calls == 1 && !t.syscall_pending && t.native_frame.registers[14] == 1);
    mock::input_hook = nullptr;
    pipe_fd = pipes.value()[0];
    CHECK(kernel.posix().activate(pid));
    CHECK(kernel.posix().read(pipe_fd, {&byte, 1}).value() == 1);
    CHECK(kernel.posix().read(pipe_fd, {&byte, 1}).status().code() == StatusCode::would_block);
    CHECK(kernel.posix().activate(0));
    release(kernel, pid);
    number = 228;
}

// CPU 0 ages a result page between its range check and the copy of a repeated
// call. The transfer is already committed, so the copy has to recover.
void aged_outputs()
{
    const auto pid = create(kernel);
    auto& t = kernel.scheduler().find(pid)->leader();
    auto* bytes = mock::memory.data() + info_address - hw::user_begin;
    CHECK(kernel.posix().activate(pid));
    const auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    const std::array data{std::byte{67}, std::byte{68}};
    CHECK(pipes && kernel.posix().write(pipes.value()[1], data).value() == data.size());
    CHECK(kernel.posix().activate(0));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    // The third read finds the pipe empty.
    pipe_fd = pipes.value()[0];
    number = 0;
    calls = 0;
    post = [] { mock::withdraw_output = calls == 2; };
    pass();
    std::printf(
        "aged read calls=%zu result=%lld byte=%u\n",
        calls,
        static_cast<long long>(t.native_frame.registers[14]),
        static_cast<unsigned>(bytes[0])
    );
    std::fflush(stdout);
    CHECK(calls >= 3 && bytes[0] == data[1] && t.native_frame.registers[14] == static_cast<u64>(-11));

    // A select writes the remaining time after its mask.
    CHECK(kernel.posix().activate(pid));
    pipe_fd = native::desktop_eventfd(kernel, pid, 1, false, true, false);
    CHECK(pipe_fd >= 0 && kernel.posix().activate(0));
    const u64 mask = u64{1} << pipe_fd, timeout[2]{0, 500'000};
    select_mask = info_address;
    std::memcpy(bytes, &mask, sizeof(mask));
    std::memcpy(bytes + 64, timeout, sizeof(timeout));
    number = 23;
    calls = captures = 0;
    mock::copy_clock_step = 10'000;
    post = []
    {
        std::memcpy(&seen_left.at(calls), mock::memory.data() + info_address + 72 - hw::user_begin, sizeof(u64));
        // The last call of the turn leaves through the ordinary path.
        mock::withdraw_output = calls == 4 ? 2 : 0;
    };
    pass();
    post = nullptr;
    mock::copy_clock_step = 0;
    std::printf(
        "aged select calls=%zu left=%llu before=%llu\n",
        calls,
        static_cast<unsigned long long>(seen_left[5]),
        static_cast<unsigned long long>(seen_left[4])
    );
    std::fflush(stdout);
    CHECK(calls == 8 && captures == 1 && t.native_frame.registers[14] == 1);
    CHECK(seen_left[5] && seen_left[5] < seen_left[4] && seen_left[4] < timeout[1]);
    release(kernel, pid);
    number = 228;
}

void mask_changes()
{
    const auto pid = create(kernel);
    auto& p = *kernel.scheduler().find(pid);
    auto& t = p.leader();
    action(kernel, pid, handler);
    number = 14;
    mask_how = 0;
    mask_out = info_address + 16;
    auto* input = mock::memory.data() + (info_address - hw::user_begin);
    const u64 block = (u64{1} << (sigchld - 1)) | (u64{1} << 8) | (u64{1} << 18);
    std::memcpy(input, &block, sizeof(block));
    calls = captures = 0;
    const auto outputs = mock::outputs;
    measure("mask-old", 8, true);
    u64 old{};
    std::memcpy(&old, input + 16, sizeof(old));
    CHECK(captures == 1 && mock::outputs - outputs == 8 && old == (u64{1} << (sigchld - 1)));
    CHECK(t.native_signal_mask.words[0] == old);
    CHECK(
        native::private_generate_signal(kernel, p, {{sigchld, 0, 1, 0}, pid, false})
        == native::JobSignalOutcome::accepted
    );
    // The pending signal stays blocked through an unrelated change.
    const u64 extra = 2;
    std::memcpy(input, &extra, sizeof(extra));
    calls = captures = 0;
    measure("mask-blocked", 8, true);
    CHECK(captures == 1 && t.native_signal_mask.contains(2));
    std::memcpy(input, &block, sizeof(block));
    mask_how = 1;
    calls = captures = 0;
    pass();
    CHECK(calls == 1 && captures == 1 && !t.native_signal_mask.contains(sigchld));
    mock::entry_trap = {hw::TrapKind::timer};
    pass();
    CHECK(mock::last_frame.pc == handler);
    release(kernel, pid);

    const auto other = create(kernel);
    auto& thread = kernel.scheduler().find(other)->leader();
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    mask_how = 0;
    mock::write_forbidden = mask_out;
    calls = 0;
    pass();
    CHECK(calls == 1 && thread.native_signal_mask.contains(sigchld));
    CHECK(static_cast<i64>(thread.native_frame.registers[14]) == -14);
    mock::write_forbidden = mask_out = 0;
    mask_how = 1;
    release(kernel, other);
    number = 228;
}

void self_signals()
{
    number = 62;
    for (bool corrupt : {false, true})
    {
        const auto pid = create(kernel);
        auto& p = *kernel.scheduler().find(pid);
        auto& t = p.leader();
        action(kernel, pid, handler, native::X86SignalDelivery::restart);
        t.native_frame.fp_state[160] = 0x58;
        bad_return = corrupt;
        calls = captures = services.unqueued_signals = services.pinned_signals = services.signal_scans = 0;
        const auto before = native::entry_stacks.accounting().activations;
        const auto outputs = mock::outputs;
        const auto expected = corrupt ? 2u : 8u;
        net_cost::counts = {};
        measure(corrupt ? "bad-sigreturn" : "signal-self", expected, true);
        CHECK(captures == 1 && !services.signal_scans && mock::outputs - outputs == expected);
        CHECK(native::entry_stacks.accounting().activations - before == 1);
        CHECK(net_cost::counts.signal_frames == expected - 1);
        CHECK(services.pinned_signals == expected / 2 && services.unqueued_signals == expected / 2);
        CHECK(kernel.scheduler().exit_pending(pid) == corrupt);
        if (!corrupt)
        {
            CHECK(!t.syscall_pending && !native::private_signal_maybe_pending(kernel, p, t));
            CHECK(!t.native_signal_mask.contains(sigchld) && t.native_frame.fp_state[160] == 0x58);
            CHECK(t.native_frame.registers[14] == 0x1234 && t.native_frame.pc == site + 2);
        }
        release(kernel, pid);
    }
    bad_return = false;
    number = 228;
}

void socket_admission()
{
    const auto pid = create(kernel);
    CHECK(kernel.posix().activate(pid));
    const auto& slot = kernel.scheduler().cpu_slot(0);
    auto& thread = *slot.thread;
    auto space = slot.process->resources().native_space;
    hw::UserFrame frame{};
    const hw::KernelEntryStackView view{};
    native::RepeatContext context{kernel, slot, space, frame, view, thread.entry_stack, pid, thread.tid, 0};
    auto& udp = kernel.native_udp();
    {
        const net::ServiceScope service;
        constexpr net::IpAddress host{127, 0, 0, 1};
        auto endpoint = udp.open();
        CHECK(endpoint && udp.bind(endpoint.value(), host, 8000) && udp.connect(endpoint.value(), host, 8000));
        auto file = kernel.posix().install_native_udp(endpoint.value(), false, false);
        CHECK(file);
        frame.registers[9] = file.value();
    }
    frame.registers[14] = 44;
    frame.registers[10] = info_address;
    frame.registers[11] = 1;
    const auto send = [&]
    { return context.repeat_socket(abi::linux_user::TcpCall::sendto, sched::invalid_description); };
    const auto copies = mock::copies;
    ++space.generation;
    CHECK(!send());
    --space.generation;
    CHECK(thread.wait_registration.arm(pid, thread.tid));
    CHECK(!send());
    CHECK(thread.wait_registration.cancel());
    frame.registers[5] = 1;
    CHECK(!send());
    frame.registers[5] = 0;
    mock::input_hook = [](uptr, usize) { CHECK(false); };
    CHECK(!send());
    mock::input_hook = nullptr;
    CHECK(mock::copies == copies && send() == 1 && mock::copies == copies + 1);
    CHECK(kernel.posix().activate(0));
    release(kernel, pid);
}

void network_turns(bool direct)
{
    auto& tcp = kernel.native_tcp();
    auto& udp = kernel.native_udp();
    HostedTcpStorage storage{tcp};
    auto& table = tcp.endpoints();
    auto& ops = kernel.native_tcp_operations();
    auto iss = [](net::tcp::Endpoint, net::tcp::Endpoint) { return Result<u32>{77}; };
    const auto pump = [&]
    {
        CHECK(table.loopback(tcp.now(), iss));
        CHECK(kernel.native_tcp_waits().notify_changed());
    };
    constexpr net::IpAddress address{127, 0, 0, 1};
    for (bool stream : {false, true})
    {
        for (usize count : {2u, 128u})
        {
            const auto pid = create(kernel);
            auto& process = *kernel.scheduler().find(pid);
            CHECK(kernel.posix().activate(pid));
            std::array<net::TcpStreamHandle, 126> peers{};
            std::array<u32, 14> extra{};
            const usize datagrams = stream ? 0 : count == 2 ? 2 : udp.socket_capacity;
            usize used{};
            {
                const net::ServiceScope service;
                // Put the measured pair last. UDP has 16 slots in this SDK.
                for (usize i = 2; i < datagrams; ++i)
                {
                    auto handle = udp.open();
                    CHECK(handle && udp.bind(handle.value(), address, static_cast<u16>(8000 + i)));
                    extra[i - 2] = handle.value();
                }
                if (count > 2)
                {
                    auto listener = tcp.open(net::Family::ipv4, 42);
                    CHECK(listener && tcp.bind(listener.value(), {address, 8300}) && tcp.listen(listener.value(), 1));
                    while (used < count - (stream ? 2 : datagrams))
                    {
                        auto client = tcp.open(net::Family::ipv4, 43);
                        CHECK(client && tcp.bind(client.value(), {address, static_cast<u16>(8500 + used)}));
                        CHECK(tcp.connect(client.value(), {address, 8300}, 42, tcp.now()));
                        pump();
                        auto server = tcp.accept(listener.value());
                        CHECK(server);
                        peers[used++] = client.value();
                        peers[used++] = server.value();
                    }
                    CHECK(tcp.close(listener.value()));
                }
                if (stream)
                {
                    const auto listener = ops.open(pid);
                    const auto sender = ops.open(pid);
                    CHECK(listener && sender);
                    const auto ep = native::desktop_epoll_create(kernel, pid, false);
                    CHECK(ep >= 0 && native::desktop_epoll_control(kernel, pid, ep, 1, listener.value(), 1, 1) == 0);
                    const auto scan = [&]
                    {
                        sched::EpollSnapshot entries;
                        sched::EpollCursor cursor{.delivery = true};
                        const auto id = process.fd_table().entry(ep)->description;
                        CHECK(kernel.scheduler().epoll_registrations(id, entries, &cursor).value() == 1);
                        return entries.ticket(0).scan;
                    };
                    CHECK(scan());
                    CHECK(ops.bind(pid, listener.value(), {address, 8000}) && ops.listen(pid, listener.value(), 1));
                    CHECK(!scan() && kernel.posix().close(ep));
                    CHECK(ops.bind(pid, sender.value(), {address, 8001}));
                    CHECK(ops.connect(pid, sender.value(), {address, 8000}, 11, tcp.now()));
                    pump();
                    auto accepted = ops.accept(pid, listener.value());
                    CHECK(accepted && kernel.posix().close(listener.value()));
                    sockets = {sender.value(), accepted.value()};
                }
                else
                {
                    for (usize i = 0; i < 2; ++i)
                    {
                        const auto socket = udp.open();
                        CHECK(socket && udp.bind(socket.value(), address, 8000 + i));
                        CHECK(udp.connect(socket.value(), address, 8001 - i));
                        auto fd = kernel.posix().install_native_udp(socket.value(), false, false);
                        CHECK(fd);
                        sockets[i] = fd.value();
                    }
                }
                CHECK(tcp.active_streams() + udp.active_sockets() == count);
                CHECK(native::notify_udp_receives(kernel));
                pump();
            }
            i32 watch = -1;
            if (direct && count == 2)
            {
                watch = native::desktop_epoll_create(kernel, pid, false);
                CHECK(watch >= 0 && native::desktop_epoll_control(kernel, pid, watch, 1, sockets[1], 1, 42) == 0);
                const auto id = process.fd_table().entry(watch)->description;
                sched::EpollSnapshot entries;
                sched::EpollCursor cursor{.delivery = true};
                CHECK(
                    kernel.scheduler().epoll_registrations(id, entries, &cursor).value() == 1 && !entries.ticket(0).scan
                );
                kernel.scheduler().epoll_finish(id, entries.ticket(0), entries[0].edge, false, false, 0);
            }
            CHECK(kernel.posix().activate(0));
            CHECK(kernel.network_deadline() == ~u64{0});
            std::memset(mock::memory.data() + 512, 0x5b, 64);
            std::memset(mock::memory.data() + 576, 0, 64);
            mock::entry_trap = {hw::TrapKind::syscall, 256};
            number = 44;
            calls = captures = 0;
            cost = 2 * quantum;
            const auto locks = []
            {
                u64 total{};
                for (usize i = 0; i < smp::lock_stat_count; ++i)
                {
                    total += smp::lock_stat_total(static_cast<smp::LockStat>(i), false);
                }
                return total;
            };
            const auto acquired = locks();
            const auto gate = smp::lock_stat_total(smp::LockStat::net_stack, false);
            const auto before = native::entry_stacks.accounting().activations;
            net_cost::counts = {};
            measure(stream ? "tcp64" : "udp64", 4, direct);
            const auto stats = net_cost::counts;
            const auto total = locks() - acquired;
            const auto network = smp::lock_stat_total(smp::LockStat::net_stack, false) - gate;
            std::printf(
                "%s sockets=%zu units=2 validations=%lu frames=%lu scans=%lu locks=%llu network=%llu cleared=%lu "
                "arms=%lu pairs=%lu\n",
                stream ? "segments" : "datagrams",
                count,
                stats.validations,
                stats.comparisons,
                stats.scans,
                static_cast<unsigned long long>(total),
                static_cast<unsigned long long>(network),
                stats.cleared,
                stats.arms,
                stats.pairs
            );
            std::fflush(stdout);
            CHECK(calls == 4 && captures == (direct ? 1u : 4u) && process.leader().native_frame.registers[14] == 64);
            CHECK(!std::memcmp(mock::memory.data() + 512, mock::memory.data() + 576, 64));
            CHECK(native::entry_stacks.accounting().activations - before == (direct ? 1 : 4));
            CHECK(stats.validations == captures && stats.comparisons == captures && stats.scans == (stream ? 0u : 2u));
            CHECK(stats.owner_checks == (direct ? 1u : 0u));
            CHECK((stream ? stats.local_tcp : stats.local_udp) == (direct ? 3u : 0u));
            CHECK(!stats.cleared && !stats.arms && stats.pairs == (stream ? 2u : 0u));
            CHECK(network <= (direct ? 12u : 21u) && total <= (watch >= 0 ? 46u : direct ? 41u : 119u));
            if (watch >= 0)
            {
                const auto id = process.fd_table().entry(watch)->description;
                sched::EpollSnapshot entries;
                sched::EpollCursor cursor{.delivery = true};
                CHECK(kernel.scheduler().epoll_registrations(id, entries, &cursor).value() == 1);
                CHECK(!entries.ticket(0).scan && entries[0].edge);
                // Match the guest's explicit UDP destination and TCP write, then poll and recvfrom.
                const u8 destination[16]{2, 0, 0x1f, 0x41, 127, 0, 0, 1};
                const i32 pollfd[2]{sockets[1], 1};
                auto* data = mock::memory.data() + (info_address - hw::user_begin);
                std::memcpy(data + 128, destination, sizeof(destination));
                std::memcpy(data + 160, pollfd, sizeof(pollfd));
                std::memset(data + 64, 0, 64);
                benchmark_round = true;
                stream_write = stream;
                calls = captures = 0;
                net_cost::counts = {};
                const auto previous = process.leader().io.read();
                measure(stream ? "write-poll-recv" : "sendto-poll-recv", 4, true);
                const auto accounted = process.leader().io.read();
                CHECK(accounted.syscw == previous.syscw + stream && accounted.wchar == previous.wchar + 64 * stream);
                CHECK(accounted.syscr == previous.syscr);
                benchmark_round = false;
                CHECK(captures == 1 && net_cost::counts.owner_checks == 1);
                CHECK((stream ? net_cost::counts.local_tcp : net_cost::counts.local_udp) == 2);
                CHECK(data[166] == std::byte{1} && !std::memcmp(data, data + 64, 64));
            }
            CHECK(kernel.network_deadline() == ~u64{0});
            release(kernel, pid);
            {
                const net::ServiceScope service;
                for (usize i = 0; i < used; ++i)
                {
                    CHECK(tcp.close(peers[i]));
                }
                for (auto socket : extra)
                {
                    if (socket)
                    {
                        CHECK(udp.close(socket));
                    }
                }
                for (usize i = 0; table.pools().connections && i < 16; ++i)
                {
                    pump();
                }
                CHECK(!table.pools().connections && !tcp.active_streams() && !udp.active_sockets());
                CHECK(native::notify_udp_receives(kernel));
            }
            number = 228;
            cost = quantum;
            calls = 0;
        }
    }
}

void dirty_turns()
{
    const auto pid = create(kernel);
    auto& r = kernel.scheduler().find(pid)->resources();
    auto& pages = r.native_pages;
    const auto charged = native::page_pool.charged();
    // Model the two owners after fork with the parent asleep in wait.
    std::array<memory::PhysicalFrame, 16> parent;
    for (usize i = 0; i < parent.size(); ++i)
    {
        CHECK(native::allocate(pages, hw::user_begin + (i + 1) * hw::page_size, 3));
        parent[i] = *pages.frame(i + 1);
        native::settle_access(pages[i + 1], 3, false);
    }
    CHECK(native::page_pool.fork_private(parent).value() == parent.size());
    CHECK(native::page_memory_map(pages, r.memory));
    const auto faults = native::entry_total(&native::EntryCpu::faults);
    const auto copies = native::copy_on_write_stats.copied.load();
    const auto before = r.mm.translation_sequence.load();
    mock::entry_trap = {hw::TrapKind::page_fault, 14, 7, pages[1].virtual_address};
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&)
    {
        return_point(Point::hardware);
        mock::now += cost;
        const auto& live = kernel.scheduler().cpu_slot(0).process->resources().native_pages;
        if (calls)
        {
            CHECK(live[calls].flags == 3 && !live[calls].copy_on_write);
        }
        CHECK(++calls <= 16 && live[calls].flags == 1 && live[calls].copy_on_write);
        mock::entry_trap.fault_address += hw::page_size;
    };
    calls = captures = 0;
    cost = quantum / 2;
    measure("fork-dirty16-faults", 16, true);
    cost = quantum;
    CHECK(captures == 1 && calls == 16 && native::entry_total(&native::EntryCpu::faults) == faults + 16);
    CHECK(native::copy_on_write_stats.copied.load() == copies + 16 && r.mm.translation_sequence.load() == before + 16);
    for (usize i = 0; i < parent.size(); ++i)
    {
        CHECK(pages[i + 1].flags == 3 && pages[i + 1].physical_address != parent[i].address);
        CHECK(native::page_pool.reference_count(parent[i].address) == 1);
        CHECK(native::page_pool.release_reference(parent[i]));
    }
    CHECK(native::page_pool.charged() == charged + 16);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    mock::owned_hook = trap;
    release(kernel, pid);
}

void stack_turns()
{
    const auto pid = create(kernel);
    auto& resources = kernel.scheduler().find(pid)->resources();
    CHECK(native::page_memory_map(resources.native_pages, resources.memory));
    const auto charged = native::page_pool.charged();
    const auto faults = native::entry_total(&native::EntryCpu::faults);
    static uptr base;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame& f, const hw::KernelEntryStackView&)
    {
        return_point(Point::hardware);
        mock::now += cost;
        auto& pages = kernel.scheduler().cpu_slot(0).process->resources().native_pages;
        constexpr auto page = hw::page_size;
        switch (calls++ % 4)
        {
            case 0:
                CHECK(pages.size() == 1 && (calls == 1 || !f.registers[14]));
                f.registers[14] = 9;
                f.registers[9] = f.registers[11] = f.registers[6] = 0;
                f.registers[10] = 35 * page;
                f.registers[5] = 0x22;
                f.registers[7] = ~uptr{};
                break;
            case 1:
                base = f.registers[14];
                CHECK(pages.size() == 36 && pages[1].virtual_address == base);
                f.registers[14] = 10;
                f.registers[9] = base + 2 * page;
                f.registers[10] = 33 * page;
                f.registers[11] = 3;
                mock::entry_trap = {hw::TrapKind::page_fault, 14, 6, base + 35 * page - 8};
                break;
            case 2:
                CHECK(!f.registers[14] && pages[2].deferred == hw::PageMapping::demand_zero);
                CHECK(pages[35].deferred == (hw::PageMapping::demand_zero | 3));
                mock::entry_trap = {hw::TrapKind::syscall, 256};
                break;
            case 3:
                CHECK(pages[34].reservation() && pages[35].flags == 3 && pages[35].physical_address);
                f.registers[14] = 11;
                f.registers[9] = base;
                f.registers[10] = 35 * page;
                break;
        }
    };
    calls = captures = 0;
    measure("stack-map-protect-touch-unmap", 8, true);
    CHECK(captures == 1 && calls == 8 && resources.native_pages.size() == 1);
    CHECK(native::page_pool.charged() == charged && native::entry_total(&native::EntryCpu::faults) == faults + 2);
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame& f, const hw::KernelEntryStackView&)
    {
        return_point(Point::hardware);
        mock::now += cost;
        auto& pages = kernel.scheduler().cpu_slot(0).process->resources().native_pages;
        f.registers[10] = 16 * hw::page_size;
        if (++calls % 2)
        {
            CHECK(pages.size() == 1 && (calls == 1 || !f.registers[14]));
            f.registers[14] = 9;
            f.registers[9] = f.registers[6] = 0;
            f.registers[11] = 3;
            f.registers[5] = 0x22;
            f.registers[7] = ~uptr{};
        }
        else
        {
            CHECK(pages.size() == 17 && pages[1].reservation() && pages[16].reservation());
            CHECK(pages[1].virtual_address == f.registers[14]);
            f.registers[9] = f.registers[14];
            f.registers[14] = 11;
        }
    };
    calls = captures = 0;
    measure("map-unmap16", 8, true);
    CHECK(captures == 1 && calls == 8 && resources.native_pages.size() == 1);
    CHECK(native::page_pool.charged() == charged && native::entry_total(&native::EntryCpu::faults) == faults + 2);
    // A refused backend edit must expose the errno once and refund the
    // promises without publishing a range or advancing its generation.
    const auto generation = resources.mm.translation_sequence.load();
    mock::fail_update = true;
    calls = captures = 0;
    measure("map-refused", 1, true);
    mock::fail_update = false;
    CHECK(captures == 1 && calls == 1 && resources.native_pages.size() == 1);
    CHECK(static_cast<i64>(kernel.scheduler().find(pid)->leader().native_frame.registers[14]) == -12);
    CHECK(native::page_pool.charged() == charged && resources.mm.translation_sequence.load() == generation);
    mock::owned_hook = trap;
    release(kernel, pid);
}

void page_transfers()
{
    const auto pid = create(kernel);
    auto& scheduler = kernel.scheduler();
    auto& process = *scheduler.find(pid);
    auto& thread = process.leader();
    CHECK(kernel.posix().activate(pid));
    CHECK(native::shared_files.bind(native::page_pool));
    CHECK(scheduler.set_shared_memory_files(native::shared_files));
    CHECK(kernel.vfs().mount_shm(native::shared_files.storage()));
    const auto fd = kernel.posix().open("/page-cost", posix::o_CREAT | posix::o_RDWR, 0600);
    CHECK(fd && fd.value() == 3);
    auto* entry = scheduler.open_description(process.fd_table().entry(fd.value())->description);
    CHECK(entry && kernel.vfs().shm_file(entry->node));
    const auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipes && kernel.posix().activate(0));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto saved = mock::memory;
    for (usize i = 0; i < hw::page_size; ++i)
    {
        mock::memory[i] = std::byte(i * 17 + 5);
    }
    std::memset(mock::memory.data() + hw::page_size, 0, hw::page_size);
    const auto before = thread.io.read();
    sockets = pipes.value();
    pipe_bytes = hw::page_size;
    pipe_round = true;
    number = 1;
    calls = captures = 0;
    measure("pipe4k", 8, true);
    CHECK(captures == 1 && thread.native_frame.registers[14] == pipe_bytes);
    CHECK(!std::memcmp(mock::memory.data(), mock::memory.data() + hw::page_size, pipe_bytes));
    const auto pipes_done = thread.io.read();
    CHECK(pipes_done.rchar == before.rchar + 4 * hw::page_size && pipes_done.wchar == before.wchar + 4 * hw::page_size);
    // Exhausting the scratch pool must fall back before committing anything.
    for (auto& slot : native::transfer_buffers)
    {
        CHECK(!slot.busy.test_and_set());
    }
    std::memset(mock::memory.data() + hw::page_size, 0, hw::page_size);
    calls = captures = 0;
    measure("pipe4k-busy", 8, true);
    CHECK(captures == 8 && thread.native_frame.registers[14] == pipe_bytes);
    CHECK(!std::memcmp(mock::memory.data(), mock::memory.data() + hw::page_size, pipe_bytes));
    for (auto& slot : native::transfer_buffers)
    {
        slot.busy.clear();
    }
    pipe_bytes = 1;
    pipe_round = false;
    const auto after = thread.io.read();
    CHECK(after.rchar == before.rchar + 8 * hw::page_size && after.wchar == before.wchar + 8 * hw::page_size);

    auto* bytes = mock::memory.data() + info_address - hw::user_begin;
    std::array<std::byte, hw::page_size> expected;
    std::memcpy(expected.data(), bytes, expected.size());
    number = 18;
    calls = captures = services.ram_writes = 0;
    measure("pwrite4k", 8, true);
    CHECK(captures == 1 && services.ram_writes == 7 && thread.native_frame.registers[14] == expected.size());
    std::memset(bytes, 0, expected.size());
    number = 17;
    calls = captures = services.ram_reads = 0;
    measure("pread4k-backed", 8, true);
    CHECK(captures == 1 && services.ram_reads == 7 && thread.native_frame.registers[14] == expected.size());
    CHECK(!std::memcmp(bytes, expected.data(), expected.size()));
    const auto io = thread.io.read();
    CHECK(io.syscr == after.syscr + 8 && io.syscw == after.syscw + 8);
    CHECK(io.rchar == after.rchar + 8 * expected.size() && io.wchar == after.wchar + 8 * expected.size());
    CHECK(!native::file_io::owners && !native::file_io::requests[process.thread_index(thread)].caller.tid);
    // Four locked file lookups interleaved with three pinned unmaps
    // and the final captured unmap. Observe the stores through pread.
    auto& r = process.resources();
    CHECK(native::page_memory_map(r.native_pages, r.memory));
    const auto charged = native::page_pool.charged();
    mock::owned_hook = [](hw::AddressSpace&, hw::UserFrame& f, const hw::KernelEntryStackView&)
    {
        return_point(Point::hardware);
        mock::now += cost;
        auto& pages = kernel.scheduler().cpu_slot(0).process->resources().native_pages;
        f.pc = site + 2;
        f.registers[10] = hw::page_size;
        if (++calls % 2)
        {
            CHECK(pages.size() == 1 && (calls == 1 || !f.registers[14]));
            f.registers[14] = 9;
            f.registers[9] = f.registers[6] = 0;
            f.registers[11] = 3;
            f.registers[5] = 1;
            f.registers[7] = 3;
        }
        else
        {
            CHECK(pages.size() == 2);
            const auto& page = pages[1];
            CHECK(page.virtual_address == f.registers[14] && page.flags == 3 && page.shm && page.physical_address);
            ++reinterpret_cast<u8*>(page.physical_address)[hw::page_size - 1];
            f.registers[9] = page.virtual_address;
            f.registers[14] = 11;
        }
    };
    calls = captures = services.mapping_pins = 0;
    measure("file-map-touch", 8, true);
    CHECK(captures == 5 && calls == 8 && services.mapping_pins == 4);
    CHECK(r.native_pages.size() == 1 && native::page_pool.charged() == charged);
    expected.back() = std::byte(std::to_integer<u8>(expected.back()) + 4);
    mock::owned_hook = trap;
    // A fault in the second leaf preserves the original tail and file position.
    constexpr auto prefix = hw::page_size - info_address % hw::page_size;
    mock::forbidden = info_address + prefix;
    std::memset(bytes, 0x55, expected.size());
    number = 18;
    calls = captures = 0;
    measure("pwrite4k-short", 8, true);
    CHECK(captures == 1 && thread.native_frame.registers[14] == prefix);
    mock::forbidden = 0;
    std::memset(expected.data(), 0x55, prefix);
    CHECK(kernel.posix().activate(pid));
    CHECK(kernel.posix().seek(fd.value(), 0, posix::SeekWhence::current).value() == 0);
    std::array<std::byte, hw::page_size> actual;
    CHECK(kernel.posix().pread(fd.value(), actual, 0).value() == actual.size() && actual == expected);
    CHECK(kernel.posix().unlink("/page-cost") && kernel.posix().activate(0));
    mock::memory = saved;
    release(kernel, pid);
    number = 228;
}

void polling_costs()
{
    const auto pid = create(kernel);
    auto& s = kernel.scheduler();
    auto& p = *s.find(pid);
    auto& t = p.leader();
    CHECK(kernel.posix().activate(pid));
    constexpr char path[] = "/cost-file";
    const auto held = kernel.posix().open(path, posix::o_CREAT | posix::o_RDWR, 0600);
    CHECK(held && held.value() == 3);
    std::array<std::byte, hw::page_size> page{};
    page.front() = std::byte{42};
    page.back() = std::byte{99};
    const auto written = kernel.posix().write(held.value(), page);
    CHECK(written && written.value() == page.size() && kernel.posix().activate(0));
    auto* bytes = mock::memory.data() + info_address - hw::user_begin;
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    number = 17;
    calls = captures = services.ram_reads = 0;
    const auto requests = native::file_request_count();
    const auto previous = t.io.read();
    measure("pread4k", 8, true);
    const auto accounted = t.io.read();
    CHECK(accounted.syscr == previous.syscr + 8 && accounted.rchar == previous.rchar + 8 * page.size());
    CHECK(captures == 1 && services.ram_reads == 7 && t.native_frame.registers[14] == page.size());
    CHECK(native::file_request_count() == requests && !std::memcmp(bytes, page.data(), page.size()));
    CHECK(!native::file_io::owners && !native::file_io::requests[p.thread_index(t)].caller.tid);
    std::memcpy(bytes, path, sizeof(path));
    number = 262;
    calls = captures = services.paths = services.path_words = 0;
    measure("stat", 8, true);
    CHECK(!t.native_frame.registers[14] && captures == 8 && services.paths == 8 && services.path_words == 8);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    number = 257;
    calls = captures = 0;
    const auto pages_before = smp::lock_stat_total(smp::LockStat::page_pool, false);
    measure("open-close", 8, true);
    CHECK(!t.native_frame.registers[14] && captures == 5 && !t.syscall_pending);
    CHECK(services.paths == 12 && services.path_words == 12);
    CHECK(smp::lock_stat_total(smp::LockStat::page_pool, false) == pages_before);
    CHECK(kernel.posix().activate(pid) && kernel.posix().close(held.value()));
    auto pipe = kernel.posix().pipe(posix::o_NONBLOCK);
    const auto epfd = native::desktop_epoll_create(kernel, pid, false);
    CHECK(pipe && epfd >= 0 && kernel.posix().activate(0));
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    const auto ep = p.fd_table().entry(epfd)->description;
    const auto reader = p.fd_table().entry(pipe.value()[0])->description;
    const auto writer = p.fd_table().entry(pipe.value()[1])->description;
    const auto run = [&](const char* name, usize size, usize visits, u64 result, usize entries = 1)
    {
        calls = captures = services.descriptions = 0;
        const auto allocations = native::poll_objects.accounting().allocations;
        const auto ofd = smp::lock_stat_total(smp::LockStat::ofd_table, false);
        const auto locks = smp::bkl_cpus[0].acquired.load();
        const auto pages = smp::lock_stat_total(smp::LockStat::page_pool, false);
        measure(name, 8, true);
        const auto delta = smp::lock_stat_total(smp::LockStat::ofd_table, false) - ofd;
        const auto pool = smp::lock_stat_total(smp::LockStat::page_pool, false) - pages;
        std::printf(
            "set=%zu captures=%zu visits=%u ofd=%llu pool=%llu\n",
            size,
            captures,
            services.descriptions,
            static_cast<unsigned long long>(delta),
            static_cast<unsigned long long>(pool)
        );
        std::fflush(stdout);
        CHECK(t.native_frame.registers[14] == result && !t.syscall_pending);
        CHECK(captures == entries && services.descriptions == visits);
        CHECK(native::poll_objects.accounting().allocations == allocations);
        return std::array<u64, 3>{delta, pool, smp::bkl_cpus[0].acquired.load() - locks};
    };
    const ok_pollfd poll{pipe.value()[0], OK_POLLIN, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, &poll, sizeof(poll));
    number = 7;
    run("poll1", 1, 8, 0);
    std::memset(bytes + 64, 0, 16);
    number = 271;
    run("ppoll-idle", 1, 8, 0);
    CHECK(kernel.posix().activate(pid));
    const auto set = native::desktop_epoll_create(kernel, pid, false);
    i32 last{};
    for (int i = 0; i < 16; ++i)
    {
        last = native::desktop_eventfd(kernel, pid, i == 15, false, true, false);
        CHECK(last >= 0 && native::desktop_epoll_control(kernel, pid, set, 1, last, 1, i) == 0);
    }
    CHECK(kernel.posix().activate(0));
    const ok_pollfd counter{last, OK_POLLIN, 0};
    std::memcpy(bytes, &counter, sizeof(counter));
    number = 7;
    poll_timeout = -1;
    const auto slots = smp::lock_stat_total(smp::LockStat::files, false);
    const auto direct = run("poll-eventfd", 1, 8, 1);
    const auto files = smp::lock_stat_total(smp::LockStat::files, false) - slots;
    CHECK(direct[0] < 8 && files < 8 && !direct[1]);
    std::printf("poll-eventfd files=%llu\n", static_cast<unsigned long long>(files));
    number = 271;
    CHECK(run("ppoll-ready", 1, 8, 1)[0] < 8);
    const auto event = p.fd_table().entry(last)->description;
    CHECK(s.eventfd_read(event, false).value() == 1);
    CHECK(run("ppoll-eventfd-idle", 1, 8, 0)[0] < 8);
    CHECK(s.eventfd_write(event, sched::eventfd_counter_max, false));
    const ok_pollfd output{last, OK_POLLOUT, 0};
    std::memcpy(bytes, &output, sizeof(output));
    CHECK(run("ppoll-eventfd-full", 1, 8, 0)[0] < 8);
    CHECK(s.eventfd_read(event, false).value() == sched::eventfd_counter_max);
    CHECK(run("ppoll-eventfd-space", 1, 8, 1)[0] < 8);
    CHECK(s.eventfd_write(event, 1, false));
    pipe_fd = last;
    const u64 bits = u64{1} << last;
    std::memcpy(bytes, &bits, sizeof(bits));
    number = 23;
    select_mask = info_address;
    run("select-ready", 1, 8, 1);
    // A result over two pages could stop half way: the restartable path takes it.
    select_mask = (info_address / hw::page_size + 1) * hw::page_size - 4;
    std::memcpy(mock::memory.data() + select_mask - hw::user_begin, &bits, sizeof(bits));
    run("select-two-pages", 1, 8, 1, 8);
    select_mask = info_address;
    number = 270;
    run("pselect-ready", 1, 8, 1);
    number = 232;
    pipe_fd = set;
    const auto counters = run("epoll16", 16, 8, 1);
    CHECK(counters[0] <= 32 && !counters[1]);
    u64 data{};
    std::memcpy(&data, bytes + 4, 8);
    CHECK(data == 15);
    number = 281;
    run("epoll-pwait", 16, 8, 1);
    poll_timeout = 0;
    number = 232;
    pipe_fd = static_cast<i32>(epfd);
    std::array<u64, 3> idle{}, ready{};
    i32 registered{};
    // Distinct dup keys keep the test independent of the pipe and fd quotas.
    for (i32 size : {16, 64, 1024})
    {
        while (registered < size)
        {
            CHECK(s.epoll_control(ep, 1, reader, registered, 1, registered));
            ++registered;
        }
        auto quiet = run("epoll-idle", size, 0, 0);
        CHECK(s.epoll_control(ep, 2, reader, 0, 0, 0));
        CHECK(s.epoll_control(ep, 1, writer, 0, 4, 42));
        auto busy = run("epoll-ready", size, 8, 1);
        CHECK(s.epoll_control(ep, 2, writer, 0, 0, 0));
        CHECK(s.epoll_control(ep, 1, reader, 0, 1, 0));
        if (size == 16)
        {
            idle = quiet;
            ready = busy;
        }
        CHECK(quiet == idle && busy == ready);
    }
    release(kernel, pid);
    calls = captures = 0;
    number = 228;
}

// Interleave a remote sender with every handoff of a sleep ticket. Only
// the resumed owner may dequeue, and an obsolete ticket must stay dead.
void signal_handoffs()
{
    auto& s = kernel.scheduler();
    for (bool directed : {false, true})
    {
        for (unsigned cut = 0; cut <= 4; ++cut)
        {
            const auto pid = create(kernel);
            action(kernel, pid, handler);
            auto& p = *s.find(pid);
            auto& t = p.leader();
            const auto send = [&](unsigned pos)
            {
                if (cut != pos)
                {
                    return;
                }
                const smp::ScopedHostedCpu remote{1};
                CHECK(
                    native::private_generate_signal(kernel, p, {{sigchld, directed ? -6 : 0, 1, 0}, pid, directed})
                    == native::JobSignalOutcome::accepted
                );
            };
            send(0);
            activate(kernel, pid, pid);
            t.native_frame.registers[14] = 35;
            t.syscall_pending = true;
            native::signal_return[0] = false;
            send(1);
            CHECK(native::signal_return[0] == (cut == 1));
            bool complete = true;
            CHECK(native::begin_sleep(kernel, pid, mock::now, {1, 0}, false, complete) && !complete);
            const auto ticket = t.wait_registration.ticket();
            send(2);
            {
                native::StepLock lock;
                native::settle_park(kernel, lock, 0);
            }
            send(3);
            s.put_prev(0);
            send(4);
            CHECK(t.probe && t.queued_cpu != sched::no_cpu && s.wait_pending(ticket));
            CHECK(!native::audit_signal_probes(kernel));
            mock::entry_trap = {hw::TrapKind::timer};
            pass();
            CHECK(mock::last_frame.pc == handler && !t.syscall_pending && !s.wait_pending(ticket));
            CHECK(!s.probe_wait(ticket) && !native::private_signal_maybe_pending(kernel, p, t));
            release(kernel, pid);
        }
    }
}

void secondary()
{
    auto& s = kernel.scheduler();
    CHECK(s.configure_cpus(2) && s.set_online_cpus(3));
    signal_handoffs();
    const auto pid = create(kernel);
    CHECK(s.set_cpu_affinity(pid, 2));
    native::secondary_admission = true;
    {
        const smp::ScopedHostedCpu other{1};
        mock::entry_trap = {hw::TrapKind::syscall, 256};
        for (const auto n : {102, 228, 202})
        {
            calls = captures = 0;
            number = n;
            smp::return_work[1].begin();
            const auto before = native::entry_stacks.accounting().activations;
            const auto picks = s.cpu_slot(1).times.read().dispatches;
            CHECK(ok_smp_secondary_step(1));
            CHECK(calls == 8 && captures == (n == 102 ? 8 : 1));
            CHECK(native::entry_stacks.accounting().activations == before + 1);
            CHECK(!native::entry_stacks.active_on(1) && s.cpu_slot(1).times.read().dispatches == picks + 1);
        }
        post = [] { smp::return_work[1].post(); };
        calls = 0;
        smp::return_work[1].begin();
        CHECK(ok_smp_secondary_step(1) && calls == 1);
        post = nullptr;
        auto& p = *s.find(pid);
        auto& action = *native::private_signal_table(kernel, pid)->find(28);
        action.handler = handler;
        action.flags = 0x04000004;
        action.restorer = handler + 4;
        for (bool remote : {false, true})
        {
            frame(p.leader());
            p.leader().native_signal_mask = {};
            number = 102;
            calls = 0;
            post = remote ? +[] {
                auto& s = kernel.scheduler();
                const auto pid = s.cpu_slot(1).pid;
                const smp::ScopedHostedCpu other{0};
                CHECK(native::send_kernel_process_signal(kernel, pid, OK_SIGWINCH) == native::KernelSignalSend::sent);
            } : +[] {
                auto& s = kernel.scheduler();
                const sched::TtyLock::Guard hold(s.tty_lock());
                CHECK(s.terminal_storage(1).owe(s.cpu_slot(1).pid, tty::TerminalSignal::winch, false));
            };
            mock::entry_trap = {hw::TrapKind::syscall, 256};
            smp::return_work[1].begin();
            CHECK(ok_smp_secondary_step(1) && calls == 1);
            post = nullptr;
            CHECK(!sched::terminal_outbox_pending && native::private_signal_maybe_pending(kernel, p, p.leader()));
            mock::entry_trap = {hw::TrapKind::timer};
            smp::return_work[1].begin();
            CHECK(ok_smp_secondary_step(1) && mock::last_frame.pc == handler && mock::last_frame.registers[9] == 28);
            CHECK(!native::private_signal_maybe_pending(kernel, p, p.leader()));
        }
    }
    // A session leader resizes its controlling PTY, then closes the
    // last master. No intervening user trap may see the old disposition.
    auto pair = s.prepare_pty_pair(pid);
    CHECK(pair && pair.value().validate());
    const auto fds = pair.value().descriptors();
    pair.value().publish_checked();
    auto& process = *s.find(pid);
    auto subject = s.terminal_subject(process.fd_table().entry(fds[1])->description);
    CHECK(subject && s.acquire_terminal(subject.value().terminal, process, true, sched::AcquireMode::ioctl));
    {
        const smp::ScopedHostedCpu other{1};
        frame(process.leader());
        process.leader().native_signal_mask = {};
        const u16 size[4]{52, 121, 0, 0};
        std::memcpy(mock::memory.data() + info_address - hw::user_begin, size, sizeof(size));
        pipe_fd = fds[1];
        number = 16;
        calls = 0;
        mock::entry_trap = {hw::TrapKind::syscall, 256};
        smp::return_work[1].begin();
        CHECK(ok_smp_secondary_step(1) && calls == 1 && process.leader().native_frame.registers[14] == 0);
        mock::entry_trap = {hw::TrapKind::timer};
        smp::return_work[1].begin();
        CHECK(ok_smp_secondary_step(1) && mock::last_frame.pc == handler && mock::last_frame.registers[9] == 28);
        pipe_fd = fds[0];
        number = 3;
        calls = 0;
        mock::entry_trap = {hw::TrapKind::syscall, 256};
        smp::return_work[1].begin();
        CHECK(ok_smp_secondary_step(1) && calls == 1 && process.leader().native_frame.registers[14] == 0);
        const auto entries = mock::entries;
        smp::return_work[1].begin();
        static_cast<void>(ok_smp_secondary_step(1));
        CHECK(mock::entries == entries && process.wait_status() == OK_SIGHUP && process.departed());
    }
    native::secondary_admission = false;
    release(kernel, pid);
    CHECK(!smp::lock_violation_count(1));
}

// CPU 0 alone retries an owed signal. The wait that held it off ends on CPU 1,
// which has to wake CPU 0, but only for the end of a wait.
void owed_signal()
{
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    CHECK(s.set_cpu_affinity(pid, 2));
    action(kernel, pid, handler);
    auto& t = s.find(pid)->leader();
    native::secondary_admission = true;
    const smp::ScopedHostedCpu other{1};
    CHECK(s.pick(1)->ref.pid == pid && s.resume_current(1));
    const auto ticket = s.register_current_wait(sched::ThreadWaitReason::vfs_operation, 0);
    CHECK(ticket);
    t.syscall_pending = true;
    s.settle_park(1, sched::WaitClass::none, false);
    s.put_prev(1);
    const auto owed = [&] { return native::jobctl_owed[*s.slot_of(pid)].bits != 0; };
    const auto retry = [&]
    {
        const smp::ScopedHostedCpu self{0};
        smp::bkl_lock();
        smp::return_work[0].begin();
        CHECK(!native::private_jobctl_service(kernel));
        smp::bkl_unlock();
    };
    CHECK(native::send_kernel_process_signal(kernel, pid, OK_SIGCHLD) == native::KernelSignalSend::owed);
    CHECK(smp::return_work[0].pending());
    retry();
    CHECK(owed() && !smp::return_work[0].pending());
    CHECK(s.complete_wait(ticket.value(), sched::WaitCompletion::ready));
    CHECK(!smp::return_work[0].pending());
    number = 39;
    calls = 0;
    mock::entry_trap = {hw::TrapKind::timer};
    CHECK(ok_smp_secondary_step(1));
    std::printf("owed signal wakes_cpu0=%d\n", smp::return_work[0].pending());
    std::fflush(stdout);
    CHECK(smp::return_work[0].pending());
    retry();
    CHECK(!owed());
    native::secondary_admission = false;
    release(kernel, pid);
    number = 228;
}

void bounds()
{
    auto& s = kernel.scheduler();
    const auto pid = create(kernel);
    auto& p = *s.find(pid);
    const auto expect_entries = [](usize count)
    {
        calls = 0;
        const auto before = mock::entries;
        pass();
        CHECK(mock::entries == before + count);
    };
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    // begin() consumes the original wake, but one member still needs dispatch.
    const auto fd = s.create_job(pid, false).value();
    auto control = s.pin_descriptor(p.resources(), fd, true);
    std::array<sched::ProcessId, sched::job_signal_budget + 1> members{};
    for (auto& member : members)
    {
        member = s.fork_process(pid, false).value();
        CHECK(s.publish_fork(pid, member, &control) && s.stop_process(member, OK_SIGSTOP));
    }
    pass(); // Drain stale run queue entries before testing admission.
    expect_entries(8);
    CHECK(s.signal_job(pid, fd, OK_SIGTERM) && smp::return_work[0].pending());
    expect_entries(1);
    CHECK(s.job_work_pending());
    expect_entries(8);
    CHECK(!s.job_work_pending());
    CHECK(s.stop_process(pid, OK_SIGSTOP) && s.signal_job(pid, fd, OK_SIGHUP));
    CHECK(native::step(kernel) && s.job_work_pending() && s.cpu_idle(0));
    smp::return_work[0].begin();
    CHECK(!native::idle());
    CHECK(!native::step(kernel) && !s.job_work_pending() && native::idle());
    CHECK(s.continue_process(pid));
    for (auto member : members)
    {
        CHECK(s.exit_process(member, 0) && s.reap_process(member));
    }
    CHECK(s.close_descriptor(p.resources(), fd) && control.reset());
    const auto waiter = create(kernel);
    activate(kernel, waiter, waiter);
    const auto ticket = s.register_current_wait(sched::ThreadWaitReason::child, 0);
    CHECK(ticket);
    smp::return_work[0].begin();
    CHECK(s.arm_wait_deadline(ticket.value(), mock::now + 2 * quantum, sched::DeadlineAction::timeout));
    CHECK(smp::return_work[0].pending());
    s.settle_park(0, sched::WaitClass::none, false);
    s.put_prev(0);
    expect_entries(2);
    release(kernel, waiter);
    s.set_process_deadline(p.process_slot(), mock::now + 3 * quantum);
    expect_entries(3);
    s.set_process_deadline(p.process_slot(), ~u64{0});
    sched::set_task_owner_generation(0, 1);
    KernelTimer timer{[](KernelTimer*) { CHECK(false); }};
    CHECK(!native_module_timer_arm({0, 1}, timer, mock::now + 4 * quantum));
    CHECK(sched::kernel_timer_deadline() == mock::now + 4 * quantum);
    expect_entries(4);
    CHECK(native_module_timer_cancel(timer));
    sched::set_task_owner_generation(0, 0);
    fs::set_storage_housekeeping([](void*, u64) { return Status{}; }, nullptr);
    CHECK(sched::kernel_timer_deadline() == 0);
    expect_entries(1);
    CHECK(fs::run_storage_housekeeping(mock::now));
    CHECK(sched::kernel_timer_deadline() == mock::now + fs::storage_housekeeping_interval_ns);
    CHECK(fs::stop_storage_housekeeping() && sched::kernel_timer_deadline() == ~u64{0});
    post = []
    {
        if (calls == 2)
        {
            interrupt::post_event(interrupt::EventSource::console);
        }
    };
    expect_entries(2);
    post = nullptr;
    expect_entries(1); // Already posted at admission.
    CHECK(interrupt::take_event(interrupt::EventSource::console));
    static sched::RcuHead head;
    static bool ran;
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            smp::call_rcu(head, [](sched::RcuHead*) { ran = true; });
        }
    };
    expect_entries(2);
    post = nullptr;
    CHECK(sched::kernel_tasks_pending() && !ran);
    expect_entries(1);
    for (int i = 0; !ran && i < 4; ++i)
    {
        static_cast<void>(sched::run_kernel_tasks());
    }
    CHECK(ran);
    bool drained = false;
    const auto handler = +[](void* data, interrupt::IrqLine) { *static_cast<bool*>(data) = true; };
    smp::bkl_lock();
    CHECK(interrupt::start_platform_irqs());
    CHECK(interrupt::bind_platform_irq(8, interrupt::IrqTrigger::edge, handler, &drained));
    smp::bkl_unlock();
    post = []
    {
        if (calls == 2)
        {
            ok_interrupt_top_half(8);
        }
    };
    expect_entries(2);
    post = nullptr;
    CHECK(interrupt::platform_irq_pending() && !drained);
    expect_entries(1);
    CHECK(interrupt::drain_platform_irqs() == 1 && drained);
    CHECK(interrupt::unbind_platform_irq(8, handler, &drained));
    post = []
    {
        if (calls == 2)
        {
            auto& scheduler = kernel.scheduler();
            auto* t = scheduler.current_thread();
            CHECK(scheduler.set_thread_affinity(*scheduler.cpu_slot(0).process, *t, 1));
        }
    };
    expect_entries(2);
    post = []
    {
        if (calls == 2)
        {
            kernel.scheduler().set_process_deadline(kernel.scheduler().cpu_slot(0).process->process_slot(), mock::now);
        }
    };
    expect_entries(2);
    s.set_process_deadline(p.process_slot(), ~u64{0});
    post = [] { mock::entry_trap = {hw::TrapKind::timer}; };
    expect_entries(2);
    mock::entry_trap = {hw::TrapKind::interrupt};
    post = nullptr;
    expect_entries(1);
    mock::entry_trap = {hw::TrapKind::syscall, 256};
    cost = 0;
    expect_entries(32);
    number = 39;
    cost = 1'000;
    captures = 0;
    const auto clocks = mock::clock_reads;
    const auto user = p.leader().user_ns;
    const auto windows = smp::cpu_record(0).user_entries.load();
    const auto activations = native::entry_stacks.accounting().activations;
    expect_entries(256);
    CHECK(smp::cpu_record(0).user_entries.load() == windows + 256);
    CHECK(captures == 1 && native::entry_stacks.accounting().activations == activations + 1);
    CHECK(mock::clock_reads - clocks <= 261 && p.leader().user_ns == user + 256 * cost);
    std::printf("bounded getpid entries=256 captures=%zu clocks=%zu\n", captures, mock::clock_reads - clocks);
    post = []
    {
        if (calls == 2)
        {
            mock::now -= cost + 1;
        }
    };
    expect_entries(2);
    post = nullptr;
    number = 228;
    cost = quantum;
    static const auto other = create(kernel);
    CHECK(s.block_process(other));
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            CHECK(kernel.scheduler().set_runnable(other));
        }
    };
    expect_entries(2);
    post = nullptr;
    const auto initial = p.leader().dispatch_count;
    expect_entries(1);
    expect_entries(1);
    CHECK(p.leader().dispatch_count == initial + 1 && s.find(other)->leader().dispatch_count == 1);
    release(kernel, other);
    release(kernel, pid);
}

void interrupt_return()
{
    auto& s = kernel.scheduler();
    for (int kind = 0; kind < 4; ++kind)
    {
        const auto pid = create(kernel);
        auto& process = *s.find(pid);
        action(kernel, pid, handler);
        calls = 0;
        static int event;
        event = kind;
        post = []
        {
            if (calls != 2)
            {
                return;
            }
            auto& scheduler = kernel.scheduler();
            auto& owner = *scheduler.cpu_slot(0).process;
            auto id = owner.pid();
            switch (event)
            {
                case 0:
                    CHECK(
                        native::private_generate_signal(kernel, owner, {{sigchld, -6, 1, 0}, id, true})
                        == native::JobSignalOutcome::accepted
                    );
                    break;
                case 1:
                    CHECK(scheduler.stop_process(id, 19));
                    break;
                case 2:
                    CHECK(scheduler.request_group_exit(id, {0, 9}) == 1);
                    break;
                case 3:
                    CHECK(
                        scheduler
                            .claim_transition(
                                id,
                                sched::SchedulerState::kernel_claimer(1),
                                sched::GroupTransition::exec
                            )
                            .kick
                        == 1
                    );
            }
        };
        pass();
        CHECK(calls == 2);
        post = nullptr;
        if (kind == 0)
        {
            CHECK(native::private_signal_maybe_pending(kernel, process, process.leader()));
            mock::entry_trap = {hw::TrapKind::timer};
            pass();
            CHECK(mock::last_frame.pc == handler);
            mock::entry_trap = {hw::TrapKind::syscall, 256};
        }
        if (kind == 1)
        {
            CHECK(s.run_queue(0).empty() && s.continue_process(pid));
        }
        if (kind == 2)
        {
            CHECK(s.exit_pending(pid));
        }
        if (kind == 3)
        {
            CHECK(process.leader().syscall_deferred && process.leader().syscall_pending);
            CHECK(s.group_quiesced(pid, sched::SchedulerState::kernel_claimer(1)));
            s.unfreeze(pid, sched::SchedulerState::kernel_claimer(1));
        }
        release(kernel, pid);
    }
}

void acquire_display()
{
    auto& owner = *kernel.scheduler().cpu_slot(0).process;
    const ok_seat_lease lease{sizeof(ok_seat_lease), OK_SEAT_UAPI_VERSION, 0, 0, 0};
    std::memcpy(mock::memory.data() + info_address - hw::user_begin, &lease, sizeof(lease));
    smp::bkl_lock();
    CHECK(native::seat_control(kernel, owner, OK_SEAT_IOC_ACQUIRE, info_address) == 0);
    smp::bkl_unlock();
}

void service_turn()
{
    auto& s = kernel.scheduler();
    pass();
    services = {};
    pass();
    CHECK(
        !services.tty && !services.udp && !services.display && !services.storage && !services.owners && !services.polls
    );
    s.request_wait_review(sched::SchedulerState::review_tcp);
    pass();
    CHECK(!services.owners && services.polls == 1);
    s.request_wait_review(sched::SchedulerState::review_owners);
    pass();
    pass();
    CHECK(services.owners == 1 && services.polls == 2);
    {
        const sched::TtyLock::Guard guard(s.tty_lock());
        CHECK(s.terminal_storage(0).owe(12345, tty::TerminalSignal::winch, true));
        CHECK(sched::terminal_outbox_pending.load());
    }
    {
        const net::ServiceScope net{net::ServiceScope::Access::update};
        auto socket = kernel.native_udp().open();
        CHECK(socket && kernel.native_udp().close(socket.value()));
        CHECK(kernel.native_udp().changes_pending());
    }
    pass();
    CHECK(services.tty == 1 && services.udp == 1 && !services.display && !services.storage);
    CHECK(!sched::terminal_outbox_pending.load());
    pass();
    CHECK(services.tty == 1 && services.udp == 1 && !services.display && !services.storage);
}

void seat_post()
{
    struct Input final : display::InputDevice
    {
        u32 capabilities() const override
        {
            return 0;
        }

        usize poll(std::span<display::InputSample>) override
        {
            return 0;
        }
    } input;

    interrupt::InputArm::Lock lock;
    const auto noop = +[](interrupt::InputIrq&) {};
    interrupt::InputIrq irq(input, [](interrupt::InputIrq&) { return interrupt::InputCount{1, 0}; });
    smp::bkl_lock();
    CHECK(interrupt::bind_input_irq(irq, 8, interrupt::IrqTrigger::edge, {lock, *noop, *noop}));
    for (bool active : {false, true})
    {
        interrupt::seat_inputs[0] = active ? &input : nullptr;
        ok_interrupt_top_half(8);
        // Isolate the bottom half's post from the earlier IRQ notification.
        smp::return_work[0].begin();
        CHECK(interrupt::drain_platform_irqs() == 1);
        CHECK(smp::return_work[0].pending() == active);
        CHECK(interrupt::seat_work_pending.exchange(0) == unsigned(active));
    }
    interrupt::seat_inputs[0] = nullptr;
    CHECK(interrupt::unbind_input_irq(irq));
    smp::bkl_unlock();
}

void display_turn()
{
    const auto pid = create(kernel);
    calls = 0;
    post = []
    {
        if (calls == 2)
        {
            smp::rcu_resume();
            acquire_display();
        }
    };
    pass();
    CHECK(calls == 2 && display::seat().holds(pid));
    post = nullptr;
    pass();
    CHECK(calls == 3 && native::display_service_due() && services.display);
    CHECK(kernel.scheduler().block_process(pid));
    pass();
    CHECK(kernel.scheduler().cpu_idle(0) && !smp::return_work[0].pending());
    CHECK(native::idle());
    smp::bkl_lock();
    CHECK(display::seat().release(pid));
    smp::bkl_unlock();
    CHECK(kernel.scheduler().set_runnable(pid));
    pass();
    CHECK(calls == 11 && !native::display_service_due());
    release(kernel, pid);
}

// A post before the load vetoes the return. A later post must survive
// every remaining handoff and veto the following return.
unsigned target{}, seen{}, cases{};
std::function<void()> publish;

unsigned point_index(Point point)
{
    const auto index = static_cast<unsigned>(point);
    if ((number == 39 || number == 228) && point >= Point::account)
    {
        return index - static_cast<unsigned>(Point::account) + 2;
    }
    return index;
}

void return_point(Point point)
{
    captures += point == Point::capture;
    if (!publish || calls != 1)
    {
        return;
    }
    CHECK(point_index(point) == seen);
    CHECK(smp::return_work[0].pending() == (seen > target));
    if (seen++ == target)
    {
        publish();
        CHECK(smp::return_work[0].pending());
    }
}

void late(std::function<void()> producer, bool signal = false)
{
    calls = seen = 0;
    publish = producer;
    pass();
    publish = {};
    // A signal has a second veto at the user window, after the result
    // (and any repeat side effect) committed.
    const bool admitted = target && (!signal || target > point_index(Point::space));
    CHECK(calls == (admitted ? 2u : 1u));
    CHECK(seen == (admitted ? point_index(Point::count) : target ? point_index(Point::rcu) : 1u));
    ++cases;
}

// A switch into a model task can yield immediately, without a host stack.
struct TaskModel
{
    static constexpr bool concurrent = false;
    static inline void (*on_switch)(){};

    static void prepare(sched::TaskContext&, uptr, void (*)(void*), void*)
    {
    }

    static void switch_to(sched::TaskContext&, sched::TaskContext&)
    {
        if (auto* fn = std::exchange(on_switch, nullptr))
        {
            fn();
        }
    }

    static u64 now_ns()
    {
        return mock::now;
    }

    static smp::CpuId cpu()
    {
        return 0;
    }

    static void kick()
    {
    }

    static void kick(smp::CpuId)
    {
    }

    static void relax()
    {
    }

    static void synchronize_code()
    {
    }

    static bool interrupted()
    {
        return false;
    }
};

void task_posts()
{
    smp::RcuState<TaskModel> state;
    smp::BasicRcu<TaskModel> rcu{state};
    using Tasks = sched::BasicKernelTasks<sched::FifoTaskPolicy, TaskModel, TaskModel>;
    Tasks tasks{rcu};
    sched::KernelTimer timer{};
    late([&] { CHECK(!tasks.arm_timer(timer, mock::now + quantum, 1)); });
    CHECK(tasks.cancel_timer(timer));
    sched::KernelTask task{};
    alignas(16) std::array<u8, 4096> stack{};
    CHECK(tasks.create(
        task,
        reinterpret_cast<uptr>(stack.data()),
        stack.size(),
        [](void*) { return 0; },
        nullptr,
        "late",
        1,
        nullptr
    ));
    late([&] { CHECK(tasks.wake(task)); });
    static Tasks* active;
    active = &tasks;
    TaskModel::on_switch = [] { active->yield(); };
    late([&] { CHECK(tasks.run_pending(1)); });
    CHECK(task.state == sched::KernelTaskState::ready);
    active = nullptr;
    late([&] { CHECK(rcu.request_period()); });
}

void queue_posts()
{
    // A separate table lets the poster own a running slot or wait ticket.
    auto table = std::make_unique<sched::Scheduler>();
    auto& s = *table;
    CHECK(s.configure_cpus(2) && s.set_online_cpus(3));
    s.set_native_userland(true);
    const auto make = [&]
    {
        const auto pid =
            s.create_user_process("poster", kernel.arch().make_user_context({site, hw::user_begin + 8192}));
        CHECK(pid);
        s.find(pid.value())->leader().native_active = true;
        return pid.value();
    };
    const auto a = make(), b = make();
    late([&] { CHECK(s.set_runnable(a)); });
    late([&] { CHECK(s.set_runnable(b)); });
    CHECK(s.find(b)->leader().queued_cpu == 1);
    CHECK(s.stop_process(b, 19));
    late([&] { CHECK(s.continue_process(b)); });
    {
        const smp::ScopedHostedCpu other{1};
        CHECK(s.pick(1));
    }
    late(
        [&]
        {
            const smp::ScopedHostedCpu other{1};
            s.put_prev(1);
        }
    );
    CHECK(s.pick(0));
    auto& process = *s.find(a);
    late([&] { CHECK(s.set_cpu_affinity(a, 1)); });
    late([&] { CHECK(s.set_thread_affinity(process, process.leader(), 1)); });
    late([&] { s.set_process_deadline(process.process_slot(), mock::now); });
    sched::WaitTicket ticket;
    late(
        [&]
        {
            const auto armed = s.register_current_wait(sched::ThreadWaitReason::pipe_read, 5);
            CHECK(armed);
            ticket = armed.value();
        }
    );
    s.put_prev(0);
    late([&] { CHECK(s.complete_wait(ticket, sched::WaitCompletion::ready)); });
    CHECK(s.pick(0));
    late([&] { CHECK(s.stop_process(a, 19)); });
    CHECK(s.continue_process(a));
    const auto claimer = sched::SchedulerState::kernel_claimer(1);
    late([&] { CHECK(s.claim_transition(a, claimer, sched::GroupTransition::exec).kick == 1); });
    s.unfreeze(a, claimer);
    late([&] { CHECK(s.request_group_exit(a, {0, 9}) == 1); });
    s.put_prev(0);
}

// A separate coordinator can commit without shutting down the fixture.
struct ShutdownModel
{
    Status preflight(SystemPowerAction)
    {
        return {};
    }

    Status check_commit(ShutdownOwner)
    {
        return {};
    }

    Status check_outer_boundary();
    Status close_admission();
    Status stop_producers();
    Status retire_native();
    Status drain_resources();
    Status seal_storage();
};

void service_posts()
{
    for (usize i = 0; i < interrupt::event_source_count; ++i)
    {
        const auto source = static_cast<interrupt::EventSource>(i);
        late([&] { interrupt::post_event(source); });
        CHECK(interrupt::take_event(source));
    }
    late([] { ok_interrupt_tick(); });
    late(
        []
        {
            native::disk::post_drain();
            CHECK(native::mapped_files_pending());
            native::disk::pending.store(false);
        }
    );
    late(
        []
        {
            const native::SignalHold hold;
            auto& timers = native::process_timers[0];
            CHECK(!timers.real_owed);
            timers.real_owed = true;
            native::schedule_timers(timers);
            CHECK(native::private_timer_review_pending());
            timers.real_owed = false;
            native::schedule_timers(timers);
        }
    );
    late(
        []
        {
            auto& scheduler = kernel.scheduler();
            native::file_io::Request request{};
            request.ticket = {1, 1, 1};
            request.sync.mount = &request;
            request.sync.ready = [](void*, u64, u64) { return false; };
            native::file_io::watch(scheduler, request);
            CHECK(native::file_io::poll_pending.load());
            const auto before = services.storage;
            native::file_io::poll_storage(scheduler);
            native::file_io::unwatch(request);
            native::file_io::poll_storage(scheduler);
            CHECK(!native::file_io::poll_pending.load() && services.storage == before + 1);
        }
    );
    late([] { const net::ServiceScope update{net::ServiceScope::Access::update}; });
    late(
        []
        {
            const smp::ScopedHostedCpu other{1};
            const net::ServiceScope update{net::ServiceScope::Access::update};
        }
    );
    const auto handler = +[](void*, interrupt::IrqLine) {};
    CHECK(interrupt::bind_platform_irq(8, interrupt::IrqTrigger::edge, handler, nullptr));
    late([] { ok_interrupt_top_half(8); });
    CHECK(interrupt::drain_platform_irqs() == 1);
    CHECK(interrupt::unbind_platform_irq(8, handler, nullptr));

    using Router = interrupt::IrqRouter<interrupt::ModelIrqChip>;
    interrupt::ModelIrqChip chip;
    Router router(chip);
    CHECK(chip.initialize());
    for (bool nested : {false, true})
    {
        struct Refire
        {
            Router& router;
            bool nested;
        } state{router, nested};

        const auto edge = +[](void* data, interrupt::IrqLine line)
        {
            auto& refire = *static_cast<Refire*>(data);
            CHECK(refire.router.top_half(line));
            if (refire.nested)
            {
                CHECK(!refire.router.drain() && smp::return_work[0].pending());
            }
        };
        CHECK(router.bind(6, interrupt::IrqTrigger::edge, edge, &state));
        CHECK(router.top_half(6));
        late([&] { CHECK(router.drain() == 2 && router.pending()); });
        CHECK(router.unbind(6, edge, &state));
        static_cast<void>(router.drain());
    }
    const auto started = smp::detail::started.exchange(3);
    late([] { CHECK(smp::hotplug::submit(0, {.cpu = 1, .want = true, .pid = 2, .tid = 2, .count = 1}).armed); });
    smp::hotplug::abandon(0, 2, 2);
    smp::detail::started.store(started);
    ShutdownModel services;
    ShutdownCoordinator coordinator{services};
    const ShutdownCaller caller{{&services, 1, 1, 1}, 1, 1, true, {}};
    CHECK(coordinator.bind_original_init(caller.owner));
    const auto prepared = coordinator.prepare(caller, SystemPowerAction::halt);
    CHECK(prepared);
    late([&] { CHECK(ok::detail::commit_and_notify(coordinator, caller, prepared.value(), [] {})); });
    CHECK(coordinator.must_hold());
    late([] { native::wait_other_steps(kernel); });
    CHECK(native::steps_closed.exchange(false));
}

void late_posts()
{
    auto& s = kernel.scheduler();
    cases = 0;
    for (target = 0; target < point_index(Point::count); ++target)
    {
        auto pid = create(kernel);
        queue_posts();
        task_posts();
        service_posts();
        late(acquire_display);
        smp::bkl_lock();
        CHECK(display::seat().release(pid));
        smp::bkl_unlock();
        for (const auto signal :
             {tty::TerminalSignal::interrupt,
              tty::TerminalSignal::winch,
              tty::TerminalSignal::hup,
              tty::TerminalSignal::cont})
        {
            sched::Terminal terminal{};
            late(
                [&]
                {
                    const sched::TtyLock::Guard guard(s.tty_lock());
                    CHECK(terminal.owe(pid, signal, true));
                },
                true
            );
        }
        late(
            [&]
            {
                auto& p = *s.find(pid);
                CHECK(native::file_io::prepare_stop(s, p, 19));
                native::file_io::stops[p.process_slot()].store(0);
            }
        );
        release(kernel, pid);
        for (bool directed : {false, true})
        {
            pid = create(kernel);
            action(kernel, pid, handler);
            late(
                [&]
                {
                    CHECK(
                        native::private_generate_signal(
                            kernel,
                            *s.find(pid),
                            {{sigchld, directed ? -6 : 0, 1, 0}, pid, directed}
                        )
                        == native::JobSignalOutcome::accepted
                    );
                },
                true
            );
            release(kernel, pid);
        }
        pid = create(kernel);
        late(
            [&]
            {
                auto& p = *s.find(pid);
                p.leader().syscall_pending = true;
                native::queue_pipe_sigpipe(kernel, p, pid);
                p.leader().syscall_pending = false;
            },
            true
        );
        release(kernel, pid);

        const auto parked = create(kernel);
        action(kernel, parked, handler);
        activate(kernel, parked, parked);
        const auto ticket = s.register_current_wait(sched::ThreadWaitReason::vfs_operation, 0);
        CHECK(ticket);
        s.find(parked)->leader().syscall_pending = true;
        s.settle_park(0, sched::WaitClass::none, false);
        s.put_prev(0);
        pid = create(kernel);
        late(
            [&]
            { CHECK(native::send_kernel_process_signal(kernel, parked, OK_SIGCHLD) == native::KernelSignalSend::owed); }
        );
        release(kernel, pid);
        release(kernel, parked);
    }
    std::printf("return window points=%u cases=%u\n", target, cases);
}

void uptime()
{
    const auto pid = create(kernel);
    calls = 0;
    mock::now = 10'000'000'000 - quantum;
    post = [] { number = 99; }; // sysinfo after clock_gettime
    pass();
    post = nullptr;
    number = 228;
    u64 seconds{};
    std::memcpy(&seconds, mock::memory.data() + info_address - hw::user_begin, sizeof(seconds));
    CHECK(calls == 8 && seconds == 10);
    activate(kernel, pid, pid);
    mock::now = 11'000'000'000;
    bool complete = true;
    CHECK(native::dispatch(kernel, pid, {OK_SYS_SYSINFO, {info_address}}, complete) == 0 && complete);
    posix::SystemInfo info{};
    std::memcpy(&info, mock::memory.data() + info_address - hw::user_begin, sizeof(info));
    CHECK(info.uptime == 11);
    release(kernel, pid);
}

void proc_snapshot()
{
    const auto source = kernel_proc_source(kernel);
    mock::now = 5'000'000'000;
    smp::cpu_time[0].begin_idle_wait();
    const auto before = source.system(source.context).times[0];
    mock::now += 1'000'000;
    // The uptime read precedes the per-CPU sample.
    mock::realtime_fail = false;
    mock::after_sample_ns = 2'000'000;
    const auto after = source.system(source.context).times[0];
    mock::realtime_fail = true;
    smp::cpu_time[0].end_idle_wait();
    CHECK(after.system == before.system && after.idle == before.idle + 3'000'000);
}

void signals()
{
    auto& s = kernel.scheduler();
    auto pid = create(kernel);
    auto& p = *s.find(pid);
    action(kernel, pid, handler);
    for (bool directed : {true, false})
    {
        smp::return_work[0].begin();
        CHECK(
            native::private_generate_signal(kernel, p, {{sigchld, directed ? -6 : 0, 1, 0}, pid, directed})
            == native::JobSignalOutcome::accepted
        );
        CHECK(smp::return_work[0].pending());
    }
    smp::return_work[0].begin();
    CHECK(native::file_io::prepare_stop(s, p, 19));
    CHECK(smp::return_work[0].pending());
    native::file_io::stops[p.process_slot()].store(0);
    release(kernel, pid);
}
} // namespace

// Bring-up runs once in a process, so each refused step is a run of its own.
int bringup(std::string_view step)
{
    CHECK(kernel.boot({}));
    refused = step;
    const auto refusal = Status::io_error("model refusal");
    mock::backend_start = step == "execution-backend" ? refusal : Status::success();
    mock::clock_start = step == "boot-clock" ? refusal : Status::success();
    smp::bkl_lock();
    const auto status = smp::start_secondary_cpus(kernel);
    smp::bkl_unlock();
    const auto& report = smp::bringup_report();
    std::printf(
        "bringup %.*s status=%u reason=%.*s\n%s",
        static_cast<int>(step.size()),
        step.data(),
        static_cast<unsigned>(status.code()),
        static_cast<int>(report.reason.size()),
        report.reason.data(),
        console_text.c_str()
    );
    std::fflush(stdout);
    const bool alone = step == "local-timer-uncalibrated";
    CHECK(report.reason == step && report.discovered == 4 && report.online == 1);
    CHECK(status.ok() == alone && smp::online_mask() == 1 && smp::discovered_cpus() == 1);
    CHECK(console_text.find("OK_SMP scope=hardware cpus=4 online=1") == 0);
    CHECK(console_text.find("reason=" + std::string{step}) != std::string::npos);
    CHECK((console_text.find("OK_SMP_FAILED status=model refusal\n") != std::string::npos) == !alone);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 3 && std::strcmp(argv[1], "bringup") == 0)
    {
        return bringup(argv[2]);
    }
    const bool direct = argc == 1;
    const bool handoffs = argc == 2 && std::strcmp(argv[1], "signals") == 0;
    CHECK(direct || handoffs || (argc == 2 && std::strcmp(argv[1], "single") == 0));
    [[maybe_unused]] u64 (*const forks)(Kernel&, u64, u64) = &fork;
    CHECK(kernel.boot({}));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    mock::spaces_enabled = true;
    smp::bkl_frozen_check = native::group_frozen;
    native::shared_capture.set_entry(native::enter_unlocked);
    mock::owned_hook = trap;
    mock::memory[site - hw::user_begin] = std::byte{0x0f};
    mock::memory[site + 1 - hw::user_begin] = std::byte{0x05};
    kernel.scheduler().set_accounting_clock([]() noexcept { return arch::monotonic_nanoseconds().value(); });
    const auto violations = smp::lock_violation_count(0);
    signals();
    if (handoffs)
    {
        secondary();
        CHECK(smp::lock_violation_count(0) == violations);
        std::puts("OK_SIGNAL_HANDOFF scope=model guest=0");
        return 0;
    }
    costs(direct);
    identities(direct);
    network_turns(direct);
    if (direct)
    {
        ordinary();
        aged_outputs();
        mask_changes();
        self_signals();
        socket_admission();
        polling_costs();
        dirty_turns();
        stack_turns();
        page_transfers();
        bounds();
        interrupt_return();
        proc_snapshot();
        service_turn();
        seat_post();
        display_turn();
        uptime();
        late_posts();
        number = 39;
        interrupt_return();
        late_posts();
        number = 102;
        late_posts();
        secondary();
        owed_signal();
    }
    CHECK(smp::lock_violation_count(0) == violations);
    std::puts("OK_LOOP_COST scope=model guest=0");
}
