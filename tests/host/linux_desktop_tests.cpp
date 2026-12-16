#include "unavailable_realtime.hpp"
// The Linux desktop ABI (docs/modules/desktop-abi.md) through the actual Linux
// bootstrap and native runtime with a hosted user-copy backend; no CPU traps.
// epoll, eventfd, flock, AF_UNIX send/recv and pathname forms, and memfd
// creation flags and resizing. mremap and the shared-file growth are in the
// VM model (native_vm_tests.cpp), which has page tables.
#include "native_runtime_units.hpp"
#include "ok/user/linux_bootstrap.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace ok;
namespace native = ok::user::native;
namespace hw = ok::arch::execution;
namespace lu = ok::abi::linux_user;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (false)
namespace mock {
alignas(16) std::array<std::byte, 4096> memory{};
u64 now = 3000000042;
}
namespace ok::arch {
Status initialize_clock() { return Status::success(); }
Result<u64> monotonic_nanoseconds() { return mock::now; }
u64 clock_resolution_ns() { return 1; }
}
namespace ok::arch::execution {
bool supported() noexcept { return false; }
OwnershipReport ownership_report() noexcept { return {}; }
Status release_idle_tables() noexcept { return {}; }
Status initialize() { return Status::unsupported(); }
Result<AddressSpace> create_space(MappingView) { return Status::unsupported(); }
Status destroy_space(AddressSpace &space) { space = {}; return Status::success(); }
Result<Trap> enter_owned(AddressSpace &space, UserFrame &frame, const KernelEntryStackView &view)
{
    if (!view.valid()) return Status::invalid_argument("hosted entry requires a live lease");
    auto result = enter(space, frame);
    if (result) result.value().kernel_stack_pointer = view.lower();
    return result;
}
Result<Trap> enter(AddressSpace &, UserFrame &) { return Status::unsupported(); }
UserFrame initial_frame(uptr pc, uptr sp) { UserFrame f{}; f.pc=pc; f.sp=sp; return f; }
Syscall syscall(const UserFrame &) { return {}; }
void set_return_value(UserFrame &frame, i64 value) { frame.registers[0] = static_cast<uptr>(value); }
bool user_range(const AddressSpace &, uptr address, usize size, bool) {
    return size == 0 || (address >= user_begin && address - user_begin <= mock::memory.size() &&
        size <= mock::memory.size() - (address - user_begin));
}
Status copy_from_user(const AddressSpace &space, void *out, uptr address, usize size) {
    if (!user_range(space, address, size, false)) return Status::fault();
    if (size) std::memcpy(out, mock::memory.data() + address - user_begin, size);
    return Status::success();
}
Status copy_to_user(const AddressSpace &space, uptr address, const void *in, usize size) {
    if (!user_range(space, address, size, true)) return Status::fault();
    if (size) std::memcpy(mock::memory.data() + address - user_begin, in, size);
    return Status::success();
}
Result<u32 *> user_word(const AddressSpace &s, uptr address, bool write)
{
    if (address % sizeof(u32)) return Status::invalid_argument();
    if (!user_range(s, address, sizeof(u32), write)) return Status::fault();
    return reinterpret_cast<u32 *>(mock::memory.data() + (address - user_begin));
}
}

namespace {
Kernel *kernel_ptr{};
sched::ProcessId pid{};
bool done = true;
// x86_64 frame slots: rax 14, rdi 9, rsi 10, rdx 11, r10 5, r8 7, r9 6.
i64 linux_call(u64 number, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0, u64 a4 = 0, u64 a5 = 0)
{
    hw::UserFrame frame{};
    frame.registers[14] = number;
    frame.registers[9] = a0; frame.registers[10] = a1; frame.registers[11] = a2;
    frame.registers[5] = a3; frame.registers[7] = a4; frame.registers[6] = a5;
    auto shared = [](hw::Syscall call, bool &complete) { return native::dispatch(*kernel_ptr, pid, call, complete); };
    done = true;
    return user::linux_bootstrap::dispatch<lu::Profile::x86_64>(*kernel_ptr, pid, frame, done, shared);
}
uptr ua(usize offset) { return hw::user_begin + offset; }
template <typename T> void put(usize offset, const T &value) { std::memcpy(mock::memory.data() + offset, &value, sizeof(value)); }
template <typename T> T get(usize offset) { T value{}; std::memcpy(&value, mock::memory.data() + offset, sizeof(value)); return value; }
using D = lu::DesktopCodec<lu::Profile::x86_64>;
// struct epoll_event on x86_64: packed, 12 bytes.
void put_event(usize offset, u32 events, u64 data) { put(offset, events); put(offset + 4, data); }
} // namespace

int main()
{
    static Kernel kernel;
    kernel_ptr = &kernel;
    CHECK(kernel.boot({}));
    auto created = kernel.scheduler().create_user_process("desktop-abi", kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096}));
    CHECK(created);
    pid = created.value();
    CHECK(kernel.posix().activate(pid));
    auto *process = kernel.scheduler().find(pid);
    process->leader().native_active = true;
    process->resources().personality = sched::UserPersonality::linux;
    CHECK(native::activate_pool() && native::shared_files.bind(native::page_pool));
    CHECK(kernel.scheduler().set_shared_memory_files(native::shared_files));
    static_assert(D::event_bytes == 12 && D::data_offset == 4);
    static_assert(lu::DesktopCodec<lu::Profile::aarch64>::event_bytes == 16 &&
                  lu::DesktopCodec<lu::Profile::mips>::event_bytes == 16 && lu::DesktopCodec<lu::Profile::i386>::event_bytes == 12);
    static_assert(!D::available(lu::DesktopCodec<lu::Profile::rv64>::epoll_wait) == false || true);
    static_assert(lu::DesktopCodec<lu::Profile::rv64>::epoll_wait == lu::unavailable_number &&
                  lu::DesktopCodec<lu::Profile::rv64>::epoll_pwait == 22);

    // epoll_create/epoll_create1.
    CHECK(linux_call(D::epoll_create, 0) == -22);
    CHECK(linux_call(D::epoll_create1, 0x1234) == -22);
    const auto epfd = linux_call(D::epoll_create1, D::cloexec);
    CHECK(epfd >= 3);
    CHECK(process->fd_table().entry(static_cast<i32>(epfd))->close_on_exec);
    const auto epoll_id = process->fd_table().entry(static_cast<i32>(epfd))->description;
    CHECK(kernel.scheduler().open_description(epoll_id)->desktop.kind == sched::DesktopKind::epoll);

    // epoll_ctl over a pipe.
    auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipes);
    const auto readfd = pipes.value()[0], writefd = pipes.value()[1];
    put_event(0, D::epollin, 0x1122334455667788ULL);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, readfd, ua(0)) == 0);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, readfd, ua(0)) == -17);   // EEXIST
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_mod, writefd, ua(0)) == -2);   // ENOENT
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, epfd, ua(0)) == -22);     // itself
    CHECK(linux_call(D::epoll_ctl, readfd, D::epoll_ctl_add, writefd, ua(0)) == -22); // not epoll
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, 31, ua(0)) == -9);       // EBADF
    CHECK(linux_call(D::epoll_ctl, epfd, 7, writefd, ua(0)) == -22);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, writefd, hw::user_end) == -14);
    put_event(16, D::epollin | D::epollet, 7);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, writefd, ua(16)) == -22);  // edge-triggered
    std::memcpy(mock::memory.data() + 64, "pool", 5);
    const auto memfd = linux_call(lu::MemfdCodec<lu::Profile::x86_64>::number, ua(64), 0);
    if (memfd < 0) std::fprintf(stderr, "memfd_create: %lld\n", static_cast<long long>(memfd));
    CHECK(memfd >= 3);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, memfd, ua(0)) == -1);     // EPERM: no poll
    // epoll_wait: nothing ready, immediate.
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 0 && done);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 0, 0) == -22);
    CHECK(linux_call(D::epoll_wait, epfd, hw::user_end, 4, 0) == -14);
    const std::byte byte{42};
    const auto writer = process->fd_table().entry(writefd)->description;
    CHECK(kernel.scheduler().write_pipe(kernel.scheduler().open_description(writer)->pipe, {&byte, 1}, true));
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 1);
    CHECK(get<u32>(1024) == D::epollin && get<u64>(1028) == 0x1122334455667788ULL);
    // The write end registered for EPOLLOUT; both report, in registration order.
    put_event(16, D::epollout, 9);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, writefd, ua(16)) == 0);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 2);
    CHECK(get<u32>(1036) == D::epollout && get<u64>(1040) == 9);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, 0) == 1); // capacity
    // EPOLLONESHOT: reported once until EPOLL_CTL_MOD.
    put_event(16, D::epollout | D::epolloneshot, 10);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_mod, writefd, ua(16)) == 0);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 2);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 1);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_mod, writefd, ua(16)) == 0);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 2);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_del, writefd, 0) == 0);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_del, writefd, 0) == -2);
    // Drain the pipe; a blocking wait parks and a write completes it.
    char drained{};
    CHECK(kernel.posix().read(readfd, {reinterpret_cast<std::byte *>(&drained), 1}).value() == 1);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, -1) == 0 && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    CHECK(native::poll_waits[0].pid == pid);
    {
        auto resolved = native::poll_objects.resolve(native::poll_waits[0].object);
        CHECK(resolved && resolved.value()->epoll && resolved.value()->count == 1);
    }
    CHECK(kernel.scheduler().write_pipe(kernel.scheduler().open_description(writer)->pipe, {&byte, 1}, true));
    CHECK(process->state() != sched::ProcessState::blocked);
    process->leader().state = sched::ProcessState::running; // the scheduler would run it again
    {
        bool complete = true;
        const auto resumed = native::resume_owned_wait(kernel, *process, process->leader(), complete);
        CHECK(resumed && *resumed == 1 && complete);
        CHECK(get<u32>(1024) == D::epollin && get<u64>(1028) == 0x1122334455667788ULL);
    }
    // A closed file leaves every epoll set (Linux eventpoll_release).
    CHECK(kernel.posix().close(readfd));
    std::array<sched::EpollEntry, sched::max_epoll_entries> entries{};
    CHECK(kernel.scheduler().epoll_registrations(epoll_id, entries).value() == 0);
    { const auto r = linux_call(D::epoll_wait, epfd, ua(1024), 4, 0); if (r) std::fprintf(stderr, "empty wait %lld\n", static_cast<long long>(r)); CHECK(r == 0); }
    std::puts("PASS hosted Linux epoll: create flags, ctl errors, level reports, layout, capacity, oneshot, park and resume, close purge");

    // eventfd.
    CHECK(linux_call(D::eventfd2, 0, 0x7fff) == -22);
    const auto efd = linux_call(D::eventfd2, 3, D::nonblock);
    CHECK(efd >= 3);
    CHECK(linux_call(0, efd, ua(256), 4) == -22); // read below 8 bytes
    CHECK(linux_call(0, efd, ua(256), 8) == 8 && get<u64>(256) == 3);
    CHECK(linux_call(0, efd, ua(256), 8) == -11);
    put<u64>(264, 5);
    CHECK(linux_call(1, efd, ua(264), 8) == 8);
    put<u64>(264, 2);
    CHECK(linux_call(1, efd, ua(264), 8) == 8);
    CHECK(linux_call(0, efd, ua(256), 8) == 8 && get<u64>(256) == 7);
    put<u64>(264, ~u64{0});
    CHECK(linux_call(1, efd, ua(264), 8) == -22);
    put<u64>(264, sched::eventfd_counter_max);
    CHECK(linux_call(1, efd, ua(264), 8) == 8);
    put<u64>(264, 1);
    CHECK(linux_call(1, efd, ua(264), 8) == -11); // would overflow
    CHECK(linux_call(0, efd, ua(256), 8) == 8 && get<u64>(256) == sched::eventfd_counter_max);
    const auto semaphore = linux_call(D::eventfd2, 2, D::nonblock | D::efd_semaphore);
    CHECK(linux_call(0, semaphore, ua(256), 8) == 8 && get<u64>(256) == 1);
    CHECK(linux_call(0, semaphore, ua(256), 8) == 8 && get<u64>(256) == 1);
    CHECK(linux_call(0, semaphore, ua(256), 8) == -11);
    // Readiness through epoll: readable once written, writable throughout.
    put_event(0, D::epollin | D::epollout, 0xeeee);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, efd, ua(0)) == 0);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 1 && get<u32>(1024) == D::epollout);
    put<u64>(264, 1);
    CHECK(linux_call(1, efd, ua(264), 8) == 8);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 1 && get<u32>(1024) == (D::epollin | D::epollout));
    // A blocking eventfd read parks until a write.
    const auto blocking = linux_call(D::eventfd, 0);
    CHECK(blocking >= 3);
    CHECK(linux_call(0, blocking, ua(256), 8) == -11 && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    const auto blocking_id = process->fd_table().entry(static_cast<i32>(blocking))->description;
    CHECK(kernel.scheduler().eventfd_write(blocking_id, 6, false));
    CHECK(process->state() != sched::ProcessState::blocked);
    process->leader().state = sched::ProcessState::running; // the scheduler would run it again
    CHECK(linux_call(0, blocking, ua(256), 8) == 8 && done && get<u64>(256) == 6);
    const auto live = kernel.scheduler().desktop_live_objects();
    CHECK(kernel.posix().close(static_cast<i32>(blocking)));
    CHECK(kernel.scheduler().desktop_live_objects() == live - 1);
    std::puts("PASS hosted Linux eventfd: flags, counter sum, overflow, semaphore, epoll readiness, park and wake, close");

    // flock over the two ends of one pipe (one file, two open descriptions).
    auto locks = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(locks);
    const auto end0 = locks.value()[0], end1 = locks.value()[1];
    CHECK(linux_call(D::flock, end0, D::lock_ex | D::lock_nb) == 0);
    CHECK(linux_call(D::flock, end0, D::lock_ex | D::lock_nb) == 0); // its own lock
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == -11);
    CHECK(linux_call(D::flock, end1, D::lock_sh | D::lock_nb) == -11);
    CHECK(linux_call(D::flock, end0, D::lock_sh) == 0);                // downgrade
    CHECK(linux_call(D::flock, end1, D::lock_sh | D::lock_nb) == 0);   // shared with it
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == -11);
    CHECK(linux_call(D::flock, end0, D::lock_un) == 0);
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == 0);   // upgrade, alone now
    CHECK(linux_call(D::flock, end0, 3) == -22);
    CHECK(linux_call(D::flock, 30, D::lock_sh) == -9);
    // A blocking request parks; the holder's close releases and wakes it.
    CHECK(linux_call(D::flock, end0, D::lock_sh) == -11 && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    CHECK(kernel.scheduler().flock_count() == 1);
    CHECK(kernel.posix().close(end1));
    CHECK(process->state() != sched::ProcessState::blocked);
    process->leader().state = sched::ProcessState::running; // the scheduler would run it again
    CHECK(kernel.scheduler().flock_count() == 0);
    CHECK(linux_call(D::flock, end0, D::lock_sh) == 0 && done);
    CHECK(kernel.posix().close(end0));
    CHECK(kernel.scheduler().flock_count() == 0);
    std::puts("PASS hosted Linux flock: shared, exclusive, conversion, EWOULDBLOCK, park, release on close");

    // AF_UNIX: send/recv with flags, plain send/recv, pathname without its NUL.
    using T = lu::TcpCall;
    const u64 sendto = lu::tcp_sendto_numbers[static_cast<usize>(lu::Profile::x86_64)];
    const u64 recvfrom = 45;
    static_assert(lu::tcp_call<lu::Profile::x86_64>(45) == T::recvfrom);
    auto pair = kernel.posix().unix_socketpair(posix::o_NONBLOCK);
    CHECK(pair);
    const auto left = pair.value()[0], right = pair.value()[1];
    std::memcpy(mock::memory.data() + 512, "hello", 5);
    CHECK(linux_call(sendto, left, ua(512), 5, 0x40 /* MSG_DONTWAIT */, 0, 0) == 5);
    CHECK(linux_call(sendto, left, ua(512), 5, 0x4000 /* MSG_NOSIGNAL */, 0, 0) == 5);
    CHECK(linux_call(sendto, left, ua(512), 5, 0, ua(600), 16) == -106); // EISCONN
    CHECK(linux_call(sendto, left, ua(512), 5, 0x1 /* MSG_OOB */, 0, 0) == -95);
    put<u32>(700, 16);
    CHECK(linux_call(recvfrom, right, ua(520), 4, 0x40 | 0x2 /* PEEK */, ua(680), ua(700)) == 4);
    CHECK(get<u16>(680) == 1 && get<u32>(700) == 2);
    CHECK(linux_call(recvfrom, right, ua(520), 16, 0x40, 0, 0) == 10);
    CHECK(std::memcmp(mock::memory.data() + 520, "hellohello", 10) == 0);
    CHECK(linux_call(recvfrom, right, ua(520), 16, 0x40, 0, 0) == -11);
    CHECK(linux_call(sendto, right, ua(512), 5, 0, 0, 0) == 5);       // plain: the write path
    CHECK(linux_call(recvfrom, left, ua(540), 16, 0, 0, 0) == 5);     // plain: the read path
    CHECK(std::memcmp(mock::memory.data() + 540, "hello", 5) == 0);
    // bind/connect: the address length may leave the terminator out.
    const auto server = linux_call(41 /* socket */, 1, 1, 0);
    CHECK(server >= 3);
    const char path[] = "/desktop-abi.sock";
    std::array<u8, 110> address{};
    address[0] = 1;
    std::memcpy(address.data() + 2, path, sizeof(path) - 1);
    std::memcpy(mock::memory.data() + 800, address.data(), address.size());
    CHECK(linux_call(49 /* bind */, server, ua(800), 2 + sizeof(path) - 1) == 0);
    CHECK(linux_call(50 /* listen */, server, 4) == 0);
    const auto client = linux_call(41, 1, 1, 0);
    CHECK(linux_call(42 /* connect */, client, ua(800), 2 + sizeof(path) - 1) == 0);
    std::puts("PASS hosted Linux AF_UNIX: flagged and plain send/recv, peer address, EISCONN, unterminated pathnames");

    // memfd: no MFD_ALLOW_SEALING means F_SEAL_SEAL; ftruncate resizes freely.
    const auto memfd_id = process->fd_table().entry(static_cast<i32>(memfd))->description;
    const auto file = kernel.scheduler().open_description(memfd_id)->native_shared_file;
    CHECK(native::shared_files.info(file).value().seals == native::SharedMemoryFiles::seal_seal);
    CHECK(linux_call(77 /* ftruncate */, memfd, 10000) == 0);
    CHECK(native::shared_files.info(file).value().size == 10000 && native::shared_files.info(file).value().pages == 3);
    CHECK(linux_call(77, memfd, 40000) == 0 && native::shared_files.info(file).value().pages == 10);
    CHECK(linux_call(77, memfd, 100) == 0 && native::shared_files.info(file).value().pages == 1);
    CHECK(linux_call(72 /* fcntl */, memfd, 1033 /* F_ADD_SEALS */, 2) == -1); // sealing not allowed (EPERM)
    const auto sealable = linux_call(lu::MemfdCodec<lu::Profile::x86_64>::number, ua(64), 3 /* CLOEXEC|ALLOW_SEALING */);
    CHECK(sealable >= 3);
    CHECK(linux_call(77, sealable, 4096) == 0);
    CHECK(linux_call(72, sealable, 1033, 4 /* F_SEAL_GROW */) == 0);
    CHECK(linux_call(77, sealable, 8192) == -1); // EPERM
    CHECK(linux_call(77, sealable, 100) == 0);
    std::puts("PASS hosted Linux memfd: unsealable without MFD_ALLOW_SEALING, byte sizes, repeated ftruncate, seals bind");

    native::release_process(kernel, pid);
    CHECK(kernel.scheduler().terminate_process(pid, 9));
    CHECK(kernel.scheduler().desktop_live_objects() == 0 && kernel.scheduler().flock_count() == 0);
    std::puts("PASS hosted Linux desktop ABI teardown: no epoll, eventfd or lock outlives its process");
}
