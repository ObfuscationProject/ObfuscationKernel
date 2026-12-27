// Exercise charged native fields with a finite host memory map and no user entry.
#define OK_HOSTED_OWNER_ROWS 1
#define OK_NATIVE_SIGNAL_RUNTIME 1
#include "native_clock_model.hpp"

int main()
{
    constexpr usize count = 16384;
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
        native::private_signal_actions[slot].pid = pcb->pid();
        owners[admitted++] = pcb->pid();
    }
    CHECK(admitted > 64 && admitted < owners.size() && frames.free_frames() >= 32);
    CHECK(scheduler.process_count() == admitted);
    CHECK(!native::page_pool.object_count());
    auto indexed = [] { return native::scan_table(native::futex_waits, false).size(); };
    CHECK(indexed() == admitted);
    auto* last = scheduler.find(owners[admitted - 1]);
    // A chain supplies a distinct live child to each waiter within 64 MiB.
    constexpr usize parents = 301;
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
    std::printf("PASS hosted task storage admitted=%zu retained_pages=%zu guest=0\n", admitted, count - idle);
}
