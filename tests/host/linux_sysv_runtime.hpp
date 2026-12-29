// Included in the signal runtime model so waits cross a real syscall origin.
void sysv_runtime(Kernel& kernel)
{
    using Op = lu::Operation;
    const auto number = [](Op op) { return *lu::Codec<lu::Profile::x86_64>::syscall_number(op); };
    auto& service = ipc::sysv::objects;
    const auto owner = create(kernel);
    const auto call = [&](Op op, u64 a = 0, u64 b = 0, u64 c = 0, u64 d = 0)
    {
        enter(kernel, owner, owner, number(op), a, b, c, d);
        return result_of(kernel, owner, owner);
    };
    const auto set = call(Op::semget, 0, 1, 0600);
    const auto queue = call(Op::msgget, 0, 0600);
    expect(set > 0 && queue > 0);
    for (bool sem : {true, false})
    {
        const auto pid = create(kernel);
        auto& process = *kernel.scheduler().find(pid);
        auto& thread = process.leader();
        caught(kernel, pid, 10, true);
        std::memset(user(read_at), 0, 32);
        user(read_at)[2] = user(read_at)[3] = std::byte{255};
        enter(kernel, pid, pid, number(sem ? Op::semop : Op::msgrcv), sem ? set : queue, read_at, 1);
        expect(thread.syscall_pending && thread.state == sched::ProcessState::blocked && bound(kernel, pid));
        enqueue(kernel, pid, pid, 10);
        expect(native::private_terminal_signal_ready(kernel, process, thread));
        expect(native::private_terminal_signal_complete(kernel, process, thread));
        expect(!thread.syscall_pending && result_of(kernel, pid, pid) == -4 && !service.waiter(pid, pid));
        release(kernel, pid);
    }
    const auto peer_pid = fork(kernel, owner);
    std::memset(user(read_at), 0, 32);
    user(read_at)[2] = user(read_at)[3] = std::byte{255};
    for (auto& w : service.waits)
    {
        w.order = ++service.order;
        w.done = true;
    }
    expect(call(Op::semop, set, read_at, 1) == -12);
    for (auto& w : service.waits)
    {
        expect(w.done);
        w.order = 0;
    }
    const auto removed = call(Op::semget, 0, 1, 0600);
    enter(kernel, peer_pid, peer_pid, number(Op::semop), removed, read_at, 1);
    expect(call(Op::semctl, removed, 0, 0) == 0);
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == -43);
    user(read_at)[14] = std::byte{1};
    enter(kernel, peer_pid, peer_pid, number(Op::semtimedop), set, read_at, 1, read_at + 6);
    expect(service.waiter(peer_pid, peer_pid) != nullptr);
    kernel.scheduler().expire_wait_deadlines(mock::now + 10);
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == -11 && !service.waiter(peer_pid, peer_pid));
    enter(kernel, peer_pid, peer_pid, number(Op::semop), set, read_at, 1);
    expect(call(Op::semctl, set, 0, 14) == 1);
    expect(call(Op::semctl, set, 0, 16, 1) == 0);
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == 0 && call(Op::semctl, set, 0, 12) == 0);
    enter(kernel, peer_pid, peer_pid, number(Op::msgrcv), queue, read_at, 1);
    expect(service.waiter(peer_pid, peer_pid) != nullptr);
    std::memset(user(read_at), 0, 16);
    user(read_at)[0] = std::byte{7};
    user(read_at)[8] = std::byte{113};
    expect(call(Op::msgsnd, queue, read_at, 1) == 0);
    caught(kernel, peer_pid, 10, true);
    enqueue(kernel, peer_pid, peer_pid, 10);
    auto& peer_process = *kernel.scheduler().find(peer_pid);
    expect(!native::private_terminal_signal_ready(kernel, peer_process, peer_process.leader()));
    native::private_signal_queue(peer_process.leader())->discard(10);
    user(read_at)[8] = std::byte{};
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == 1 && user(read_at)[8] == std::byte{113});
    constexpr auto wire = lu::SysvWire::target<lu::Profile::x86_64>();
    expect(call(Op::msgctl, queue, 2, read_at + 128) == 0);
    wire.store(reinterpret_cast<u8*>(user(read_at + 128)) + wire.qbytes(), 1, 8);
    expect(call(Op::msgctl, queue, 1, read_at + 128) == 0);
    expect(call(Op::msgsnd, queue, read_at, 1) == 0);
    user(read_at)[8] = std::byte{63};
    enter(kernel, peer_pid, peer_pid, number(Op::msgsnd), queue, read_at, 1);
    expect(service.waiter(peer_pid, peer_pid) != nullptr);
    user(read_at)[8] = std::byte{};
    expect(call(Op::msgrcv, queue, read_at, 1) == 1 && user(read_at)[8] == std::byte{113});
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == 0);
    expect(call(Op::msgrcv, queue, read_at, 1) == 1 && user(read_at)[8] == std::byte{63});
    enter(kernel, peer_pid, peer_pid, number(Op::msgrcv), queue, read_at, 1);
    expect(call(Op::msgctl, queue, 0) == 0);
    resume(kernel, peer_pid, peer_pid);
    expect(result_of(kernel, peer_pid, peer_pid) == -43);
    std::memset(user(read_at), 0, 6);
    user(read_at)[2] = std::byte{1};
    user(read_at)[5] = std::byte{16};
    enter(kernel, peer_pid, peer_pid, number(Op::semop), set, read_at, 1);
    expect(call(Op::semctl, set, 0, 12) == 1);
    raw_exit(kernel, peer_pid, peer_pid, 0);
    expect(call(Op::semctl, set, 0, 12) == 0);
    CHECK(kernel.scheduler().wait_process(owner, peer_pid));
    expect(call(Op::semctl, set, 0, 0) == 0);

    CHECK(native::shared_files.bind(native::page_pool));
    const auto before = native::page_pool.charged();
    for (usize i = 0; i < 3; ++i)
    {
        native::SharedMemoryFilesFaultProbe::fail_after(i);
        expect(call(Op::shmget, 5, 3 * 4096, 01600) == -12);
        expect(!service.pages && native::page_pool.charged() == before);
        expect(call(Op::shmget, 5, 0, 0) == -2);
    }
    native::SharedMemoryFilesFaultProbe::fail_after(~usize{});
    const auto id = call(Op::shmget, 0, 5000, 0600);
    expect(id > 0 && service.pages == 2);
    mock::fail_update = true;
    expect(call(Op::shmat, id) == -12);
    mock::fail_update = false;
    auto* s = service.segments.find(id);
    expect(s && !s->pending && !s->attached);
    const auto base = call(Op::shmat, id);
    expect(base > 0 && s->attached == 1);
    expect(call(Op::shmat, id, base, 0) == -22);
    mock::fail_update = true;
    expect(call(Op::shmat, id, base, 040000) == -12 && s->attached == 1 && !s->pending);
    mock::fail_update = false;
    expect(call(Op::shmat, id, base + 1, 070000) == base && s->attached == 1);
    auto& resources = kernel.scheduler().find(owner)->resources();
    expect(!native::native_mprotect(resources, base, 4096, posix::prot_READ | posix::prot_WRITE));
    activate(kernel, owner, owner);
    mock::spaces_enabled = false;
    bool complete = true;
    expect(native::dispatch(kernel, owner, {OK_SYS_FORK, {}}, complete) < 0 && complete);
    mock::spaces_enabled = true;
    expect(s->attached == 1 && !s->pending);
    const auto child = fork(kernel, owner);
    expect(s->attached == 2);
    const auto* frame = resources.native_pages.frame(native::record_at(resources.native_pages, base));
    const auto& child_pages = kernel.scheduler().find(child)->resources().native_pages;
    expect(frame && frame->address == child_pages.frame(native::record_at(child_pages, base))->address);
    expect(call(Op::shmctl, id, 0) == 0 && s->removed());
    expect(call(Op::shmdt, base) == 0 && s->attached == 1);
    expect(call(Op::shmdt, base) == -22);
    release(kernel, child);
    expect(!service.segments.find(id) && !service.pages);
    expect(native::page_pool.charged() == before);
    release(kernel, owner);
}
