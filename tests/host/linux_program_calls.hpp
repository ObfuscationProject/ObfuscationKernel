#pragma once

// Uses the register and memory model of linux_file_io_equivalence_tests.
struct BlockingDriver final : ModuleFileOperations
{
    void release(ModuleFile&) override
    {
    }

    i64 read(ModuleFile&, const ModuleCall&, uptr, usize, u64&) override
    {
        CHECK(!smp::kernel_lock.owned_by_current_cpu());
        return 1;
    }

    i64 ioctl(ModuleFile&, const ModuleCall&, u32, uptr) override
    {
        CHECK(!smp::kernel_lock.owned_by_current_cpu());
        return 37;
    }

    i64 mmap(ModuleFile&, const ModuleCall&, const ModuleMapRequest&, ModuleMapping&) override
    {
        CHECK(!smp::kernel_lock.owned_by_current_cpu());
        return -19;
    }
};

template <lu::Profile P>
void program_calls(Model<P>& model, sched::ProcessControlBlock& process)
{
    using O = lu::Operation;
    using C = lu::Codec<P>;
    using M = lu::UnixMessageCodec<P>;
    using U = lu::UdpConstants<P>;
    constexpr bool mips = P == lu::Profile::mips || P == lu::Profile::mips64;
    auto& kernel = model.kernel;
    auto& scheduler = kernel.scheduler();
    auto& service = kernel.posix();
    auto& t = model.thread();
    const auto pid = model.pid;
    const auto call = [&](O op, std::array<u64, 6> args) { return model.locked(model.frame(op, args)); };
    const auto raw = [&](u32 number, std::array<u64, 6> args)
    {
        auto frame = model.frame(O::read, args);
        frame.registers[model.number_slot] = number;
        return frame;
    };
    const auto bytes = [&](uptr at, usize length)
    { return std::span<u8>{reinterpret_cast<u8*>(mock::memory.data() + at - hw::user_begin), length}; };
    const auto put = [&](uptr at, u64 value, usize length = M::word_bytes) { M::store(bytes(at, length), value); };
    const auto get = [&](uptr at, usize length = M::word_bytes) { return M::load(bytes(at, length)); };
    constexpr auto clock_read = C::syscall_number(O::clock_gettime64) ? O::clock_gettime64 : O::clock_gettime;
    constexpr usize time_word = clock_read == O::clock_gettime64 ? 8 : M::word_bytes;
    for (const u32 clock : {4, 6, 7})
    {
        CHECK(
            !call(clock_read, {clock, output}) && get(output, time_word) == 3
            && get(output + time_word, time_word) == 42
        );
    }
    CHECK(call(clock_read, {5, output}) == -5);
    CHECK(call(clock_read, {99, output}) == -22);

    struct Entropy final : driver::EntropySource
    {
        Status fill(std::span<std::byte> out) override
        {
            for (auto& byte : out)
            {
                byte = std::byte{0xa7};
            }
            return {};
        }
    } entropy;

    auto* source = service.entropy_source();
    service.set_entropy_source(&entropy);
    for (u32 flags : {2, 3, 4, 5})
    {
        put(output, 0);
        CHECK(call(O::getrandom, {output, 4, flags}) == 4 && get(output, 4) == 0xa7a7a7a7);
    }
    CHECK(call(O::getrandom, {output, 0, 6}) == -22 && call(O::getrandom, {output, 1, 8}) == -22);
    service.set_entropy_source(source);

    constexpr auto map = C::syscall_number(O::mmap2) ? O::mmap2 : O::mmap;
    constexpr u32 map_flags = 2 | (mips ? 0x40800u : 0x20020u);
    constexpr usize size = 1024 * 1024;
    const auto arena = call(map, {0, size, 0, map_flags, 9, 4096});
    CHECK(arena > 0);
    const auto start = static_cast<u64>(arena);
    CHECK(call(map, {start, size, 0, map_flags | 0x100000, 0, 0}) == -17);
    CHECK(call(O::mprotect, {start, 0, 1}) == 0 && call(O::mprotect, {start + 1, 0, 1}) == -22);
    {
        auto source = kernel_proc_source(kernel);
        static fs::FileBuffer buffer;
        auto read = [&](fs::ProcDetail item)
        {
            buffer.size = 0;
            fs::ProcText text(buffer, 0, 4096);
            CHECK(source.detail(source.context, pid, item, text));
            return std::string_view(reinterpret_cast<const char*>(buffer.data.data()), buffer.size);
        };
        CHECK(read(fs::ProcDetail::limits).find("Max open files") != std::string_view::npos);
        CHECK(read(fs::ProcDetail::maps).find("---p") != std::string_view::npos);
        const auto areas = read(fs::ProcDetail::smaps);
        CHECK(areas.find("---p") != std::string_view::npos && areas.find("\nRss: ") != std::string_view::npos);
        CHECK(areas.find("\nPrivate_Dirty: ") != std::string_view::npos);
        CHECK(read(fs::ProcDetail::mountinfo).starts_with("0 0 0:0 / / rw - ramfs "));
        auto& v = process.resources().vectors;
        const auto saved = v;
        v.environment = input;
        v.environment_bytes = 4;
        std::memcpy(bytes(input, 4).data(), "A=B", 4);
        CHECK(read(fs::ProcDetail::environ) == std::string_view("A=B", 4));
        v.auxiliary_bytes = 1;
        v.auxiliary[0] = 42;
        const auto auxv = read(fs::ProcDetail::auxv);
        CHECK(auxv.size() == 1 + 12 * sizeof(uptr) && auxv[0] == '*' && auxv.back() == 0);
        v = saved;
    }
    CHECK(call(O::munmap, {start, size}) == 0);
    CHECK(call(O::clone, {0x50f00 | 0x20000}) == -22);
    CHECK(call(O::clone, {0x50f00 | 0x20000000}) == -22);
    CHECK(call(O::clone, {0x50f00 | 0x101000}) == -22);
    CHECK(model.locked(raw(lu::DesktopCodec<P>::epoll_pwait, {77, output, 0x7fffffff, 0})) == -22);

    constexpr u32 pwait2 = P == lu::Profile::mips ? 4441 : P == lu::Profile::mips64 ? 5441 : 441;
    put(record, 0, 8);
    put(record + 8, 1000000000, 8);
    CHECK(model.locked(raw(pwait2, {~0u, output, 1, record})) == -22);
    CHECK(model.locked(raw(pwait2, {~0u, output, 1, 1})) == -14);
    put(record + 8, 0, 8);
    CHECK(model.locked(raw(pwait2, {~0u, output, 1, record})) == -9);
    CHECK(model.locked(raw(pwait2, {~0u, output, 1, 0})) == -9);

    const auto saved = process.credentials();
    const auto limits = process.resources().limits;
    process.set_credentials(user::root_credentials());
    const auto resource = mips ? 8u : 6u;
    put(record, 0, 8);
    put(record + 8, 32, 8);
    CHECK(call(O::prlimit64, {0, resource, record, output}) == 0 && !process.resources().limits.tasks.current);
    CHECK(!scheduler.exceeds_nproc(process, true));
    CHECK(call(C::syscall_number(O::setuid32) ? O::setuid32 : O::setuid, {19001}) == 0);
    CHECK(scheduler.fork_process(pid).status().code() == StatusCode::would_block);
    if (C::syscall_number(O::fork))
    {
        CHECK(call(O::fork, {}) == -11);
    }
    CHECK(call(O::clone, {mips ? 18u : 17u}) == -11);
    CHECK(call(O::clone, {user::linux_bootstrap::clone_flags::shared_group}) == -11);
    CHECK(call(O::clone, {0x50f00}) == -11); // Go's raw clone reaches task admission.
    {
        auto clone3 = [&](u64 count) { return model.locked(raw(lu::LinuxNumbers<P>::clone3, {input, count})); };
        std::memset(bytes(input, 96).data(), 0, 96);
        CHECK(clone3(63) == -22 && clone3(4097) == -7);
        put(input + 88, 1, 8);
        CHECK(clone3(96) == -7);
        put(input, 0x50f00, 8);
        put(input + 40, stack, 8);
        CHECK(clone3(88) == -22);
        put(input + 48, 128, 8);
        CHECK(clone3(88) == -11);
        put(input, 0x411100, 8);
        CHECK(clone3(88) == -22);
        put(input, 0x4100, 8);
        put(input + 32, mips ? 18 : 17, 8);
        CHECK(clone3(64) == -11);
    }
    CHECK(call(O::execve, {0, 0, 0}) == -11);
    CHECK(call(O::execveat, {0, 0, 0, 0, 0}) == -11);
    put(record, 1, 8);
    CHECK(call(O::prlimit64, {0, resource, record, output}) == 0 && !get(output, 8));
    CHECK(call(O::execve, {0, 0, 0}) != -11 && !process.resources().nproc_exceeded);
    put(record, 0, 8);
    CHECK(call(O::prlimit64, {0, resource, record}) == 0);
    CHECK(call(O::execve, {0, 0, 0}) != -11);
    put(record, 2, 8);
    CHECK(call(O::prlimit64, {0, resource, record}) == 0);
    const auto peer = scheduler.create_thread(pid, t.context);
    CHECK(peer && scheduler.fork_process(pid).status().code() == StatusCode::would_block);
    const auto proc = kernel_proc_source(kernel);
    fs::ProcProcess current{};
    CHECK(proc.task(proc.context, pid, pid, current) && current.pid == pid && current.tid == peer.value());
    CHECK(scheduler.exit_thread(pid, peer.value()));
    CHECK(!proc.task(proc.context, pid, pid, current));
    CHECK(!scheduler.exceeds_nproc(process, true));

    CHECK(call(O::prctl, {1, ~0u}) == -22);
    CHECK(!call(O::prctl, {1, 10}) && !call(O::prctl, {2, output}) && get(output, 4) == 10);
    CHECK(call(O::prctl, {2, 1}) == -14 && !call(O::prctl, {1, 0}));
    const auto flags = t.no_new_privs;
    CHECK(!call(O::prctl, {39}));
    CHECK(call(O::prctl, {38, 1, 0, 0, 1}) == -22);
    CHECK(!call(O::prctl, {38, 1}) && call(O::prctl, {39}) == 1 && call(O::prctl, {38, 0}) == -22);
    process.set_command("/bin/worker", "other");
    auto executable = proc.executable(proc.context, pid);
    CHECK(executable && executable.value().view() == "/bin/worker");
    const auto child = scheduler.fork_process(pid, false);
    CHECK(child && scheduler.staged_fork(pid, child.value())->leader().no_new_privs);
    CHECK(scheduler.staged_fork(pid, child.value())->executable() == "/bin/worker");
    CHECK(scheduler.discard_fork(pid, child.value()));
    t.no_new_privs = flags;
    CHECK(call(O::set_tid_address, {input}) > 0 && !call(O::prctl, {40, output}) && get(output) == input);
    t.tls.clear_tid_address = 0;
    process.resources().limits = limits;

    std::array<u16, sched::descriptions_per_uid> held{};
    for (auto& id : held)
    {
        const auto claim = scheduler.allocate_description({});
        CHECK(claim);
        id = claim.value();
    }
    CHECK(scheduler.allocate_description({}).status().code() == StatusCode::process_file_limit);
    process.set_credentials({.uid = 19002, .euid = 19002});
    auto other = scheduler.allocate_description({});
    CHECK(other);
    scheduler.discard_description(other.value());
    process.set_credentials({.uid = 19001, .euid = 19001});
    for (const auto id : held)
    {
        scheduler.discard_description(id);
    }
    auto restored = scheduler.allocate_description({});
    CHECK(restored);
    scheduler.discard_description(restored.value());
    process.set_credentials(saved);

    constexpr u32 close_range = P == lu::Profile::mips ? 4436 : P == lu::Profile::mips64 ? 5436 : 436;
    constexpr u32 unnamed = 020000000 | lu::OpenCodec<P>::directory;
    std::memcpy(bytes(input, 2).data(), "/", 2);
    CHECK(call(O::openat, {0, input, unnamed | 2, 0600}) == -95);
    CHECK(call(O::openat, {0, input, unnamed, 0600}) == -22);
    CHECK(call(O::openat, {0, 1, unnamed | 2, 0600}) == -14);
    auto file = service.open("/program-call", posix::o_CREAT | posix::o_RDWR, 0600);
    CHECK(file);
    const u64 fd = file.value();
    constexpr u32 set_close = mips ? 0x6601 : P == lu::Profile::ppc ? 0x20006601 : 0x5451;
    constexpr u32 clear_close = mips ? 0x6602 : P == lu::Profile::ppc ? 0x20006602 : 0x5450;
    CHECK(!call(O::ioctl, {fd, set_close}) && process.fd_table().entry(fd)->close_on_exec);
    CHECK(!call(O::ioctl, {fd, clear_close}) && !process.fd_table().entry(fd)->close_on_exec);
    CHECK(call(O::ioctl, {~0u, set_close}) == -9);
    put(record, 0, 1);
    CHECK(call(O::statx, {fd, record, posix::at_EMPTY_PATH, 0x17ff, output}) == 0);
    CHECK((get(output, 4) & 0x17ff) == 0x17ff && get(output + 144, 8) == process.fd_table().entry(fd)->open->mount_id);
    CHECK(call(O::statx, {fd, record, posix::at_EMPTY_PATH, 0x80000000, output}) == -22);
    auto directory = service.open("/", posix::o_RDONLY, 0);
    CHECK(directory && call(O::copy_file_range, {static_cast<u64>(directory.value()), 0, fd, 0, 1, 0}) == -21);
    CHECK(service.close(directory.value()));
    CHECK(call(O::faccessat2, {fd, record, 4, 0x1200}) == 0);
    CHECK(call(O::faccessat2, {fd, record, 8, 0x1000}) == -22);
    CHECK(call(O::faccessat2, {fd, record, 0, 0x8000}) == -22);
    CHECK(call(O::renameat2, {0, record, 0, record, 2}) == -22);
    CHECK(call(O::renameat2, {0, record, 0, record, 4}) == -22);
    {
        constexpr auto control = C::syscall_number(O::fcntl64) ? O::fcntl64 : O::fcntl;
        constexpr usize owner = P == lu::Profile::i386 ? 20 : 24;
        std::memset(bytes(record, 32).data(), 0, 32);
        put(record, 1, 2);
        put(record + owner, 1, 4);
        CHECK(call(control, {fd, 37, record}) == -22);
        put(record + owner, 0, 4);
        auto held = service.open("/program-call", posix::o_RDWR, 0);
        CHECK(held && !call(control, {static_cast<u64>(held.value()), 38, record}));
        auto dup = service.duplicate(held.value());
        CHECK(dup && service.close(held.value()));
        CHECK(call(control, {fd, 37, record}) == -11);
        CHECK(!call(control, {fd, 36, record}) && get(record + owner, 4) == 0xffffffff);
        CHECK(service.close(dup.value()));
        put(record + owner, 0, 4);
        CHECK(!call(control, {fd, 36, record}) && get(record, 2) == 2);
    }
    {
        auto pipe = service.pipe();
        CHECK(pipe);
        const u64 reader = pipe.value()[0], writer = pipe.value()[1];
        auto splice = [&](u64 from, u64 off, u64 to, u64 at, u64 flags = 2)
        { return model.locked(raw(lu::LinuxNumbers<P>::splice, {from, off, to, at, 4, flags})); };
        CHECK(splice(reader, record, fd, 0) == -29 && splice(fd, 0, writer, record) == -29);
        CHECK(splice(fd, 0, fd, 0) == -22 && splice(reader, 0, fd, 0, 16) == -22);
        CHECK(splice(reader, 0, fd, 0) == -11);
        put(input, 0x41424344, 4);
        CHECK(service.pwrite(fd, std::as_bytes(bytes(input, 4)), 0).value() == 4);
        put(record, 0, 8);
        CHECK(splice(fd, record, writer, 0, 15) == 4 && get(record, 8) == 4);
        const auto channel = process.fd_table().entry(writer)->open->pipe;
        const auto before = scheduler.wake_sequence(sched::ThreadWaitReason::pipe_write, channel);
        CHECK(splice(reader, 0, fd, record) == 4 && get(record, 8) == 8);
        CHECK(scheduler.wake_sequence(sched::ThreadWaitReason::pipe_write, channel) != before);
        CHECK(
            service.pread(fd, std::as_writable_bytes(bytes(output, 4)), 4).value() == 4 && get(output, 4) == 0x41424344
        );
        CHECK(service.close(reader) && service.close(writer));
        CHECK(service.fallocate(fd, 17, 1, 2));
        CHECK(
            service.pread(fd, std::as_writable_bytes(bytes(output, 4)), 0).value() == 4 && get(output, 4) == 0x41000044
        );
    }
    CHECK(model.locked(raw(close_range, {fd + 1, fd, 0})) == -22);
    CHECK(model.locked(raw(close_range, {fd, ~0u, 8})) == -22);
    CHECK(model.locked(raw(close_range, {fd, ~0u, 4})) == 0 && process.fd_table().entry(fd)->close_on_exec);
    CHECK(model.locked(raw(close_range, {fd, ~0u, 2})) == 0 && !service.pin(fd));
    CHECK(model.locked(raw(close_range, {~0u, ~0u, 0})) == 0);
    CHECK(service.unlink("/program-call"));
    std::memset(bytes(input, 251).data(), 'x', 250);
    put(input + 250, 0, 1);
    CHECK(model.locked(raw(lu::MemfdCodec<P>::number, {input, 0})) == -22);
    put(input + 249, 0, 1);
    for (u32 flag : {8u, 16u, 24u})
    {
        CHECK(model.locked(raw(lu::MemfdCodec<P>::number, {input, flag | 3})) == -22);
    }
    CHECK(model.locked(raw(lu::MemfdCodec<P>::number, {input, 4})) == -95);
    const auto memfd = model.locked(raw(lu::MemfdCodec<P>::number, {input, 3}));
    CHECK(memfd >= 0 && process.fd_table().entry(memfd)->close_on_exec);
    const auto shared_fd = static_cast<u64>(memfd);
    CHECK(service.pwrite(memfd, std::as_bytes(bytes(input, 4)), 0).value() == 4);
    put(record, 0, 8);
    put(record + 8, 2, 8);
    CHECK(call(O::copy_file_range, {shared_fd, record, shared_fd, record + 8, 4, 0}) == -22);
    put(record + 8, 4, 8);
    CHECK(call(O::copy_file_range, {shared_fd, record, shared_fd, record + 8, 8, 0}) == 4);
    CHECK(service.fallocate(memfd, 3, 1, 2));
    CHECK(
        service.pread(memfd, std::as_writable_bytes(bytes(output, 4)), 0).value() == 4 && get(output, 4) == 0x78000078
    );
    CHECK(get(record, 8) == 4 && get(record + 8, 8) == 8 && service.close(memfd));
    CHECK(model.locked(raw(lu::MemfdCodec<P>::number, {input, 4})) == -95);
    CHECK(model.locked(raw(lu::MemfdCodec<P>::number, {input, 0x18})) == -22);

    BlockingDriver driver;
    auto module = fs::kernel_module_files.create_anonymous(0, driver, nullptr, OK_O_RDWR, "m");
    CHECK(module);
    const auto handle = fs::kernel_module_files.handle_of(module.value());
    CHECK(handle);
    auto installed = service.install_module_file(handle.value(), posix::o_RDWR, false);
    CHECK(installed);
    const u64 module_fd = installed.value();
    {
        const smp::BklGuard guard;
        t.module_read = handle.value();
        t.module_fd = installed.value();
        native::SyscallRoute route{};
        CHECK(native::resume_module_read(kernel, process, t, route) && native::binds_route_pin(route));
        const posix::PosixService::FileBinding binding(service, module_fd, &*route.pinned);
        CHECK(call(O::read, {module_fd, input, 1}) == 1);
        CHECK(call(O::ioctl, {module_fd, 1}) == 37);
        CHECK(call(C::syscall_number(O::mmap2) ? O::mmap2 : O::mmap, {0, 4096, 1, 1, module_fd, 0}) == -19);
        CHECK(smp::kernel_lock.owned_by_current_cpu());
        t.module_read = {};
    }
    const auto sibling = scheduler.create_thread(pid, t.context);
    CHECK(sibling);
    {
        auto io = model.route(model.frame(O::ioctl, {module_fd, 1}));
        CHECK(io.free && native::binds_route_pin(io));
        auto socket = kernel.native_tcp_operations().open(pid);
        CHECK(socket);
        const u64 replaced = socket.value();
        auto waiting = model.route(model.frame(O::read, {replaced, input, 1}));
        CHECK(!waiting.free && waiting.family == smp::KernelFamily::net);
        CHECK(service.duplicate_to(installed.value(), socket.value()));
        {
            const smp::BklGuard guard;
            native::recheck_socket_route(kernel, process, waiting);
            CHECK(waiting.family == smp::KernelFamily::fd && native::binds_route_pin(waiting));
            const posix::PosixService::FileBinding binding(service, replaced, &*waiting.pinned);
            CHECK(call(O::read, {replaced, input, 1}) == 1);
        }
        CHECK(service.close(socket.value()));
        CHECK(service.close(installed.value()));
        const posix::PosixService::FileBinding binding(service, module_fd, &*io.pinned);
        CHECK(call(O::ioctl, {module_fd, 1}) == 37);
    }
    CHECK(scheduler.exit_thread(pid, sibling.value()));

    constexpr usize profile = static_cast<usize>(P);
    const auto supports = native::TcpImmediateRuntime::supports<P>;
    for (auto option : {3u, 4u, 5u, 6u, 11u, 12u, 18u})
    {
        CHECK(supports(6, 6, option));
    }
    for (auto protocol : {6u, 17u})
    {
        CHECK(!supports(protocol, lu::tcp_sol_socket[profile], mips ? 0x80 : 13));
        CHECK(supports(protocol, lu::tcp_sol_socket[profile], mips ? 0x200 : 15));
    }
    CHECK(supports(17, 0, 8));
    const auto socket = [&](u32 domain, u32 type)
    { return model.locked(raw(lu::tcp_socket_numbers[profile], {domain, type | U::sock_cloexec, 0})); };
    auto unix_fd = socket(1, U::sock_dgram);
    CHECK(unix_fd >= 0);
    std::memcpy(bytes(record, 3).data(), "lo", 3);
    CHECK(!call(O::ioctl, {static_cast<u64>(unix_fd), 0x8933, record}) && get(record + 16, 4) == 2);
    CHECK(!call(O::ioctl, {static_cast<u64>(unix_fd), 0x8910, record}) && get(record, 1) == 'l');
    CHECK(service.close(unix_fd));
    const auto opened = socket(16, 3);
    CHECK(opened >= 0);
    const u64 route = opened;
    {
        using D = lu::DesktopCodec<P>;
        using T = native::TcpTimeout<P>;
        constexpr auto stride = M::header_bytes + M::word_bytes;
        constexpr auto numbers = lu::batch_numbers<P>;
        const auto run = [&](u32 number, std::array<u64, 6> args)
        {
            const auto frame = raw(number, args);
            CHECK(!model.route(frame).free);
            t.native_frame = frame;
            bool complete = true;
            const auto result = native::batch_messages<P>(kernel, process, t, native::linux_udp_operations(), complete);
            CHECK(complete);
            return result;
        };
        const auto name = record + 64;
        std::memset(bytes(name, 16).data(), 0, 16);
        put(name, 16, 2);
        CHECK(!model.locked(raw(lu::tcp_bind_numbers[profile], {route, name, 12})));
        put(record, 12, 4);
        CHECK(!model.locked(raw(lu::tcp_getsockname_numbers[profile], {route, name, record})));
        CHECK(get(name + 4, 4) == pid);
        put(name + 4, 0, 4);
        CHECK(!model.locked(raw(lu::tcp_connect_numbers[profile], {route, name, 12})));
        const auto option = [&](bool set, u32 level, u32 option, u64 length)
        {
            auto frame =
                raw(set ? lu::tcp_setsockopt_numbers[profile] : lu::tcp_getsockopt_numbers[profile],
                    {route, level, option, input, length});
            CHECK(native::linux_tcp_direct_call<P>(frame, scheduler, process) == lu::TcpCall::none);
            return model.locked(frame);
        };
        for (u32 o : {10, 11, 12})
        {
            // CAP_ACK, EXT_ACK and GET_STRICT_CHK are integer toggles.
            for (u32 enabled : {1, 0})
            {
                put(input, enabled, 4);
                CHECK(!option(true, 270, o, 4));
                put(record, 4, 4);
                put(input, 2, 4);
                CHECK(!option(false, 270, o, record) && get(input, 4) == enabled);
            }
        }
        const u32 level = lu::tcp_sol_socket[profile];
        for (u32 o : {lu::tcp_so_sndbuf[profile], lu::tcp_so_rcvbuf[profile]})
        {
            put(input, 2048, 4);
            CHECK(option(true, level, o, 3) == -22 && !option(true, level, o, 4));
            put(record, 4, 4);
            CHECK(!option(false, level, o, record) && get(input, 4) == 4096);
        }
        put(input, 0);
        put(input + M::word_bytes, 1000000);
        CHECK(option(true, level, T::receive_legacy, 2 * M::word_bytes) == -33);
        put(input + M::word_bytes, 5000);
        CHECK(!option(true, level, T::receive_legacy, 2 * M::word_bytes));
        put(record, 16, 4);
        CHECK(!option(false, level, 66, record) && get(input + 8, 8) == 5000);
        const auto epoll = model.locked(raw(D::epoll_create1, {}));
        CHECK(epoll >= 0);
        const auto id = service.pin(route).id();
        CHECK(scheduler.epoll_control(service.pin(epoll).id(), 1, id, route, 1, 19));
        const auto ready = [&](bool readable)
        {
            native::PollWait wait;
            wait.pid = pid;
            wait.linux_events = true;
            wait.count = 1;
            wait.fds[0] = {static_cast<i32>(route), 5, 0};
            wait.descriptions[0] = id;
            CHECK(native::poll_ready(kernel, wait).value() == 1 && wait.fds[0].revents == (readable ? 5 : 4));
            wait.select({});
            wait.sets.interests[0].set(route);
            wait.sets.interests[1].set(route);
            CHECK(native::poll_ready(kernel, wait).value() == 1 + usize{readable});
            CHECK(wait.ready_sets[0].test(route) == readable && wait.ready_sets[1].test(route));
            CHECK(model.locked(raw(D::epoll_pwait, {static_cast<u64>(epoll), output + 4096, 1, 0})) == readable);
        };
        ready(false);
        std::memset(bytes(input, 1024).data(), 0, 1024);
        const auto prepare = [&](usize i, bool receive, usize length)
        {
            const auto h = input + i * stride, v = input + 256 + 64 * i,
                       data = receive ? output + i * 1024 : input + 512 + 32 * i;
            put(h, name);
            put(h + M::name_length_offset, 12, 4);
            put(h + M::vectors_offset, v);
            put(h + M::vector_count_offset, 2);
            put(v, data);
            put(v + M::word_bytes, std::min<usize>(length, 7));
            put(v + 2 * M::word_bytes, data + 7);
            put(v + 3 * M::word_bytes, length > 7 ? length - 7 : 0);
            if (!receive)
            {
                put(data, 20, 4);
                put(data + 4, i ? 22 : 18, 2);
                put(data + 6, 0x301, 2);
                put(data + 8, 100 + i, 4);
            }
        };
        prepare(0, false, 20);
        CHECK(run(M::numbers.sendmsg, {route, input, 0}) == 20);
        ready(true);
        prepare(0, true, 0);
        auto length = run(M::numbers.recvmsg, {route, input, 34});
        CHECK(length > 20 && get(input + M::flags_offset, 4) == 32);
        prepare(0, true, 16);
        CHECK(run(M::numbers.recvmsg, {route, input, 2}) == 16 && get(input + M::flags_offset, 4) == 32);
        CHECK(get(output + 12, 4) == pid && get(name, 2) == 16 && get(name + 4, 4) == 0);
        prepare(0, true, 1024);
        CHECK(run(M::numbers.recvmsg, {route, input, 0}) == length && !get(input + M::flags_offset, 4));
        CHECK(run(M::numbers.recvmsg, {route, input, 64}) == -11);
        ready(false);
        for (usize i = 0; i < 2; ++i)
        {
            prepare(i, false, 20);
        }
        CHECK(run(numbers.send, {route, input, 2, 0}) == 2 && get(input + stride + M::header_bytes, 4) == 20);
        for (usize i = 0; i < 2; ++i)
        {
            prepare(i, true, 1024);
        }
        const auto receive = numbers.time64 ? numbers.time64 : numbers.receive;
        CHECK(run(receive, {route, input, 2, 64}) == 2);
        CHECK(get(output + 8, 4) == 100 && get(output + 1032, 4) == 101);
        CHECK(
            get(input + M::header_bytes, 4) == static_cast<u64>(length) && get(input + stride + M::header_bytes, 4) > 20
        );
        CHECK(run(receive, {route, input, 2, 64}) == -11);
        prepare(0, false, 20);
        CHECK(run(lu::tcp_writev_numbers[profile], {route, input + 256, 2}) == 20);
        CHECK(run(lu::tcp_read_numbers[profile], {route, output, 1024}) == length);
        CHECK(run(lu::tcp_write_numbers[profile], {route, input + 512, 20}) == 20);
        prepare(0, true, 1024);
        CHECK(run(lu::tcp_readv_numbers[profile], {route, input + 256, 2}) == length);
        t.native_frame = raw(M::numbers.recvmsg, {route, input, 0});
        bool complete = true;
        CHECK(native::batch_messages<P>(kernel, process, t, native::linux_udp_operations(), complete) == -11);
        auto wait = scheduler.wait_snapshot(process, t);
        CHECK(!complete && wait.active && t.batch_installation && t.batch_socket_deadline);
        scheduler.cancel_current_wait(wait.ticket);
        scheduler.settle_wait_links(0);
        t.batch_installation = t.batch_socket_deadline = 0;
        // A full subscriber must not steal ACK space or another listener's events.
        auto& nic = kernel.network_interface();
        if (!nic.configured())
        {
            CHECK(nic.configure({.mac = {2, 0, 0, 0, 0, 1}, .ipv6 = false}));
        }
        const auto subscriber = socket(16, 3);
        CHECK(subscriber >= 0);
        const auto subscribe = [&](u64 fd, u32 mask)
        {
            put(name + 4, 0, 4);
            put(name + 8, mask, 4);
            CHECK(!model.locked(raw(lu::tcp_bind_numbers[profile], {fd, name, 12})));
            put(record, 12, 4);
            CHECK(!model.locked(raw(lu::tcp_getsockname_numbers[profile], {fd, name, record})));
            CHECK(get(name + 8, 4) == mask && get(name + 4, 4));
        };
        subscribe(subscriber, 1);
        subscribe(route, 1);
        const auto credentials = process.credentials();
        process.set_credentials(user::root_credentials());
        for (usize i = 0; i < 18; ++i)
        {
            std::memset(bytes(input + 512, 32).data(), 0, 32);
            put(input + 512, 32, 4);
            put(input + 516, 16, 2);
            put(input + 518, 5, 2);
            put(input + 520, 50 + i, 4);
            put(input + 532, 1, 4);
            put(input + 536, i % 2, 4);
            put(input + 540, 1, 4);
            CHECK(run(lu::tcp_write_numbers[profile], {route, input + 512, 32}) == 32);
            CHECK(run(lu::tcp_read_numbers[profile], {route, output, 128}) == 36 && get(output + 16, 4) == 0);
            ready(true);
            prepare(0, true, 128);
            CHECK(run(M::numbers.recvmsg, {route, input, 64}) > 32);
            CHECK(get(name + 8, 4) == 1 && !get(output + 8, 8) && get(output + 4, 2) == 16);
            ready(false);
        }
        // Both transitions are visible even though the final link state is unchanged.
        std::memcpy(bytes(input + 544, 32).data(), bytes(input + 512, 32).data(), 32);
        put(input + 536, 0, 4);
        put(input + 552, 99, 4);
        CHECK(run(lu::tcp_write_numbers[profile], {route, input + 512, 64}) == 64);
        CHECK(run(M::numbers.recvmsg, {route, input, 64}) > 32 && get(name + 8, 4) == 1 && !(get(output + 24, 4) & 1));
        CHECK(
            run(M::numbers.recvmsg, {route, input, 64}) == 72 && !get(name + 8, 4) && !get(output + 16, 4)
            && !get(output + 52, 4)
        );
        CHECK(run(M::numbers.recvmsg, {route, input, 64}) > 32 && get(name + 8, 4) == 1 && (get(output + 24, 4) & 1));
        process.set_credentials(credentials);
        const auto fetch = [&]() { return run(M::numbers.recvmsg, {static_cast<u64>(subscriber), input, 64}); };
        CHECK(fetch() == -105 && fetch() > 32);
        subscribe(route, 0);
        CHECK(service.close(subscriber));
        CHECK(!scheduler.route_monitor().listeners.load());
        CHECK(service.close(epoll));
    }
    for (u32 type : {18, 22})
    {
        put(input, 20, 4);
        put(input + 4, type, 2);
        put(input + 6, 0x301, 2);
        put(input + 8, type, 4);
        put(input + 16, 0, 4);
        const auto send = raw(lu::tcp_sendto_numbers[profile], {route, input, 20, 0});
        CHECK(
            native::linux_udp_immediate_operation_for_call<P>(send, scheduler, process)
            == native::LinuxUdpImmediateOperation::none
        );
        CHECK(model.locked(send) == 20);
        const auto receive = raw(lu::tcp_recvfrom_numbers[profile], {route, output, 8192, 64});
        const auto n = model.locked(receive);
        CHECK(n > 20 && get(output + 4, 2) == type - 2 && get(output + 8, 4) == type);
        const auto done = output + n - 20;
        CHECK(get(done + 4, 2) == 3 && get(done + 8, 4) == type);
        CHECK(model.locked(receive) == -11);
    }
    CHECK(service.close(route));
    {
        using L = lu::InterfaceIoctlLayout<P>;
        net::EthernetInterface nic;
        CHECK(nic.configure(
            net::InterfaceConfig{{2, 0, 0, 0, 0, 1}, 1500, net::Ipv4Configuration{{192, 0, 2, 33}, 24}, false}
        ));
        user::linux_bootstrap::RouteReply<P> links{}, addresses{};
        links.encode({.sequence = 1, .type = 18}, nic);
        addresses.encode({.sequence = 2, .type = 22, .family = 2}, nic);
        const auto& link = links.bytes;
        const auto& addr = addresses.bytes;
        CHECK(L::load(link, 20, 4) == 1 && L::load16(link, 34) == 3 && !std::memcmp(link.data() + 36, "eth0", 5));
        CHECK(L::load(link, L::load(link, 0, 4) + 20, 4) == 2);
        CHECK(addr[16] == 2 && addr[17] == 24 && L::load(addr, 20, 4) == 1);
        CHECK(L::load16(addr, 26) == 1 && addr[28] == 192 && addr[31] == 33);
        CHECK(L::load16(addr, 34) == 2 && !std::memcmp(addr.data() + 36, addr.data() + 28, 4));
        CHECK(L::load16(addr, 42) == 6 && L::load(addr, 48, 4) == ~u32{0});
        CHECK(L::load16(addr, 62) == 3 && !std::memcmp(addr.data() + 64, "eth0", 5));
        CHECK(L::load16(addr, 74) == 4 && addr[79] == 255);
    }
    {
        const net::ServiceScope gate;
        const auto pending = [&](i32 fd, u32 count)
        {
            put(record, ~0u, 4);
            CHECK(
                !call(O::ioctl, {static_cast<u64>(fd), lu::PipeCodec<P>::fionread, record}) && get(record, 4) == count
            );
        };
        auto& udp = kernel.native_udp();
        native::BatchAccess access{process.resources().native_space};
        auto decode = []() -> Result<lu::UdpRequest> { return lu::UdpRequest{.domain = 10, .type = U::sock_dgram}; };
        i64 result{};
        auto publish = [&](i64 value)
        {
            result = value;
            return Status{};
        };
        Status release{};
        CHECK(native::linux_udp_operations().run<P>(kernel, process, access, decode, publish, release) && release);
        CHECK(result == -static_cast<i64>(*U::errno_number(lu::UdpErrno::e_afnosupport)));
        auto& tcp_service = kernel.native_tcp();
        auto first = tcp_service.open(net::Family::ipv4, 1000), second = tcp_service.open(net::Family::ipv4, 1000),
             foreign = tcp_service.open(net::Family::ipv4, 1001);
        CHECK(first && second && foreign);
        for (auto h : {first.value(), second.value(), foreign.value()})
        {
            CHECK(tcp_service.set_options(h, {.reuse_port = true}));
        }
        const net::tcp::Endpoint shared{{127, 0, 0, 1}, 9091};
        CHECK(tcp_service.bind(first.value(), shared) && tcp_service.listen(first.value(), 4));
        CHECK(tcp_service.bind(second.value(), shared) && tcp_service.listen(second.value(), 4));
        CHECK(tcp_service.bind(foreign.value(), shared).code() == StatusCode::already_exists);
        for (auto h : {first.value(), second.value(), foreign.value()})
        {
            CHECK(tcp_service.close(h));
        }
        auto a = udp.open(net::Family::ipv4, 1000), b = udp.open(net::Family::ipv4, 1000),
             c = udp.open(net::Family::ipv4, 1001);
        CHECK(a && b && c);
        const net::IpAddress lo{127, 0, 0, 1};
        for (auto h : {a.value(), b.value(), c.value()})
        {
            CHECK(udp.set_options(h, {.reuse_port = true, .packet_info = true}));
        }
        CHECK(udp.bind(a.value(), lo, 8099) && udp.bind(b.value(), lo, 8099));
        CHECK(udp.bind(c.value(), lo, 8099).code() == StatusCode::already_exists);
        const auto client = service.install_native_udp(c.value(), false, true);
        CHECK(client);
        constexpr auto numbers = lu::batch_numbers<P>;
        const auto batch = [&](u32 number, i32 descriptor, u32 count, u32 flags = 64, u64 timeout = 0)
        {
            t.native_frame = raw(number, {static_cast<u64>(descriptor), input, count, flags, timeout});
            bool complete = true;
            auto result = native::batch_messages<P>(kernel, process, t, native::linux_udp_operations(), complete);
            CHECK(complete);
            return result;
        };
        constexpr auto stride = M::header_bytes + M::word_bytes;
        std::memset(bytes(input, 1024).data(), 0, 1024);
        for (usize i = 0; i < 4; ++i)
        {
            auto header = input + stride * i;
            auto vector = input + 512 + i * 16;
            put(header + M::vectors_offset, vector);
            put(header + M::vector_count_offset, 1);
            put(vector, output + i);
            put(vector + M::word_bytes, 1);
            put(output + i, 42 + i, 1);
        }
        const auto missing = batch(numbers.send, client.value(), 1);
        CHECK(missing == -89);
        const auto check_error = [&](i64 result, u32 expected)
        {
            auto frame = raw(numbers.send, {});
            CHECK(user::linux_bootstrap::complete<P>(frame, result));
            if constexpr (mips)
            {
                CHECK(frame.registers[2] == expected && frame.registers[7] == 1);
            }
        };
        check_error(missing, *U::errno_number(lu::UdpErrno::e_destaddrreq));
        check_error(-105, *U::errno_number(lu::UdpErrno::e_nobufs));
        check_error(-38, *U::errno_number(lu::UdpErrno::e_nosys));
        CHECK(udp.connect(c.value(), lo, 8099));
        const auto info = output + 64;
        put(input + M::control_offset, info);
        put(input + M::control_length_offset, M::cmsg_header_bytes + 12);
        put(info, M::cmsg_header_bytes + 12);
        put(info + M::word_bytes, 0, 4);
        put(info + M::word_bytes + 4, 8, 4);
        put(info + M::cmsg_header_bytes, 3, 4);
        put(info + M::cmsg_header_bytes + 4, 0, 8);
        CHECK(batch(numbers.send, client.value(), 4) == -19);
        put(info + M::cmsg_header_bytes, 2, 4);
        CHECK(batch(numbers.send, client.value(), 4) == 4);
        CHECK(get(input + 3 * stride + M::header_bytes, 4) == 1);
        const bool first_receiver = !!udp.peek(a.value());
        const auto selected = first_receiver ? a.value() : b.value(), idle = first_receiver ? b.value() : a.value();
        CHECK(!udp.peek(idle));
        const auto server = service.install_native_udp(selected, false, true);
        CHECK(server);
        pending(server.value(), 1);
        put(input + M::control_offset, output + 64);
        put(input + M::control_length_offset, 64);
        const auto receive = numbers.time64 ? numbers.time64 : numbers.receive;
        CHECK(batch(receive, server.value(), 4, 0x10040) == 4);
        CHECK(get(output, 1) == 42 && get(output + 1, 1) == 43 && get(output + 3, 1) == 45);
        CHECK(get(output + 64) == M::cmsg_header_bytes + 12 && get(output + 64 + M::word_bytes + 4, 4) == 8);
        CHECK(get(output + 64 + M::cmsg_header_bytes, 4) == 2 && get(output + 64 + M::cmsg_header_bytes + 8, 1) == 127);
        CHECK(get(input + stride + M::flags_offset, 4) & 8);
        CHECK(batch(receive, server.value(), 1) == -11);
        pending(server.value(), 0);
        put(record, 0, 8);
        put(record + 8, 0, 8);
        CHECK(service.fcntl(server.value(), posix::f_SETFL, 0));
        CHECK(batch(receive, server.value(), 1, 0, record) == 0);
        put(record + 8, 1'000'000'000, 8);
        CHECK(batch(receive, server.value(), 1, 0, record) == -22);
        // No captured restart origin in this model. The timer still owns a retry.
        t.native_frame = raw(receive, {static_cast<u64>(server.value()), input, 1});
        bool complete = true;
        CHECK(native::batch_messages<P>(kernel, process, t, native::linux_udp_operations(), complete) == -11);
        const auto wait = scheduler.wait_snapshot(process, t);
        CHECK(!complete && wait.active && t.batch_installation);
        scheduler.cancel_current_wait(wait.ticket);
        scheduler.settle_wait_links(0);
        t.batch_installation = 0;
        CHECK(service.close(client.value()) && service.close(server.value()) && udp.close(idle));
        auto pair = service.unix_socketpair(posix::o_NONBLOCK, true);
        CHECK(pair);
        put(input + M::control_length_offset, 0);
        put(input + stride + M::vectors_offset, 1);
        CHECK(batch(numbers.send, pair.value()[0], 2) == 1);
        CHECK(batch(receive, pair.value()[1], 1) == 1 && get(output, 1) == 42);
        CHECK(service.close(pair.value()[0]) && service.close(pair.value()[1]));
        put(input + stride + M::vectors_offset, input + 528);
        auto stream_pair = service.unix_socketpair(0, false);
        CHECK(stream_pair);
        const auto [writer, reader] = stream_pair.value();
        std::array<std::byte, sched::pipe_capacity> fill{};
        const auto prefix = std::span{fill}.first(fill.size() - 2);
        CHECK(service.write(writer, prefix).value() == prefix.size());
        pending(reader, prefix.size());
        put(input + 512 + M::word_bytes, 8);
        put(input + stride + M::header_bytes, 0, 4);
        // The reader frees room just as the first msg_len is published.
        mock::after_copy_out = [&] { CHECK(service.read(reader, prefix).value() == prefix.size()); };
        CHECK(batch(numbers.send, writer, 2) == 1 && !mock::after_copy_out);
        CHECK(get(input + M::header_bytes, 4) == 2 && !get(input + stride + M::header_bytes, 4));
        CHECK(service.read(reader, fill).value() == 2 && fill[0] == std::byte{42} && fill[1] == std::byte{43});
        CHECK(service.close(writer) && service.close(reader));
        put(input + 512 + M::word_bytes, 1);
        auto& streams = kernel.native_tcp_operations();
        const auto connecting = streams.open(pid, true);
        CHECK(connecting && streams.bind(pid, connecting.value(), {{192, 0, 2, 2}, static_cast<u16>(20000 + profile)}));
        CHECK(streams.connect(pid, connecting.value(), {{192, 0, 2, 1}, 8080}, 100, 0));
        CHECK(batch(numbers.send, connecting.value(), 1) == -11);
        CHECK(service.close(connecting.value()));
        const auto listening = streams.open(pid, true), sending = streams.open(pid, true);
        CHECK(listening && sending);
        const net::tcp::Endpoint local{lo, static_cast<u16>(18000 + profile)};
        CHECK(streams.bind(pid, listening.value(), local) && streams.listen(pid, listening.value(), 2));
        CHECK(streams.bind(pid, sending.value(), {lo, static_cast<u16>(19000 + profile)}));
        CHECK(streams.connect(pid, sending.value(), local, 2000, 0));
        auto seed = [](net::tcp::Endpoint, net::tcp::Endpoint) -> Result<u32> { return u32{2345}; };
        CHECK(tcp_service.endpoints().loopback(0, seed));
        const auto peer_fd = streams.accept(pid, listening.value(), true);
        CHECK(peer_fd);
        CHECK(call(O::ioctl, {static_cast<u64>(listening.value()), lu::PipeCodec<P>::fionread, record}) == -22);
        pending(peer_fd.value(), 0);
        put(output, 17, 1);
        put(output + 1, 23, 1);
        CHECK(batch(numbers.send, sending.value(), 2) == 2);
        CHECK(tcp_service.endpoints().loopback(0, seed));
        pending(peer_fd.value(), 2);
        put(output, 0, 2);
        CHECK(batch(receive, peer_fd.value(), 2) == 2 && get(output, 1) == 17 && get(output + 1, 1) == 23);
        CHECK(batch(numbers.send, sending.value(), 1) == 1);
        const auto peer = process.fd_table().entry(peer_fd.value())->open->native_tcp_handle;
        const auto endpoint = *tcp_service.snapshot(peer).value().endpoint;
        const auto state = tcp_service.endpoints().state(endpoint).value();
        std::array<std::byte, 64> reset{};
        const auto length = net::wire::build_tcp(
            reset,
            lo.ipv4(),
            lo.ipv4(),
            0,
            64,
            {state.peer.port, local.port, state.transport.receive_next, 0, net::wire::tcp_rst},
            {},
            {}
        );
        CHECK(length && tcp_service.endpoints().ingest(std::span{reset}.first(length.value()), 0, seed));
        CHECK(batch(receive, peer_fd.value(), 2) == 1 && get(output, 1) == 17);
        const auto failure = batch(receive, peer_fd.value(), 1);
        CHECK(failure == -104);
        check_error(failure, lu::tcp_errno_econnreset[profile]);
        CHECK(batch(receive, peer_fd.value(), 1) == 1 && !get(input + M::header_bytes, 4));
        CHECK(service.close(peer_fd.value()) && service.close(sending.value()) && service.close(listening.value()));
    }
    using namespace net;
    tcp::EndpointTable<> endpoints{{121}};
    const tcp::Endpoint listener{{127, 0, 0, 1}, 9090};
    auto left = endpoints.listen(listener, 4, 1000, true);
    CHECK(left && !endpoints.listen(listener, 4, 1001, true) && !endpoints.listen(listener, 4, 1000, false));
    auto right = endpoints.listen(listener, 4, 1000, true);
    CHECK(right);
    auto iss = [](tcp::Endpoint, tcp::Endpoint) -> Result<u32> { return u32{1234}; };
    for (u16 i = 0; i < 4; ++i)
    {
        CHECK(endpoints.connect({listener.address, static_cast<u16>(10000 + i)}, listener, 2000 + i, 0));
        CHECK(endpoints.loopback(0, iss));
    }
    for (auto h : {left.value(), right.value()})
    {
        CHECK(endpoints.accept(h) && endpoints.accept(h) && !endpoints.accept(h));
    }
}
