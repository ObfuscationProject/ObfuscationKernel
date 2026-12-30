// Exercise charged native fields with a finite host memory map and no user entry.
#define OK_HOSTED_OWNER_ROWS 1
#define OK_NATIVE_SIGNAL_RUNTIME 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1
#include "native_clock_model.hpp"

#if defined(OK_ARCH_TARGET_X86_64)
constexpr usize backlog = 2 * sched::SchedulerState::expiry_budget + 1;

static void audit_backlog(Kernel& kernel, const std::array<sched::ProcessId, sched::max_processes>& owners)
{
    auto& scheduler = kernel.scheduler();
    constexpr usize waiters = backlog;
    mock::memory[128] = std::byte{2};
    mock::memory[160] = std::byte{1};
    for (usize i = 0; i < waiters; ++i)
    {
        const auto pid = owners[i];
        auto& p = *scheduler.find(pid);
        auto& t = p.leader();
        p.resources().personality = sched::UserPersonality::linux;
        p.resources().native_space = {0x100000 + pid * 4096, static_cast<u32>(pid % 16), 1};
        t.native_frame.pc = hw::user_begin + 256;
        t.native_active = t.syscall_pending = true;
        CHECK(scheduler.set_runnable(pid) && scheduler.activate_thread(pid, pid));
        auto& r = t.native_frame.registers;
        r[14] = *lu::Codec<lu::Profile::x86_64>::syscall_number(lu::Operation::rt_sigtimedwait);
        r[9] = hw::user_begin + 128;
        r[10] = 0;
        r[11] = hw::user_begin + 160;
        r[5] = 8;
        bool complete = true;
        i64 result{};
        CHECK(native::private_signal_call(kernel, p, t, complete, result));
        CHECK(!complete);
        scheduler.settle_park(0, sched::WaitClass::interruptible, false);
        scheduler.put_prev(0);
    }
    mock::now += 1000000000;
    scheduler.expire_wait_deadlines(mock::now);
    std::array<u16, sched::max_processes> due{};
    CHECK(!scheduler.expire_deadlines(mock::now, due));
    auto& last = scheduler.find(owners[waiters - 1])->leader();
    CHECK(!last.probe && scheduler.earliest_deadline() == mock::now);
    CHECK(native::audit_signal_probes(kernel) == 0);
    CHECK(!last.probe);
    scheduler.expire_wait_deadlines(mock::now);
    CHECK(last.probe && scheduler.earliest_deadline() == ~u64{0});
    for (usize i = 0; i < waiters; ++i)
    {
        auto& t = scheduler.find(owners[i])->leader();
        CHECK(t.probe && scheduler.complete_wait(t.wait_registration.ticket(), sched::WaitCompletion::cancelled));
        native::signal_waits.restore(t);
        scheduler.find(owners[i])->resources().native_space = {};
        t.native_active = t.syscall_pending = false;
    }
}

static void blocking_receives(Kernel& kernel, usize count)
{
    auto& scheduler = kernel.scheduler();
    const auto endpoint = kernel.native_udp().open();
    CHECK(endpoint && kernel.native_udp().bind(endpoint.value(), {}, 57000));
    const auto description = scheduler.allocate_description(
        {.used = true,
         .readable = true,
         .writable = true,
         .flags = posix::o_RDWR,
         .native_udp_handle = endpoint.value()}
    );
    CHECK(description);
    std::array<sched::ProcessId, 300> owners{};
    for (usize i = 0; i < count; ++i)
    {
        const auto made = scheduler.create_user_process("udp", {.mode = arch::PrivilegeMode::user});
        CHECK(made);
        const auto pid = owners[i] = made.value();
        auto& p = *scheduler.find(pid);
        auto& t = p.leader();
        p.resources().personality = sched::UserPersonality::linux;
        p.resources().native_space = {0x100000 + pid * 4096, static_cast<u32>(pid % 16), 1};
        CHECK(native::prepare_native_thread(t));
        t.native_active = true;
        CHECK(scheduler.install_descriptor(p.resources(), 3, description.value()));
        CHECK(scheduler.set_runnable(pid) && scheduler.activate_thread(pid, pid));
        auto& frame = t.native_frame;
        frame.pc = hw::user_begin + 256;
        frame.sp = hw::user_begin + 4096;
        frame.registers[14] = *lu::UdpConstants<lu::Profile::x86_64>::syscall_number(lu::UdpCall::recvfrom);
        frame.registers[9] = 3;
        frame.registers[10] = hw::user_begin + 128;
        frame.registers[11] = 8;
        const auto active = native::entry_stacks.activate_entry(t.entry_stack, {pid, pid}, 0);
        CHECK(active);
        mock::entry_trap = {hw::TrapKind::syscall, 256};
        CHECK(
            native::shared_capture
                .enter(native::syscall_origins, native::vfs_continuations, p, t, active.value(), scheduler)
        );
        CHECK(native::entry_stacks.deactivate_entry(t.entry_stack, {pid, pid}, 0));
        t.syscall_pending = true;
        CHECK(native::dispatch_linux_udp(kernel, p, t));
        CHECK(t.syscall_pending && t.wait_registration.active() && native::linux_receivers == i + 1);
        scheduler.settle_park(0, sched::WaitClass::interruptible, false);
        scheduler.put_prev(0);
    }
    CHECK(native::scan_table(native::linux_udp_receive_waits, false).size() == count);
    CHECK(scheduler.open_description(description.value())->references == 2 * count);
    // The last owner also exercises the overflow scan on a shared socket.
    static net::NativeUdpService peer;
    if (!peer.configured())
    {
        CHECK(peer.configure({{2, 6, 7, 8, 9, 10}, {2, 1, 2, 3, 4, 5}, {192, 0, 2, 1}, {192, 0, 2, 2}}));
    }
    const auto sender = peer.open();
    CHECK(sender && peer.bind(sender.value(), {}, 41000));
    std::array<std::byte, net::NativeUdpService::frame_capacity> packet{}, reply{};
    constexpr std::array payload{std::byte{42}};
    const auto built = peer.build_datagram(sender.value(), {192, 0, 2, 2}, 57000, payload, packet);
    CHECK(built && kernel.native_udp().ingest({packet.data(), built.value()}, reply));
    CHECK(peer.close(sender.value()));
    CHECK(native::notify_udp_receives(kernel));
    CHECK(native::scan_linux_udp_receives(kernel));
    for (usize i = 0; i < count; ++i)
    {
        const auto pid = owners[i];
        auto& p = *scheduler.find(pid);
        auto& t = p.leader();
        CHECK(t.wait_registration.completion() == sched::WaitCompletion::ready);
        if (i + 1 == count)
        {
            CHECK(scheduler.activate_thread(pid, pid));
            const auto object = native::linux_udp_receive_object(pid, pid);
            CHECK(native::resume_linux_udp_receive(kernel, p, t, object));
            CHECK(!t.syscall_pending && t.native_frame.registers[14] == 1 && mock::memory[128] == payload[0]);
            scheduler.put_prev(0);
        }
        CHECK(native::retire_linux_udp_receives(kernel, pid, {}, native::LinuxUdpReceiveRetirement::process_exit));
        CHECK(native::linux_receivers == count - i - 1);
        t.syscall_pending = t.native_active = false;
        p.resources().native_space = {};
        CHECK(scheduler.close_descriptor(p.resources(), 3));
        CHECK(native::retire_group_stacks(p));
        native::private_signal_retire(pid);
        CHECK(scheduler.exit_process(pid, 0) && scheduler.reap_process(pid));
    }
    CHECK(!native::linux_udp_receive_objects.accounting().live_objects && !kernel.native_udp().active_sockets());
    CHECK(native::notify_udp_receives(kernel));
    std::printf("PASS hosted blocking Linux UDP waiters=%zu\n", count);
}
#endif

int main()
{
    constexpr usize parents = 301, small_pool = 16384;
#if defined(OK_ARCH_TARGET_X86_64)
    // The deadline audit needs two full expiry batches plus a live waiter.
    constexpr usize count = small_pool + 8192;
#else
    constexpr usize count = small_pool;
#endif
    alignas(4096) static std::array<std::byte, count * 4096> ram;
    static memory::FrameMetadataStorage<count> metadata;
    static Kernel kernel;
    auto& frames = kernel.memory().frames();
    const memory::MemoryRegion map{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&map, 1}, 4096, metadata.bytes));
    auto& scheduler = kernel.scheduler();
    CHECK(native::bind_process_columns(kernel));
    CHECK(scheduler.bind_process_frames(frames, count));
    CHECK(native::start_stacks(kernel));
    native::runtime_kernel = &kernel;
    CHECK(frames.free_frames() == count);
    CHECK(native::page_pool.activate(frames, native::NativePagePool::Source::qualified_firmware, 64, 0, true));
    std::array<memory::ObjectHandle, 64> empty{};
    for (auto& handle : empty)
    {
        const auto object = native::poll_objects.create();
        CHECK(object);
        handle = object.value();
    }
    for (auto handle : empty)
    {
        CHECK(native::poll_objects.destroy(handle));
    }
    CHECK(native::page_pool.object_count());
    std::array<sched::ProcessId, sched::max_processes> owners{};
    usize admitted = 0;
    for (;;)
    {
        auto process = scheduler.create_user_process("charged", {.mode = arch::PrivilegeMode::user});
        if (!process)
        {
            CHECK(process.status().code() == StatusCode::no_memory);
            break;
        }
        auto* pcb = scheduler.find(process.value());
        auto status = native::prepare_native_thread(pcb->leader());
        if (!status)
        {
            CHECK(status.code() == StatusCode::no_memory);
            CHECK(scheduler.exit_process(pcb->pid(), 0) && scheduler.reap_process(process.value()));
            break;
        }
        const auto slot = pcb->process_slot();
        CHECK(native::private_signal_actions.present(slot));
        CHECK(native::process_timers.present(slot) && native::lock_waits.rows.present(slot));
        CHECK(native::file_io::requests.rows.present(slot) && !native::file_io::requests.block(slot)[0].caller.pid);
        const auto lease = pcb->leader().entry_stack.slot;
        CHECK(native::private_signal_queues.present(lease) && native::futex_waits.present(lease));
        const native::SignalHold signals;
        CHECK(native::private_signal_process(kernel, pcb->pid()));
        owners[admitted++] = pcb->pid();
        if (admitted == parents + 1)
        {
            CHECK(count - frames.free_frames() <= small_pool);
        }
    }
    CHECK(admitted > 64 && admitted < owners.size() && frames.free_frames() >= 32);
    CHECK(scheduler.process_count() == admitted);
    CHECK(!native::page_pool.object_count());
    auto indexed = [] { return native::scan_table(native::futex_waits, false).size(); };
    CHECK(indexed() == admitted);
    auto* last = scheduler.find(owners[admitted - 1]);
    // A chain supplies a distinct live child to each waiter within 64 MiB.
    CHECK(admitted > parents + 1);
    const auto pending_children = [] { return native::scan_table(native::child_waits, false).size(); };
    CHECK(!pending_children());
    for (usize i = 0; i < parents; ++i)
    {
        const auto pid = owners[i], child = owners[i + 1];
        auto& parent = *scheduler.find(pid);
        CHECK(parent.add_child(child));
        scheduler.find(child)->set_parent(pid);
        parent.leader().native_active = true;
        parent.leader().syscall_pending = true;
        CHECK(scheduler.set_runnable(pid) && scheduler.activate_thread(pid, pid));
        bool complete = true;
        CHECK(native::start_child_wait(kernel, pid, {.selector = -1}, complete) == -11 && !complete);
        scheduler.put_prev(0);
    }
    CHECK(pending_children() == parents && native::child_wait_objects.accounting().live_objects == parents);
    native::prune_child_waits(kernel);
    for (usize i = 0; i < parents; ++i)
    {
        auto& parent = *scheduler.find(owners[i]);
        const auto& entry = native::child_waits[parent.leader().entry_stack.slot];
        CHECK(entry.pid == parent.pid() && entry.object.pool);
        native::cancel_child_wait(kernel, entry.object);
        parent.leader().native_active = false;
        parent.leader().syscall_pending = false;
        CHECK(parent.remove_child(owners[i + 1]));
        scheduler.find(owners[i + 1])->set_parent(0);
        if (i + 2 == parents)
        {
            CHECK(pending_children() == 1);
        }
    }
    CHECK(!pending_children() && !native::page_pool.object_count());
    last->resources().personality = sched::UserPersonality::linux;
    last->leader().native_active = true;
    CHECK(scheduler.set_runnable(last->pid()) && scheduler.block_process(last->pid()));
    CHECK(!native::private_signal_wait_pending(kernel));
    CHECK(native::settle_slots.indices() == native::settle_slots.indices().end());
    native::private_signal_probe(kernel, *last);
    usize selected = 0;
    for (auto& pending : scheduler.processes_in(native::settle_slots.indices()))
    {
        CHECK(&pending == last);
        ++selected;
    }
    CHECK(selected == 1);
    native::private_jobctl_settle(kernel);
    CHECK(native::settle_slots.indices() == native::settle_slots.indices().end());
    last->leader().native_active = false;
#if defined(OK_ARCH_TARGET_X86_64)
    CHECK(admitted >= backlog);
    audit_backlog(kernel, owners);
#endif
    auto release = [&](sched::ProcessId pid)
    {
        auto* pcb = scheduler.find(pid);
        CHECK(pcb && native::private_signal_actions[pcb->process_slot()].pid == pid);
        const auto lease = pcb->leader().entry_stack.slot;
        CHECK(native::retire_group_stacks(*pcb));
        CHECK(!native::private_signal_queues.present(lease));
        native::private_signal_retire(pid);
        CHECK(scheduler.exit_process(pid, 0) && scheduler.reap_process(pid));
    };
    for (usize i = 0; i < admitted; ++i)
    {
        release(owners[i]);
    }
    CHECK(!scheduler.process_count() && !native::entry_stacks.accounting().leased_slots);
    CHECK(!indexed());
    const auto idle = frames.free_frames();
    auto next = scheduler.create_user_process("renewed", {.mode = arch::PrivilegeMode::user});
    CHECK(next);
    auto* pcb = scheduler.find(next.value());
    CHECK(native::prepare_native_thread(pcb->leader()) && !native::private_signal_actions[pcb->process_slot()].pid);
    CHECK(indexed() == 1);
    native::private_signal_actions[pcb->process_slot()].pid = next.value();
    release(next.value());
    CHECK(frames.free_frames() == idle);
#if defined(OK_ARCH_TARGET_X86_64)
    CHECK(kernel.posix().initialize(kernel.vfs(), kernel.console(), scheduler));
    CHECK(kernel.native_udp().configure({{2, 1, 2, 3, 4, 5}, {2, 6, 7, 8, 9, 10}, {192, 0, 2, 2}, {192, 0, 2, 1}}));
    for (usize n : {1, 256, 300})
    {
        blocking_receives(kernel, n);
        CHECK(frames.free_frames() == idle);
    }
#endif
    std::printf("PASS hosted task storage admitted=%zu retained_pages=%zu guest=0\n", admitted, count - idle);
}
