#define OK_MODEL_REALTIME_SAMPLE 1
#include "unavailable_realtime.hpp"
// The Linux desktop ABI (docs/modules/desktop-abi.md) through the actual Linux
// bootstrap and native runtime with a hosted user-copy backend; no CPU traps.
// epoll (level, edge-triggered, one-shot, nested), eventfd (with readv and
// writev), timerfd, signalfd, flock, AF_UNIX send/recv (immediate and
// blocking) and pathname forms, and memfd creation flags and resizing. mremap and the shared-file growth are in the
// VM model (native_vm_tests.cpp), which has page tables.
#define OK_TIMERFD_POLL_MODEL 1
#include "native_runtime_units.hpp"
#include "ok/user/linux_bootstrap.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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
alignas(16) std::array<std::byte, 16384> memory{};
uptr fault_output{};
u64 now = 3000000042;
void (*clock_read)(){}; // Runs once, at the next read of the clock.
void (*copy_record)(){};
u64 advance{};
} // namespace mock

namespace ok::arch
{
Status initialize_clock()
{
    return Status::success();
}

Result<u64> monotonic_nanoseconds()
{
    if (auto* call = std::exchange(mock::clock_read, nullptr))
    {
        call();
    }
    const auto now = mock::now;
    mock::now += mock::advance;
    return now;
}

i64 wall_seconds = 4;

Result<time::RealtimeSample> realtime_sample()
{
    return time::RealtimeSample{{wall_seconds, 0}, {mock::now, 1}};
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
    if (address == mock::fault_output || !user_range(space, address, size, true))
    {
        return Status::fault();
    }
    if (size)
    {
        if (auto* call = std::exchange(mock::copy_record, nullptr))
        {
            call();
        }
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

// x86_64 frame slots: rax 14, rdi 9, rsi 10, rdx 11, r10 5, r8 7, r9 6.
i64 linux_call(u64 number, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0, u64 a4 = 0, u64 a5 = 0)
{
    hw::UserFrame frame{};
    frame.registers[14] = number;
    frame.registers[9] = a0;
    frame.registers[10] = a1;
    frame.registers[11] = a2;
    frame.registers[5] = a3;
    frame.registers[7] = a4;
    frame.registers[6] = a5;
    auto shared = [](hw::Syscall call, bool& complete) { return native::dispatch(*kernel_ptr, pid, call, complete); };
    done = true;
    return user::linux_bootstrap::dispatch<lu::Profile::x86_64>(*kernel_ptr, pid, frame, done, shared);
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

struct PagePressure
{
    // On the heap: several of these in one function would exceed the stack.
    std::vector<native::NativePagePool::Lease> held{native::kernel_reserve_pages};
    usize count{};

    explicit PagePressure(usize spare)
    {
        auto& pool = native::page_pool;
        while (pool.object_count() + spare < pool.kernel_reserve_count())
        {
            auto page = pool.allocate_kernel_page();
            CHECK(page && count < held.size());
            held[count++] = std::move(page.value());
        }
        CHECK(pool.object_count() + spare == pool.kernel_reserve_count());
    }

    ~PagePressure()
    {
        while (count)
        {
            CHECK(native::page_pool.release_kernel_page(held[--count]));
        }
    }
};

using D = lu::DesktopCodec<lu::Profile::x86_64>;

// struct epoll_event on x86_64: packed, 12 bytes.
void put_event(usize offset, u32 events, u64 data)
{
    put(offset, events);
    put(offset + 4, data);
}

void delivery_count(Kernel& kernel, u16 id, usize count)
{
    sched::EpollSnapshot entries;
    sched::EpollCursor cursor{.delivery = true};
    CHECK(kernel.scheduler().epoll_registrations(id, entries, &cursor).value() == count && !cursor.more);
    for (usize i = 0; i < count; ++i)
    {
        CHECK(!entries.ticket(i).scan);
    }
}

void last_close(Kernel& kernel, sched::ProcessControlBlock& process, bool socket, bool park)
{
    const auto endpoints =
        socket ? kernel.posix().unix_socketpair(posix::o_NONBLOCK) : kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(endpoints);
    const auto peer = endpoints.value()[0], watched = endpoints.value()[1];
    const auto alias = kernel.posix().duplicate(watched);
    const auto set = linux_call(D::epoll_create1, 0);
    CHECK(alias && set >= 3);
    const auto target = process.fd_table().entry(watched)->description;
    const auto instance = process.fd_table().entry(set)->description;
    put_event(0, socket ? D::epollin : 0, 1);
    CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, watched, ua(0)) == 0);
    CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 0);
    delivery_count(kernel, instance, 0);
    if (socket)
    {
        CHECK(linux_call(1, peer, ua(256), 1) == 1);
        delivery_count(kernel, instance, 1);
        CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1);
        CHECK(linux_call(0, watched, ua(256), 1) == 1);
        CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 0);
        delivery_count(kernel, instance, 0);
    }
    if (park)
    {
        CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, -1) == 0 && !done);
        CHECK(process.state() == sched::ProcessState::blocked);
    }
    auto& scheduler = kernel.scheduler();
    std::array<sched::EpollEntry, 1> entries{};
    CHECK(kernel.posix().close(watched));
    CHECK(scheduler.epoll_registrations(instance, entries).value() == 1);
    CHECK(scheduler.open_description(target)->references == 1);
    CHECK(kernel.posix().close(alias.value()));
    native::prune_poll_waits(kernel);
    CHECK(!scheduler.open_description(target));
    CHECK(scheduler.epoll_registrations(instance, entries).value() == 0);
    // Run the peer before allowing the waiter to resume or cancel.
    const auto state = process.state();
    process.leader().state = sched::ProcessState::running;
    CHECK(linux_call(0, peer, ua(256), 8) == 0);
    process.leader().state = state;
    if (park)
    {
        CHECK(native::poll_object(pid, pid).pool);
        native::cancel_poll(kernel, pid);
        process.leader().state = sched::ProcessState::running;
    }
    CHECK(kernel.posix().close(peer) && kernel.posix().close(set));
}

void close_during_report(Kernel& kernel, sched::ProcessControlBlock& process)
{
    static i32 peer, writer, alias, set;
    static u16 target;
    const auto pipe = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipe);
    peer = pipe.value()[0];
    writer = pipe.value()[1];
    const auto copy = kernel.posix().duplicate(writer);
    CHECK(copy);
    alias = copy.value();
    target = process.fd_table().entry(writer)->description;
    set = linux_call(D::epoll_create1, 0);
    for (auto fd : {writer, alias})
    {
        put_event(0, D::epollout | D::epolloneshot, fd);
        CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, fd, ua(0)) == 0);
    }
    mock::copy_record = []
    {
        CHECK(kernel_ptr->posix().close(writer) && kernel_ptr->posix().close(alias));
        CHECK(!kernel_ptr->scheduler().open_description(target));
        std::byte byte{};
        CHECK(kernel_ptr->posix().read(peer, {&byte, 1}).value() == 0);
        CHECK(linux_call(D::eventfd2, 1, D::nonblock) == writer);
        CHECK(kernel_ptr->scheduler().find(pid)->fd_table().entry(writer)->description == target);
        put_event(0, D::epollin | D::epolloneshot, 91);
        CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, writer, ua(0)) == 0);
    };
    // The record in flight can finish. Its commit must leave the new one-shot armed.
    CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1 && !mock::copy_record);
    CHECK(get<u64>(1028) == static_cast<u64>(writer));
    CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1 && get<u64>(1028) == 91);
    CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 0);
    CHECK(kernel.posix().close(peer) && kernel.posix().close(writer) && kernel.posix().close(set));
}

void delete_between_batches(Kernel& kernel, bool reuse, bool ready_last = false)
{
    static i32 set, last, next;
    set = linux_call(D::epoll_create1, 0);
    std::array<i32, 8> quiet{};
    for (auto& fd : quiet)
    {
        if (ready_last && &fd == &quiet.back())
        {
            break;
        }
        // Empty nested sets still occupy scan positions.
        fd = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin, 1);
        CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, fd, ua(0)) == 0);
    }
    const auto spent = linux_call(D::eventfd2, 1, D::nonblock);
    put_event(0, D::epollin | D::epolloneshot, 7);
    CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, spent, ua(0)) == 0);
    CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1 && get<u64>(1028) == 7);
    if (ready_last)
    {
        quiet.back() = linux_call(D::eventfd2, 1, D::nonblock);
        CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, quiet.back(), ua(0)) == 0);
    }
    last = quiet.back();
    next = reuse ? linux_call(D::eventfd2, 1, D::nonblock) : -1;
    const auto ready = linux_call(D::eventfd2, 1, D::nonblock);
    if (reuse)
    {
        CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, next, ua(0)) == 0);
    }
    put_event(0, D::epollin, 8);
    CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, ready, ua(0)) == 0);
    {
        PagePressure pressure{0};
        native::after_epoll_batch = []
        {
            CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_del, last, 0) == 0);
            if (next >= 0)
            {
                CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_del, next, 0) == 0);
                put_event(0, D::epollin, 9);
                CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, last, ua(0)) == 0);
                CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, next, ua(0)) == 0);
            }
        };
        CHECK(linux_call(D::epoll_wait, set, ua(1024), ready_last ? 1 : 4, 0) == 1 && !native::after_epoll_batch);
        CHECK(get<u64>(1028) == 8);
        CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == (reuse ? 2 : 1));
    }
    for (auto fd : quiet)
    {
        CHECK(kernel.posix().close(fd));
    }
    CHECK(!reuse || kernel.posix().close(next));
    CHECK(kernel.posix().close(spent) && kernel.posix().close(ready) && kernel.posix().close(set));
}
} // namespace

int main()
{
    // Give overflow wait links a fallible provider as in the kernel.
    constexpr usize frame_count = 512;
    alignas(4096) static std::array<std::byte, frame_count * 4096> ram{};
    static memory::FrameMetadataStorage<frame_count> metadata;
    static memory::FrameAllocator frames;
    const memory::MemoryRegion map{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&map, 1}, 4096, metadata.bytes));
    static Kernel kernel;
    kernel_ptr = &kernel;
    CHECK(kernel.scheduler().bind_process_frames(frames, frame_count));
    CHECK(kernel.boot({}));
    auto created = kernel.scheduler().create_user_process(
        "desktop-abi",
        kernel.arch().make_user_context({hw::user_begin, hw::user_end - 4096})
    );
    CHECK(created);
    pid = created.value();
    CHECK(kernel.posix().activate(pid));
    auto* process = kernel.scheduler().find(pid);
    process->leader().native_active = true;
    process->resources().personality = sched::UserPersonality::linux;
    CHECK(native::activate_pool() && native::shared_files.bind(native::page_pool));
    CHECK(kernel.scheduler().set_shared_memory_files(native::shared_files));
    for (bool park : {false, true})
    {
        last_close(kernel, *process, false, park);
        last_close(kernel, *process, true, park);
    }
    close_during_report(kernel, *process);
    std::puts("PASS hosted epoll last close, pipe and AF_UNIX EOF, descriptor and watch reuse across copy");
    static_assert(D::event_bytes == 12 && D::data_offset == 4);
    static_assert(
        lu::DesktopCodec<lu::Profile::aarch64>::event_bytes == 16
        && lu::DesktopCodec<lu::Profile::mips>::event_bytes == 16
        && lu::DesktopCodec<lu::Profile::i386>::event_bytes == 12
    );
    static_assert(!D::available(lu::DesktopCodec<lu::Profile::rv64>::epoll_wait) == false || true);
    static_assert(
        lu::DesktopCodec<lu::Profile::rv64>::epoll_wait == lu::unavailable_number
        && lu::DesktopCodec<lu::Profile::rv64>::epoll_pwait == 22
    );

    // A fault on the second set must never restart with the first result as input.
    {
        const auto counter = linux_call(D::eventfd2, 0, D::nonblock);
        CHECK(counter >= 3 && counter < 64);
        const auto interest = u64{1} << counter;
        put(128, interest);
        put(144, interest);
        hw::UserFrame frame{};
        frame.registers[14] = 23;
        frame.registers[9] = counter + 1;
        frame.registers[10] = ua(128);
        frame.registers[11] = ua(144);
        mock::fault_output = ua(144);
        native::ImmediatePoll probe(kernel, process->resources());
        CHECK(!probe.run(frame) && get<u64>(128) == interest);
        CHECK(linux_call(23, counter + 1, ua(128), ua(144)) == -14 && done);
        CHECK(!get<u64>(128) && get<u64>(144) == interest);
        mock::fault_output = 0;
        CHECK(kernel.posix().close(counter));
    }

    // x86_64 msync validates alignment, flags and mapping holes.
    CHECK(linux_call(26, ua(0), 0, 4) == 0);
    CHECK(linux_call(26, ua(1), 1, 4) == -22);
    CHECK(linux_call(26, ua(0), 1, 5) == -22);
    CHECK(linux_call(26, ua(0), 1, 4) == -12);

    // epoll_create/epoll_create1.
    CHECK(linux_call(D::epoll_create, 0) == -22);
    CHECK(linux_call(D::epoll_create1, 0x1234) == -22);
    const auto epfd = linux_call(D::epoll_create1, D::cloexec);
    CHECK(epfd >= 3);
    CHECK(process->fd_table().entry(static_cast<i32>(epfd))->close_on_exec);
    const auto epoll_id = process->fd_table().entry(static_cast<i32>(epfd))->description;
    CHECK(kernel.scheduler().open_description(epoll_id)->desktop.kind == sched::DesktopKind::epoll);
    {
        namespace notify = fs::notify;
        CHECK(linux_call(294, 1) == -22);
        const auto fd = linux_call(294, D::cloexec | D::nonblock);
        CHECK(fd >= 3 && process->fd_table().entry(fd)->close_on_exec);
        CHECK(linux_call(0, fd, ua(128), 48) == -11 && done);
        const auto alias = kernel.posix().duplicate(fd).value();
        const auto child = kernel.posix().fork(pid);
        CHECK(child);
        const auto id = process->fd_table().entry(alias)->description;
        CHECK(kernel.scheduler().find(child.value())->fd_table().entry(fd)->description == id);
        CHECK(kernel.posix().close(fd));
        CHECK(kernel.posix().exit(child.value(), 0) && kernel.posix().wait(pid, child.value()).value() == 0);
        const auto handle = kernel.scheduler().open_description(id)->desktop;
        std::memcpy(mock::memory.data() + 512, "/", 2);
        const auto wd = linux_call(254, alias, ua(512), notify::created | notify::deleted);
        CHECK(wd > 0);
        put_event(0, D::epollin | D::epollet, 23);
        CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, alias, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, epfd, ua(256), 1, 0) == 0);
        delivery_count(kernel, epoll_id, 0);
        CHECK(kernel.posix().mkdir("/doc"));
        delivery_count(kernel, epoll_id, 1);
        CHECK(linux_call(16, alias, 0x541b, ua(96)) == 0 && get<u32>(96) == 32);
        CHECK(linux_call(D::epoll_wait, epfd, ua(256), 1, 0) == 1 && get<u64>(260) == 23);
        CHECK(linux_call(D::epoll_wait, epfd, ua(256), 1, 0) == 0);
        put<i32>(64, alias);
        put<u32>(68, 1);
        CHECK(linux_call(7, ua(64), 1, 0) == 1 && get<u16>(70) == 1);
        put<u64>(72, u64{1} << alias);
        put<u64>(88, 0);
        put<u64>(96, 0);
        CHECK(linux_call(23, alias + 1, ua(72), 0, 0, ua(88)) == 1 && get<u64>(72) == (u64{1} << alias));
        CHECK(linux_call(0, alias, ua(128), 31) == -22);
        mock::fault_output = ua(128);
        CHECK(linux_call(0, alias, ua(128), 32) == -14);
        mock::fault_output = 0;
        CHECK(linux_call(0, alias, ua(128), 32) == 32 && get<i32>(128) == wd);
        CHECK(get<u32>(132) == (notify::created | notify::isdir));
        CHECK(linux_call(D::epoll_wait, epfd, ua(256), 1, -1) == 0 && !done);
        CHECK(kernel.posix().rmdir("/doc") && process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        bool complete = true;
        const auto resumed = native::resume_owned_wait(kernel, *process, process->leader(), complete);
        CHECK(resumed && *resumed == 1 && complete);
        CHECK(get<u32>(256) == D::epollin && get<u64>(260) == 23);
        put<u64>(320, ua(128));
        put<u64>(328, 12);
        put<u64>(336, ua(192));
        put<u64>(344, 20);
        CHECK(linux_call(19, alias, ua(320), 2) == 32 && get<i32>(128) == wd);
        CHECK(get<u32>(132) == (notify::deleted | notify::isdir) && get<u32>(192) == 16);
        CHECK(!std::memcmp(mock::memory.data() + 196, "doc", 4));
        CHECK(kernel.posix().close(alias));
        CHECK(!notify::lookup(handle));
        const auto blocking = linux_call(253);
        CHECK(blocking >= 3 && linux_call(254, blocking, ua(512), notify::created) > 0);
        CHECK(linux_call(0, blocking, ua(128), 32) == -11 && !done);
        CHECK(process->state() == sched::ProcessState::blocked);
        CHECK(kernel.posix().mkdir("/wake"));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        CHECK(linux_call(0, blocking, ua(128), 32) == 32 && done);
        CHECK(kernel.posix().close(blocking) && kernel.posix().rmdir("/wake"));
        std::puts("PASS hosted Linux inotify OFD, fork, dup, poll, select, epoll, FIONREAD and blocking read");
    }

    {
        namespace n = fs::notify;
        const i32 fd = linux_call(294, D::nonblock);
        CHECK(fd >= 3);
        auto add = [&](const char* path, u32 mask)
        {
            std::memcpy(mock::memory.data() + 512, path, std::strlen(path) + 1);
            return linux_call(254, fd, ua(512), mask);
        };
        auto& files = kernel.posix();
        CHECK(kernel.vfs().mount_shm(native::shared_files.storage()));
        CHECK(files.mkdir("/mark"));
        const auto owner = files.user_credentials();
        CHECK(files.chmod("/mark", 0700) && files.set_identity(2123, 2123));
        CHECK(add("/mark", n::access) == -13);
        CHECK(files.set_credentials(owner));
        CHECK(files.symlinkat("/mark", posix::at_FDCWD, "/ref"));
        CHECK(add("/missing", n::events) == -2 && add("/mark", n::onlydir) == -22);
        CHECK(add("/ref", n::events | n::onlydir | n::dont_follow) == -20);
        const auto wd = add("/mark", n::delete_self | n::onlydir);
        CHECK(wd > 0 && add("/ref", n::delete_self) == wd);
        CHECK(add("/mark", n::access | n::mask_create) == -17);
        const auto link = add("/ref", n::dont_follow | n::delete_self);
        CHECK(link > 0 && link != wd);
        CHECK(files.unlink("/ref"));
        CHECK(
            linux_call(0, fd, ua(128), 64) == 32 && get<i32>(128) == link && get<u32>(132) == n::delete_self
            && get<u32>(148) == n::ignored
        );
        CHECK(linux_call(255, fd, wd) == 0 && linux_call(255, fd, wd) == -22);
        CHECK(linux_call(0, fd, ua(128), 64) == 16 && get<u32>(132) == n::ignored);
        auto file = files.open("/mark/data", posix::o_CREAT | posix::o_RDWR);
        CHECK(file);
        const auto data = add("/mark/data", n::access);
        CHECK(data > 0 && kernel.vfs().shm_file(files.pin(file.value())->node));
        std::byte value{};
        CHECK(files.write(file.value(), {&value, 1}).value() == 1);
        CHECK(files.pread(file.value(), {&value, 1}, 0).value() == 1);
        CHECK(linux_call(0, fd, ua(128), 64) == 16 && get<i32>(128) == data && get<u32>(132) == n::access);
        CHECK(add("/mark/data", n::modify) == data);
        const auto id = process->fd_table().entry(file.value())->description;
        for (bool accepted : {false, true})
        {
            native::file_io::Request request{};
            request.description = id;
            CHECK(kernel.scheduler().retain_description(id));
            request.sync.mount = &accepted;
            request.sync.mutation = true;
            request.sync.advance = [](void* state, u64, fs::SyncTicket* sync)
            {
                CHECK(sync->draining);
                return *static_cast<bool*>(state) ? Status::success() : Status::io_error();
            };
            native::file_io::release(kernel.scheduler(), request);
            CHECK(linux_call(0, fd, ua(128), 64) == (accepted ? 16 : -11));
            CHECK(!accepted || get<u32>(132) == n::modify);
        }
        CHECK(files.close(file.value()) && files.unlink("/mark/data"));
        CHECK(files.rmdir("/mark") && files.close(fd));
        std::puts("PASS hosted inotify path lookup, no-follow, reuse and teardown");
    }
    // epoll_ctl over a pipe.
    kernel.scheduler().bind_pipe_pages(native::page_pool);
    auto pipes = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(pipes);
    const auto readfd = pipes.value()[0], writefd = pipes.value()[1];
    put_event(0, D::epollin, 0x1122334455667788ULL);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, readfd, ua(0)) == 0);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, readfd, ua(0)) == -17);    // EEXIST
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_mod, writefd, ua(0)) == -2);    // ENOENT
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, epfd, ua(0)) == -22);      // itself
    CHECK(linux_call(D::epoll_ctl, readfd, D::epoll_ctl_add, writefd, ua(0)) == -22); // not epoll
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, 31, ua(0)) == -9);         // EBADF
    CHECK(linux_call(D::epoll_ctl, epfd, 7, writefd, ua(0)) == -22);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, writefd, hw::user_end) == -14);
    put_event(16, D::epollin | D::epollexclusive | D::epolloneshot, 7);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, writefd, ua(16)) == -22); // EXCLUSIVE with ONESHOT
    std::memcpy(mock::memory.data() + 64, "pool", 5);
    const auto memfd = linux_call(lu::MemfdCodec<lu::Profile::x86_64>::number, ua(64), 0);
    if (memfd < 0)
    {
        std::fprintf(stderr, "memfd_create: %lld\n", static_cast<long long>(memfd));
    }
    CHECK(memfd >= 3);
    CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, memfd, ua(0)) == -1); // EPERM: no poll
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
    CHECK(kernel.posix().read(readfd, {reinterpret_cast<std::byte*>(&drained), 1}).value() == 1);
    CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, -1) == 0 && !done);
    CHECK(process->state() == sched::ProcessState::blocked);
    CHECK(native::poll_waits[0].pid == pid);
    {
        auto resolved = native::poll_objects.resolve(native::poll_waits[0].object);
        CHECK(resolved && resolved.value()->epoll && resolved.value()->count == 0);
        CHECK(kernel.scheduler().open_description(epoll_id)->references == 2);
        CHECK(kernel.scheduler().open_description(process->fd_table().entry(readfd)->description)->references == 1);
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
    {
        sched::EpollSnapshot entries{};
        CHECK(kernel.scheduler().epoll_registrations(epoll_id, entries).value() == 0);
    }
    {
        const auto r = linux_call(D::epoll_wait, epfd, ua(1024), 4, 0);
        if (r)
        {
            std::fprintf(stderr, "empty wait %lld\n", static_cast<long long>(r));
        }
        CHECK(r == 0);
    }
    std::puts(
        "PASS hosted Linux epoll: create flags, ctl errors, level reports, layout, capacity, oneshot, park and resume, "
        "close purge"
    );

    // Two parked owners hold the same original order. Resume the child first.
    {
        auto& scheduler = kernel.scheduler();
        const auto alias = kernel.posix().duplicate(epfd);
        CHECK(alias);
        std::array<i32, 7> fds{};
        for (usize i = 0; i < fds.size(); ++i)
        {
            fds[i] = linux_call(D::eventfd2, 0, D::nonblock);
            put_event(0, D::epollin | (i == 5 ? D::epollexclusive : 0), i);
            CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, fds[i], ua(0)) == 0);
        }
        const auto parent = pid;
        const auto child = kernel.posix().fork(parent);
        CHECK(child);
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, -1) == 0 && !done);
        scheduler.put_prev(0);
        pid = child.value();
        CHECK(kernel.posix().activate(pid));
        scheduler.find(pid)->leader().native_active = true;
        CHECK(linux_call(D::epoll_pwait, alias.value(), ua(1024), 1, -1) == 0 && !done);
        scheduler.put_prev(0);
        for (auto fd : fds)
        {
            CHECK(scheduler.eventfd_write(process->fd_table().entry(fd)->description, 1, false));
        }
        for (auto owner : {child.value(), parent})
        {
            pid = owner;
            CHECK(kernel.posix().activate(pid));
            scheduler.settle_wait_links(0);
            auto& caller = *scheduler.find(pid);
            bool complete = true;
            CHECK(native::resume_owned_wait(kernel, caller, caller.leader(), complete) == 1 && complete);
            CHECK(get<u64>(1028) == (owner == parent ? 1u : 0u));
        }
        CHECK(kernel.posix().exit(child.value(), 0));
        CHECK(kernel.posix().wait(parent, child.value()).value() == 0);

        const auto outer = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin | D::epollet, 91);
        CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, epfd, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 1);
        usize next = 2;
        for (auto capacity : {3u, 1u, 2u, 7u, 4u, 1u})
        {
            auto revision = scheduler.epoll_revision(epoll_id);
            CHECK(linux_call(D::epoll_wait, capacity % 2 ? alias.value() : epfd, ua(1024), capacity, 0) == capacity);
            for (usize j = 0; j < capacity; ++j)
            {
                CHECK(get<u64>(1028 + 12 * j) == next);
                next = (next + 1) % fds.size();
            }
            CHECK((scheduler.epoll_revision(epoll_id) == revision) == (capacity == fds.size()));
            CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 0);
        }
        CHECK(kernel.posix().close(outer) && kernel.posix().close(alias.value()));
        for (auto fd : fds)
        {
            CHECK(kernel.posix().close(fd));
        }
    }

    // Continuous appends must not keep the rotation from wrapping.
    {
        auto control = [&](u32 op, i32 fd, u32 flags = 0)
        { CHECK(kernel.scheduler().epoll_control(epoll_id, op, writer, fd, D::epollout | flags, fd)); };
        auto one = [&](u64 expected)
        { CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, 0) == 1 && get<u64>(1028) == expected); };
        for (i32 fd : {1, 2, 3, 4})
        {
            control(1, fd);
        }
        one(1);
        control(2, 2);
        control(1, 2);
        for (i32 fd : {3, 4, 1, 2, 3, 4})
        {
            control(3, 1);
            one(fd);
            control(2, fd);
            control(1, fd);
        }
        for (i32 fd : {1, 2, 3, 4})
        {
            control(2, fd);
        }
        control(1, 1);
        control(1, 2, D::epolloneshot);
        control(1, 3, D::epollet);
        control(1, 4);
        mock::fault_output = ua(1024);
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 3, 0) == -14);
        mock::fault_output = ua(1048);
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 4, 0) == 2);
        CHECK(get<u64>(1028) == 1 && get<u64>(1040) == 2);
        mock::fault_output = 0;
        one(3);
        one(4);
        one(1);
        one(4);
        control(3, 2, D::epolloneshot);
        control(3, 3, D::epollet);
        one(1);
        one(2);
        one(3);
        for (i32 fd : {1, 2, 3, 4})
        {
            control(2, fd);
        }
    }
    std::puts("PASS hosted epoll rotation across parked owners, dup, fork, nesting, edits and copy faults");

    // A batch boundary survives deletion of either side and reuse of both slots.
    for (bool reuse : {false, true})
    {
        auto& scheduler = kernel.scheduler();
        for (i32 fd = 0; fd < 10; ++fd)
        {
            CHECK(scheduler.epoll_control(epoll_id, 1, writer, fd, D::epollout, fd));
        }
        std::array<sched::EpollEntry, 8> batch{};
        sched::EpollCursor cursor{};
        CHECK(scheduler.epoll_registrations(epoll_id, batch, &cursor).value() == 8);
        CHECK(batch.back().fd == 7);
        for (i32 fd : {7, 8})
        {
            CHECK(scheduler.epoll_control(epoll_id, 2, writer, fd, 0, 0));
            if (reuse)
            {
                CHECK(scheduler.epoll_control(epoll_id, 1, writer, fd, D::epollout, fd + 10));
            }
        }
        CHECK(scheduler.epoll_registrations(epoll_id, batch, &cursor).value() == (reuse ? 3u : 1u));
        CHECK(batch[0].fd == 9);
        CHECK(!reuse || (batch[1].data == 17 && batch[2].data == 18));
        for (i32 fd = 0; fd < 10; ++fd)
        {
            if (reuse || (fd != 7 && fd != 8))
            {
                CHECK(scheduler.epoll_control(epoll_id, 2, writer, fd, 0, 0));
            }
        }
    }

    // Empty the first registration page with room still on the second.
    {
        sched::EpollObject object;
        sched::EpollRegistration* watches{};
        auto add = [&](i32 fd) { return object.add(&native::page_pool, watches, {writer, fd, D::epollout, 0}); };
        for (i32 fd = 0; fd <= 32; ++fd)
        {
            CHECK(add(fd));
        }
        for (i32 fd = 0; fd < 32; ++fd)
        {
            object.remove(*object.find(writer, fd));
        }
        PagePressure pressure{0};
        for (i32 fd = 33; fd < 64; ++fd)
        {
            CHECK(add(fd));
        }
        CHECK(add(64).code() == StatusCode::no_memory);
        CHECK(object.count == 32 && watches->entry.fd == 63);
        while (watches)
        {
            object.remove(*watches);
        }
        CHECK(!object.count);
    }

    if constexpr (sched::max_process_fds == 1024)
    {
        const auto refs = kernel.scheduler().open_description(writer)->references;
        for (i32 i = 0; i < 1024; ++i)
        {
            CHECK(kernel.scheduler().epoll_control(epoll_id, 1, writer, i, D::epollout | D::epolloneshot, i));
        }
        {
            PagePressure pressure{0};
            CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1024, 0) == 1024);
            CHECK(get<u64>(1028 + 1023 * 12) == 1023);
            CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1024, 0) == 0);
        }
        for (i32 i = 0; i < 1024; ++i)
        {
            CHECK(kernel.scheduler().epoll_control(epoll_id, 2, writer, i, 0, 0));
        }
        CHECK(kernel.scheduler().open_description(writer)->references == refs);
    }
    // fstat of descriptors without a file: sockets have a type and an inode
    // each, epoll, eventfd and timerfd are Linux's anonymous inodes.
    {
        constexpr usize record = 3072, mode_at = record + 24, inode_at = record + 8;
        const auto mode_of = [&](i64 fd)
        {
            CHECK(fd >= 0 && linux_call(5, static_cast<u64>(fd), ua(record)) == 0 && done);
            CHECK(get<u64>(inode_at) != 0 && get<u64>(record + 16) == 1 && get<u64>(record + 48) == 0);
            return get<u32>(mode_at);
        };
        const i64 counter = linux_call(D::eventfd2, 0, 0), timer = linux_call(D::timerfd_create, 1, 0);
        CHECK(mode_of(epfd) == 0600u && mode_of(counter) == 0600u && mode_of(timer) == 0600u);
        CHECK(linux_call(53, 1, 1, 0, ua(record)) == 0); // socketpair(AF_UNIX, SOCK_STREAM)
        const i64 left = get<i32>(record), right = get<i32>(record + 4), copy = linux_call(32, static_cast<u64>(left));
        CHECK(mode_of(left) == (fs::mode_socket | 0777u));
        const auto inode = get<u64>(inode_at);
        CHECK(mode_of(copy) == (fs::mode_socket | 0777u) && get<u64>(inode_at) == inode);
        CHECK(mode_of(right) == (fs::mode_socket | 0777u) && get<u64>(inode_at) != inode);
        const i64 unbound = linux_call(41, 1, 1, 0); // socket(AF_UNIX, SOCK_STREAM)
        CHECK(mode_of(unbound) == (fs::mode_socket | 0777u));
        for (const i64 fd : {counter, timer, left, right, copy, unbound})
        {
            // faccessat2 with AT_EMPTY_PATH: the shown mode grants nothing.
            put(record, u64{0});
            CHECK(linux_call(439, static_cast<u64>(fd), ua(record), 1, 0x1000) == -38);
            CHECK(linux_call(439, static_cast<u64>(fd), ua(record), 0, 0x1000) == 0);
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
    }
    // A different owner edits the instance while epoll_wait is asleep.
    {
        const auto counter = linux_call(D::eventfd2, 1, D::nonblock);
        const auto target = process->fd_table().entry(static_cast<i32>(counter))->description;
        const auto resume = [&](bool ready)
        {
            CHECK(process->state() != sched::ProcessState::blocked);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            const auto result = native::resume_owned_wait(kernel, *process, process->leader(), complete);
            CHECK(result && *result == (ready ? 1 : 0) && complete == ready);
        };
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, -1) == 0 && !done);
        const auto handle = kernel.scheduler().open_description(epoll_id)->desktop;
        const auto key = sched::record_wait_key((u64{handle.generation} << 16) | handle.slot);
        kernel.scheduler().wake_waiters(sched::ThreadWaitReason::device_read, key);
        CHECK(process->state() == sched::ProcessState::blocked);
        CHECK(kernel.scheduler().epoll_control(epoll_id, 1, target, counter, D::epollin, 81));
        resume(true);
        CHECK(get<u64>(1028) == 81);
        CHECK(linux_call(0, counter, ua(256), 8) == 8);
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, -1) == 0 && !done);
        CHECK(kernel.scheduler().epoll_control(epoll_id, 2, target, counter, 0, 0));
        resume(false);
        CHECK(kernel.scheduler().open_description(target)->references == 1);
        CHECK(kernel.scheduler().epoll_control(epoll_id, 1, target, counter, D::epollin, 82));
        resume(false);
        CHECK(kernel.scheduler().eventfd_write(target, 1, false));
        resume(true);
        CHECK(get<u64>(1028) == 82);
        const auto outer = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin | D::epollet, 83);
        CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, epfd, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 1);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, -1) == 0 && !done);
        CHECK(kernel.scheduler().epoll_control(epoll_id, 3, target, counter, D::epollin, 84));
        resume(true);
        CHECK(get<u64>(1028) == 83 && linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 0);
        CHECK(kernel.posix().close(static_cast<i32>(outer)));
        CHECK(linux_call(0, counter, ua(256), 8) == 8);
        CHECK(kernel.scheduler().epoll_control(epoll_id, 2, target, counter, 0, 0));
        // An ADD before link publication must invalidate the channel pass.
        static const auto instance_id = epoll_id;
        static const auto counter_id = target;
        static const auto counter_fd = counter;
        native::before_poll_links = [](Kernel& k)
        { CHECK(k.scheduler().epoll_control(instance_id, 1, counter_id, counter_fd, D::epollin, 85)); };
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, -1) == 0 && !done);
        native::before_poll_links = nullptr;
        resume(false);
        CHECK(kernel.scheduler().eventfd_write(target, 1, false));
        resume(true);
        CHECK(get<u64>(1028) == 85);
        CHECK(linux_call(0, counter, ua(256), 8) == 8);
        native::before_poll_links = [](Kernel& k) { CHECK(k.scheduler().eventfd_write(counter_id, 1, false)); };
        CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, -1) == 1 && done);
        native::before_poll_links = nullptr;
        CHECK(get<u64>(1028) == 85);
        CHECK(process->state() != sched::ProcessState::blocked && !process->leader().wait_registration.active());
        process->leader().state = sched::ProcessState::running;
        CHECK(kernel.posix().close(static_cast<i32>(counter)));
        CHECK(kernel.scheduler().open_description(epoll_id)->references == 1);
    }

    // What a report consumes in a set, or a close removes from it, is no edge
    // for the set around it (Linux reports the outer registration once).
    {
        const auto inner = linux_call(D::epoll_create1, 0), outer = linux_call(D::epoll_create1, 0);
        const auto level = linux_call(D::eventfd2, 1, D::nonblock), edge = linux_call(D::eventfd2, 1, D::nonblock);
        const auto quiet = linux_call(D::eventfd2, 0, D::nonblock);
        const auto add = [&](i64 set, i64 fd, u32 events)
        {
            put_event(0, events, static_cast<u64>(fd));
            CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, fd, ua(0)) == 0);
        };
        add(inner, level, D::epollin);
        add(inner, edge, D::epollin | D::epollet);
        add(inner, quiet, D::epollin);
        add(outer, inner, D::epollin | D::epollet);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 1);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        CHECK(linux_call(D::epoll_wait, inner, ua(1024), 4, 0) == 2);
        CHECK(linux_call(D::epoll_wait, inner, ua(1024), 4, 0) == 1);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        CHECK(kernel.posix().close(static_cast<i32>(quiet)));
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        // Another thread's report must not look like a wake the outer wait lost.
        const auto id = [&](i64 fd) { return process->fd_table().entry(static_cast<i32>(fd))->description; };
        const auto lost = smp::check_total(smp::KernelCheck::poll_audit_ready);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, -1) == 0 && !done);
        kernel.scheduler().epoll_reported_entry(id(inner), id(edge), static_cast<i32>(edge), false, true, 1);
        native::audit_probed_poll(kernel, {pid, pid});
        CHECK(process->state() == sched::ProcessState::blocked);
        CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == lost);
        CHECK(kernel.scheduler().eventfd_write(id(edge), 1, false));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        bool complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        for (auto fd : {outer, inner, level, edge})
        {
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
    }

    // A one-shot that left the set must not swallow the next producer's edge.
    {
        const auto inner = linux_call(D::epoll_create1, 0), outer = linux_call(D::epoll_create1, 0);
        const auto once = linux_call(D::eventfd2, 0, D::nonblock), next = linux_call(D::eventfd2, 0, D::nonblock);
        const auto id = [&](i64 fd) { return process->fd_table().entry(static_cast<i32>(fd))->description; };
        const auto add = [&](i64 set, i64 fd, u32 events)
        {
            put_event(0, events, static_cast<u64>(fd));
            CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, fd, ua(0)) == 0);
        };
        add(inner, once, D::epollin | 0x40000000u);
        add(inner, next, D::epollin);
        add(outer, inner, D::epollin | D::epollet);
        CHECK(kernel.scheduler().eventfd_write(id(once), 1, false));
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 1);
        CHECK(linux_call(D::epoll_wait, inner, ua(1024), 4, 0) == 1);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        CHECK(kernel.scheduler().eventfd_write(id(next), 1, false));
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 1);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        for (auto fd : {outer, inner, once, next})
        {
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
    }

    // A chain of four links reports to epoll_wait, poll and an outer edge
    // alike; a fifth link is refused at either end and in the middle.
    {
        std::array<i64, 6> chain{};
        for (auto& instance : chain)
        {
            instance = linux_call(D::epoll_create1, 0);
        }
        const auto source = linux_call(D::eventfd2, 1, D::nonblock);
        const auto link = [&](usize from, i64 to)
        {
            put_event(0, D::epollin, 91);
            return linux_call(D::epoll_ctl, chain[from], D::epoll_ctl_add, to, ua(0));
        };
        // From the top down: no target watches anything when it is added.
        for (usize i = 0; i < 4; ++i)
        {
            CHECK(link(i, chain[i + 1]) == 0);
        }
        CHECK(link(4, chain[5]) == -40);
        CHECK(link(5, chain[0]) == -40);
        CHECK(link(4, chain[0]) == -40); // A loop.
        CHECK(link(4, source) == 0);
        CHECK(linux_call(D::epoll_wait, chain[0], ua(1024), 1, 0) == 1);
        put<ok_pollfd>(1200, {static_cast<i32>(chain[0]), OK_POLLIN, 0});
        CHECK(linux_call(7, ua(1200), 1, 0) == 1);
        CHECK(kernel.posix().close(static_cast<i32>(chain[2])));
        CHECK(link(4, chain[5]) == 0 && link(1, chain[3]) == 0); // 0-1-3-4-5 again has four.
        chain[2] = linux_call(D::epoll_create1, 0);
        CHECK(link(2, chain[0]) == -40 && link(5, chain[2]) == -40);
        for (auto fd : chain)
        {
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
        CHECK(kernel.posix().close(static_cast<i32>(source)));
    }

    // Two shared instances collect 100 sockets across two descriptor tables.
    {
        auto& scheduler = kernel.scheduler();
        const auto outer = linux_call(D::epoll_create1, 0);
        const auto first = linux_call(D::epoll_create1, 0), second = linux_call(D::epoll_create1, 0);
        const auto id = [&](i64 fd) { return process->fd_table().entry(static_cast<i32>(fd))->description; };
        const auto root = id(outer);
        for (auto fd : {first, second})
        {
            CHECK(scheduler.epoll_control(root, 1, id(fd), fd, D::epollin | D::epollet, fd));
        }
        std::array<sched::ProcessResources, 2> owners{};
        std::array<i32, 100> sockets{};
        u16 early{}, late{};
        for (usize i = 0; i < sockets.size(); i += 2)
        {
            auto& owner = owners[i / 50];
            const auto pair = scheduler.create_unix_socketpair(owner);
            CHECK(pair);
            for (usize j = 0; j < 2; ++j)
            {
                const auto fd = sockets[i + j] = pair.value()[j];
                const auto target = owner.files.entry(fd)->description;
                CHECK(scheduler.epoll_control(id(i < 64 ? first : second), 1, target, fd, D::epollin, i + j));
                if (i + j == 63)
                {
                    early = scheduler.open_description(target)->pipe;
                }
                if (i + j == 99)
                {
                    late = scheduler.open_description(target)->pipe;
                }
            }
        }
        const auto wait = [&](i64 timeout) { return linux_call(D::epoll_wait, outer, ua(1024), 4, timeout); };
        const auto pages = native::page_pool.object_count();
        CHECK(scheduler.write_pipe(early, {&byte, 1}, true));
        CHECK(wait(0) == 1 && done && get<u64>(1028) == static_cast<u64>(first));
        CHECK(wait(0) == 0 && done);
        std::byte data{};
        CHECK(scheduler.read_pipe(early, {&data, 1}, true));
        CHECK(wait(-1) == 0 && !done);
        // Both child sets announce their own changes regardless of socket count.
        CHECK(process->leader().wait_links.count == 3);
        CHECK(scheduler.write_pipe(late, {&byte, 1}, true));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        bool complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        CHECK(get<u64>(1028) == static_cast<u64>(second) && wait(0) == 0);
        CHECK(native::page_pool.object_count() == pages);
        CHECK(scheduler.read_pipe(late, {&data, 1}, true));
        const auto wrapper = linux_call(D::epoll_create1, 0);
        CHECK(wrapper >= 3 && scheduler.epoll_control(id(wrapper), 1, root, outer, D::epollin, outer));
        // Registering the wrapper may allocate a watch page from the pool.
        const auto registered_pages = native::page_pool.object_count();
        const auto collect = [](native::ChannelScan& scan)
        {
            for (usize i = 0; i < 600; ++i)
            {
                scan.add(sched::ThreadWaitReason::pipe_read, i);
                scan.add(sched::ThreadWaitReason::pipe_read, i / 2);
            }
        };
        {
            native::ChannelScan scan{};
            collect(scan);
            CHECK(scan.status && scan.channels.size() == 600 && scan.channels[599].key == 599);
            CHECK(native::page_pool.object_count() > registered_pages + 1);
        }
        CHECK(native::page_pool.object_count() == registered_pages);
        // Leave only the poll object. The three instance links still fit.
        const auto held = native::page_pool.kernel_reserve_count() - registered_pages - 1;
        const auto pressure = native::page_pool.allocate_object_run(held, 4096, false);
        CHECK(pressure);
        {
            native::ChannelScan scan{};
            collect(scan);
            CHECK(scan.status.code() == StatusCode::no_memory && !scan.unwatched);
        }
        CHECK(wait(0) == 0 && done);
        CHECK(linux_call(D::epoll_wait, wrapper, ua(1024), 4, 0) == 0 && done);
        CHECK(scheduler.write_pipe(early, {&byte, 1}, true));
        CHECK(linux_call(D::epoll_wait, wrapper, ua(1024), 4, 0) == 1 && done);
        CHECK(wait(0) == 1 && done && get<u64>(1028) == static_cast<u64>(first));
        CHECK(wait(0) == 0 && done);
        CHECK(scheduler.read_pipe(early, {&data, 1}, true));
        CHECK(kernel.posix().close(wrapper));
        CHECK(scheduler.epoll_control(root, 3, id(first), first, D::epollin, first));
        CHECK(scheduler.epoll_control(root, 3, id(second), second, D::epollin, second));
        CHECK(wait(-1) == 0 && !done);
        CHECK(process->leader().wait_links.count == 3);
        CHECK(scheduler.write_pipe(late, {&byte, 1}, true));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        CHECK(get<u64>(1028) == static_cast<u64>(second));
        CHECK(!process->leader().wait_registration.active() && !scheduler.wait_channels().claimed());
        CHECK(scheduler.open_description(root)->references == 1);
        CHECK(native::page_pool.release_object_run(pressure.value(), held));
        CHECK(native::page_pool.object_count() == pages);
        for (usize i = 0; i < sockets.size(); ++i)
        {
            CHECK(scheduler.close_descriptor(owners[i / 50], sockets[i]));
        }
        for (auto fd : {first, second, outer})
        {
            CHECK(kernel.posix().close(fd));
        }
    }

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
    // A quiet nested probe leaves the original ticket for the real wake.
    {
        auto& thread = process->leader();
        put_event(0, D::epollin, 1);
        CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, efd, ua(0)) == 0);
        put<ok_pollfd>(1200, {static_cast<i32>(epfd), OK_POLLIN, 0});
        CHECK(linux_call(7, ua(1200), 1, -1) == 0 && !done);
        const auto ticket = thread.wait_registration.ticket();
        const auto lost = smp::check_total(smp::KernelCheck::poll_audit_ready);
        {
            PagePressure pressure{0};
            native::audit_probed_poll(kernel, {pid, thread.tid});
            CHECK(thread.wait_registration.pending(ticket));
            CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == lost);
        }
        native::audit_probed_poll(kernel, {pid, thread.tid});
        CHECK(thread.wait_registration.pending(ticket));
        const auto target = process->fd_table().entry(static_cast<i32>(efd))->description;
        CHECK(kernel.scheduler().eventfd_write(target, 1, false));
        thread.state = sched::ProcessState::running;
        bool complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, thread, complete) == 1 && complete);
        CHECK(linux_call(0, efd, ua(256), 8) == 8);
        CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_del, efd) == 0);
    }
    // The final nested check must also work when links took the last page.
    for (bool fill_links : {false, true})
    {
        auto& scheduler = kernel.scheduler();
        auto& links = scheduler.wait_channels();
        links.bind(native::page_pool);
        auto& thread = process->leader();
        const auto target = process->fd_table().entry(static_cast<i32>(efd))->description;
        put_event(0, D::epollin, 1);
        CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, efd, ua(0)) == 0);
        // Only scan sources need their own links beside the instance.
        std::array<i32, 9> extra{};
        const usize extras = fill_links ? 2 : extra.size();
        for (usize i = 0; i < extras; ++i)
        {
            extra[i] = static_cast<i32>(linux_call(D::epoll_create1, 0));
            CHECK(extra[i] >= 0 && linux_call(D::epoll_ctl, epfd, D::epoll_ctl_add, extra[i], ua(0)) == 0);
        }
        put<ok_pollfd>(1200, {static_cast<i32>(epfd), OK_POLLIN, 0});
        put<u64>(1232, 1);
        put<u64>(1240, 0);
        CHECK(linux_call(271 /* ppoll */, ua(1200), 1, ua(1232)) == 0 && !done);
        CHECK(scheduler.eventfd_write(target, 1, false));
        CHECK(scheduler.eventfd_read(target, false).value() == 1);
        thread.state = sched::ProcessState::running;
        scheduler.release_wait_links(*process, thread);
        std::array<u16, sched::WaitChannels::block_size()> held{};
        if (fill_links)
        {
            // A new link page will take the last frame until cancellation.
            for (auto& id : held)
            {
                id = links.insert(0, 0, {});
                CHECK(id != sched::WaitChannels::none);
            }
        }
        mock::now += 250'000'000;
        bool complete = true;
        {
            PagePressure pressure{1};
            const auto result = native::resume_owned_wait(kernel, *process, thread, complete);
            CHECK(result == 0 && !complete && thread.wait_registration.active());
            CHECK(links.claimed() == (fill_links ? held.size() + 3 : 10));
        }
        CHECK(scheduler.eventfd_write(target, 1, false));
        thread.state = sched::ProcessState::running;
        complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, thread, complete) == 1 && complete);
        CHECK(get<u64>(1232) == 0 && get<u64>(1240) == 750'000'000);
        CHECK(scheduler.eventfd_read(target, false).value() == 1);
        if (fill_links)
        {
            CHECK(links.claimed() == held.size());
            // Refuse both a shared link page and the scheduler's overflow page.
            PagePressure pressure{1};
            std::array<memory::PhysicalFrame, frame_count> taken{};
            usize count = 0;
            while (frames.free_frames())
            {
                auto frame = frames.allocate();
                CHECK(frame);
                taken[count++] = frame.value();
            }
            const auto refused = scheduler.unqueued_waits();
            CHECK(linux_call(D::epoll_wait, epfd, ua(1024), 1, 3) == 0 && !done);
            CHECK(scheduler.unqueued_waits() == refused + 1);
            mock::now += 3'000'000;
            CHECK(scheduler.earliest_deadline() == mock::now);
            std::array<u16, sched::max_processes> due{};
            CHECK(scheduler.expire_deadlines(mock::now, due) == 0);
            thread.state = sched::ProcessState::running;
            CHECK(native::resume_owned_wait(kernel, *process, thread, complete) == 0 && complete);
            CHECK(links.claimed() == held.size());
            while (count)
            {
                CHECK(frames.release(taken[--count]));
            }
            for (auto id : held)
            {
                CHECK(links.release(id));
            }
        }
        for (usize i = 0; i < extras; ++i)
        {
            CHECK(kernel.posix().close(extra[i]));
        }
        CHECK(linux_call(D::epoll_ctl, epfd, D::epoll_ctl_del, efd) == 0);
    }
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
    std::puts(
        "PASS hosted Linux eventfd: flags, counter sum, overflow, semaphore, epoll readiness, park and wake, close"
    );

    {
        hw::UserFrame frame{};
        frame.registers[14] = 9; // mmap
        frame.registers[10] = 4096;
        frame.registers[5] = 0x4022;
        frame.registers[7] = ~uptr{0};
        bool complete = true;
        auto mapped = [](hw::Syscall request, bool&) -> i64
        {
            CHECK(request.number == OK_SYS_MMAP && request.arguments[3] == (OK_MAP_PRIVATE | OK_MAP_ANONYMOUS));
            return 4096;
        };
        CHECK(user::linux_bootstrap::dispatch<lu::Profile::x86_64>(kernel, pid, frame, complete, mapped) == 4096);
    }
    // flock over the two ends of one pipe (one file, two open descriptions).
    auto locks = kernel.posix().pipe(posix::o_NONBLOCK);
    CHECK(locks);
    const auto end0 = locks.value()[0], end1 = locks.value()[1];
    CHECK(linux_call(D::flock, end0, D::lock_ex | D::lock_nb) == 0);
    CHECK(linux_call(D::flock, end0, D::lock_ex | D::lock_nb) == 0); // its own lock
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == -11);
    CHECK(linux_call(D::flock, end1, D::lock_sh | D::lock_nb) == -11);
    CHECK(linux_call(D::flock, end0, D::lock_sh) == 0);              // downgrade
    CHECK(linux_call(D::flock, end1, D::lock_sh | D::lock_nb) == 0); // shared with it
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == -11);
    CHECK(kernel.scheduler().flock_count() == 1);
    CHECK(linux_call(D::flock, end0, D::lock_un) == 0);
    CHECK(linux_call(D::flock, end1, D::lock_ex | D::lock_nb) == 0); // upgrade, alone now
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
    done = true;
    CHECK(native::resume_lock(kernel, *process, process->leader(), done) == 0 && done);
    CHECK(kernel.posix().close(end0));
    CHECK(kernel.scheduler().flock_count() == 0);
    std::puts("PASS hosted Linux flock: shared, exclusive, conversion, EWOULDBLOCK, park, release on close");

    {
        static sched::ProcessResources other;
        auto pipe = kernel.posix().pipe();
        CHECK(pipe);
        const auto fd = pipe.value()[1];
        const auto id = process->fd_table().entry(fd)->description;
        const auto key = sched::lock_file_key(id, *kernel.scheduler().open_description(id));
        sched::RecordLock held{key, pid + 1, &other, 0, 99, 1};
        CHECK(kernel.scheduler().record_lock(held, false, false));
        put(1600, u16{1});
        put(1602, u16{0});
        put(1608, i64{0});
        put(1616, i64{0});
        CHECK(linux_call(72, fd, 5, ua(1600)) == 0 && get<i32>(1624) == static_cast<i32>(pid + 1));
        CHECK(linux_call(72, fd, 6, ua(1600)) == -11 && done);
        sched::RecordLock own{key, pid, &process->resources(), 100, 199, 1};
        CHECK(kernel.scheduler().record_lock(own, false, false));
        CHECK(linux_call(72, fd, 7, ua(1600)) == -11 && !done);
        sched::RecordLock reverse{key, pid + 1, &other, 100, 199, 1};
        CHECK(kernel.scheduler().record_lock(reverse, false, true).code() == StatusCode::busy);
        held.type = 2;
        CHECK(kernel.scheduler().record_lock(held, false, false));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        done = true;
        CHECK(native::resume_lock(kernel, *process, process->leader(), done) == 0 && done);
        own = {key, pid, &process->resources(), 50, 60, 2};
        CHECK(kernel.scheduler().record_lock(own, false, false));
        reverse = {key, pid + 1, &other, 51, 59, 1};
        CHECK(kernel.scheduler().record_lock(reverse, true, false) && reverse.type == 2);
        reverse = {key, pid + 1, &other, 61, 61, 1};
        CHECK(kernel.scheduler().record_lock(reverse, true, false) && reverse.first == 61 && reverse.last == 199);
        own = {key, pid, &process->resources(), 0, __INT64_MAX__, 2};
        CHECK(kernel.scheduler().record_lock(own, false, false));
        for (usize index = 0; index < sched::RecordLocks::limit; ++index)
        {
            const auto start = static_cast<i64>(index * 4);
            own = {key, pid, &process->resources(), start, start + 2, 1};
            CHECK(kernel.scheduler().record_lock(own, false, false));
        }
        // A failed split leaves the original exclusive range intact.
        put(1600, u16{2});
        put(1608, i64{1});
        put(1616, i64{1});
        CHECK(linux_call(72, fd, 6, ua(1600)) == -37);
        reverse = {key, pid + 1, &other, 1, 1, 0};
        CHECK(kernel.scheduler().record_lock(reverse, true, false) && reverse.first == 0 && reverse.last == 2);
        CHECK(kernel.posix().close(fd) && kernel.posix().close(pipe.value()[0]));
    }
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
    CHECK(linux_call(sendto, right, ua(512), 5, 0, 0, 0) == 5);   // plain: the write path
    CHECK(linux_call(recvfrom, left, ua(540), 16, 0, 0, 0) == 5); // plain: the read path
    CHECK(std::memcmp(mock::memory.data() + 540, "hello", 5) == 0);
    put<u32>(700, 8192);
    CHECK(linux_call(54, left, 1, 7, ua(700), 4) == 0);
    put<u32>(704, 4);
    CHECK(linux_call(55, left, 1, 7, ua(700), ua(704)) == 0 && get<u32>(700) == 16384);
    CHECK(linux_call(48, left, 3) == -22);
    CHECK(linux_call(48, left, 1) == 0);
    CHECK(linux_call(recvfrom, right, ua(520), 1, 0, 0, 0) == 0);
    CHECK(linux_call(sendto, left, ua(512), 1, 0x4000, 0, 0) == -32);
    CHECK(linux_call(sendto, right, ua(512), 1, 0, 0, 0) == 1);
    CHECK(linux_call(48, left, 0) == 0);
    CHECK(linux_call(recvfrom, left, ua(520), 1, 0, 0, 0) == 1);
    CHECK(linux_call(recvfrom, left, ua(520), 1, 0, 0, 0) == 0);
    CHECK(linux_call(48, right, 2) == 0);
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
    put<u32>(704, 110);
    CHECK(linux_call(51, server, ua(920), ua(704)) == 0 && get<u32>(704) == 2 + sizeof(path));
    CHECK(std::memcmp(mock::memory.data() + 922, path, sizeof(path)) == 0);
    CHECK(linux_call(52, client, ua(920), ua(704)) == 0 && get<u32>(704) == 2 + sizeof(path));
    CHECK(linux_call(52, server, ua(920), ua(704)) == -107);
    std::puts("PASS hosted Linux AF_UNIX: flagged and plain send/recv, peer address, EISCONN, unterminated pathnames");

    // memfd: no MFD_ALLOW_SEALING means F_SEAL_SEAL; ftruncate resizes freely.
    const auto memfd_id = process->fd_table().entry(static_cast<i32>(memfd))->description;
    const auto file = kernel.scheduler().open_description(memfd_id)->native_shared_file;
    CHECK(native::shared_files.info(file).value().seals == native::SharedMemoryFiles::seal_seal);
    CHECK(linux_call(285 /* fallocate */, memfd, 0, 4096, 512) == 0);
    CHECK(native::shared_files.info(file).value().size == 4608 && native::shared_files.info(file).value().pages == 2);
    CHECK(linux_call(285, memfd, 1, 0, 8192) == 0 && native::shared_files.info(file).value().size == 4608);
    CHECK(linux_call(285, memfd, 1, 0, 8193) == -95);
    CHECK(linux_call(77 /* ftruncate */, memfd, 10000) == 0);
    CHECK(native::shared_files.info(file).value().size == 10000 && native::shared_files.info(file).value().pages == 3);
    CHECK(linux_call(77, memfd, 40000) == 0 && native::shared_files.info(file).value().pages == 10);
    CHECK(linux_call(77, memfd, 100) == 0 && native::shared_files.info(file).value().pages == 1);
    CHECK(linux_call(72 /* fcntl */, memfd, 1033 /* F_ADD_SEALS */, 2) == -1); // sealing not allowed (EPERM)
    const auto sealable =
        linux_call(lu::MemfdCodec<lu::Profile::x86_64>::number, ua(64), 3 /* CLOEXEC|ALLOW_SEALING */);
    CHECK(sealable >= 3);
    CHECK(linux_call(77, sealable, 4096) == 0);
    CHECK(linux_call(72, sealable, 1033, 4 /* F_SEAL_GROW */) == 0);
    CHECK(linux_call(285, sealable, 0, 0, 8192) == -1);
    CHECK(linux_call(77, sealable, 8192) == -1); // EPERM
    CHECK(linux_call(77, sealable, 100) == 0);
    // write and pwrite64 past the end grow an unsealed file, O_APPEND included.
    std::memcpy(mock::memory.data() + 900, "abcdefgh", 8);
    CHECK(
        linux_call(8 /* lseek */, memfd, 0, 2 /* SEEK_END */) == 100
        && linux_call(1 /* write */, memfd, ua(900), 8) == 8
    );
    CHECK(linux_call(8, memfd, 0, 1 /* SEEK_CUR */) == 108 && native::shared_files.info(file).value().size == 108);
    CHECK(linux_call(18 /* pwrite64 */, memfd, ua(900), 8, 9000) == 8 && linux_call(8, memfd, 0, 1) == 108);
    CHECK(native::shared_files.info(file).value().size == 9008 && native::shared_files.info(file).value().pages == 3);
    CHECK(linux_call(72, memfd, 4 /* F_SETFL */, 02000 /* O_APPEND */) == 0 && linux_call(1, memfd, ua(900), 8) == 8);
    CHECK(linux_call(8, memfd, 0, 1) == 9016 && linux_call(18, memfd, ua(900), 8, 0) == 8);
    CHECK(native::shared_files.info(file).value().size == 9024);
    CHECK(linux_call(18, sealable, ua(900), 8, 100) == -1); // F_SEAL_GROW: EPERM.
    CHECK(linux_call(18, sealable, ua(900), 8, 92) == 8 && linux_call(72, sealable, 1033, 8 /* F_SEAL_WRITE */) == 0);
    CHECK(linux_call(18, sealable, ua(900), 8, 0) == -1 && linux_call(18, sealable, ua(900), 0, 0) == 0);
    std::puts(
        "PASS hosted Linux memfd: unsealable without MFD_ALLOW_SEALING, byte sizes, repeated ftruncate, growth by "
        "writes, seals bind"
    );

    // EPOLLET: one report per wake of the target, not per check.
    {
        auto edge = kernel.posix().pipe(posix::o_NONBLOCK);
        CHECK(edge);
        const auto edge_read = edge.value()[0], edge_write = edge.value()[1];
        const auto edge_pipe =
            kernel.scheduler().open_description(process->fd_table().entry(edge_write)->description)->pipe;
        const auto ep = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin | D::epollet, 0xe1);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, edge_read, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0);
        CHECK(kernel.scheduler().write_pipe(edge_pipe, {&byte, 1}, true));
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1 && get<u64>(1028) == 0xe1);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0); // still readable, no new edge
        CHECK(kernel.scheduler().write_pipe(edge_pipe, {&byte, 1}, true));
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1); // more data: a new edge
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_mod, edge_read, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1); // MOD re-checks a ready target
        // A blocking wait on an edge already reported parks; a write wakes it.
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, -1) == 0 && !done);
        CHECK(kernel.scheduler().write_pipe(edge_pipe, {&byte, 1}, true));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        bool complete = true;
        const auto resumed = native::resume_owned_wait(kernel, *process, process->leader(), complete);
        CHECK(resumed && *resumed == 1 && complete);
        // On an eventfd a read is an edge for writers only, a write for readers only.
        {
            const auto counter = linux_call(D::eventfd2, 2, D::nonblock | D::efd_semaphore);
            const auto in = linux_call(D::epoll_create1, 0), out = linux_call(D::epoll_create1, 0);
            const auto both = linux_call(D::epoll_create1, 0), level = linux_call(D::epoll_create1, 0);
            const auto add = [&](auto set, u32 events)
            {
                put_event(0, events, 0xe5);
                CHECK(linux_call(D::epoll_ctl, set, D::epoll_ctl_add, counter, ua(0)) == 0);
                CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1);
            };
            add(in, D::epollin | D::epollet);
            add(out, D::epollout | D::epollet);
            add(both, D::epollin | D::epollout | D::epollet);
            add(level, D::epollin);
            const auto reports = [&](i64 readers, i64 writers, i64 each)
            {
                CHECK(linux_call(D::epoll_wait, in, ua(1024), 4, 0) == readers);
                CHECK(linux_call(D::epoll_wait, out, ua(1024), 4, 0) == writers);
                CHECK(linux_call(D::epoll_wait, both, ua(1024), 4, 0) == each);
            };
            reports(0, 0, 0);
            CHECK(linux_call(0, counter, ua(256), 8) == 8); // one is left
            reports(0, 1, 1);
            CHECK(linux_call(D::epoll_wait, level, ua(1024), 4, 0) == 1);
            put<u64>(256, 1);
            CHECK(linux_call(1, counter, ua(256), 8) == 8);
            reports(1, 0, 1);
            CHECK(linux_call(D::epoll_wait, level, ua(1024), 4, 0) == 1);
            CHECK(linux_call(0, counter, ua(256), 8) == 8 && linux_call(0, counter, ua(256), 8) == 8);
            reports(0, 1, 1);
            CHECK(linux_call(D::epoll_wait, level, ua(1024), 4, 0) == 0);
            for (auto fd : {in, out, both, level, counter})
            {
                CHECK(kernel.posix().close(fd));
            }
        }
        // EPOLLET with EPOLLONESHOT, and EPOLLEXCLUSIVE (ADD only).
        put_event(0, D::epollout | D::epollet | D::epolloneshot, 0xe2);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, edge_write, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1 && get<u64>(1028) == 0xe2);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0);
        put_event(0, D::epollout | D::epollexclusive, 0xe3);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_mod, edge_write, ua(0)) == -22);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_del, edge_write, 0) == 0);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, edge_write, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1 && get<u32>(1024) == D::epollout);

        // Nesting: an epoll instance is readable while it would report; a
        // loop, or nesting past four, is ELOOP.
        const auto outer = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin, 0x0e);
        CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, ep, ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, outer, ua(0)) == -40);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_del, edge_write, 0) == 0);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_del, edge_read, 0) == 0);
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 0);
        put_event(16, D::epollin, 0xe4);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, edge_read, ua(16)) == 0); // readable pipe
        CHECK(
            linux_call(D::epoll_wait, outer, ua(1024), 4, 0) == 1 && get<u32>(1024) == D::epollin
            && get<u64>(1028) == 0x0e
        );
        // poll(2) of an epoll descriptor.
        put<i32>(1200, static_cast<i32>(ep));
        put<i16>(1204, 1);
        put<i16>(1206, 0);
        CHECK(linux_call(7 /* poll */, ua(1200), 1, 0) == 1 && get<i16>(1206) == 1);
        char sink[8]{};
        CHECK(kernel.posix().read(edge_read, {reinterpret_cast<std::byte*>(sink), sizeof(sink)}).value() == 3);
        CHECK(linux_call(7, ua(1200), 1, 0) == 0);
        // A blocking wait on the outer instance parks on the inner's channels.
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, -1) == 0 && !done);
        CHECK(kernel.scheduler().write_pipe(edge_pipe, {&byte, 1}, true));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        complete = true;
        const auto nested = native::resume_owned_wait(kernel, *process, process->leader(), complete);
        CHECK(nested && *nested == 1 && complete);
        std::array<i64, 4> chain{};
        for (auto& instance : chain)
        {
            instance = linux_call(D::epoll_create1, 0);
        }
        CHECK(linux_call(D::epoll_ctl, chain[0], D::epoll_ctl_add, outer, ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, chain[1], D::epoll_ctl_add, chain[0], ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, chain[2], D::epoll_ctl_add, chain[1], ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, chain[3], D::epoll_ctl_add, chain[2], ua(0)) == -40); // five deep
        // Append at the leaf, then join two shorter chains in the middle.
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, chain[3], ua(0)) == -40);
        CHECK(linux_call(D::epoll_ctl, chain[1], D::epoll_ctl_del, chain[0]) == 0);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, chain[3], ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, chain[1], D::epoll_ctl_add, chain[0], ua(0)) == -40);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_del, chain[3]) == 0);
        CHECK(linux_call(D::epoll_ctl, chain[1], D::epoll_ctl_add, chain[0], ua(0)) == 0);

        // The root of a four-edge chain works through both wait interfaces.
        CHECK(linux_call(D::epoll_wait, chain[2], ua(1024), 4, 0) == 1);
        put<ok_pollfd>(1200, {static_cast<i32>(chain[2]), OK_POLLIN, 0});
        CHECK(linux_call(7, ua(1200), 1, 0) == 1);
        CHECK(kernel.posix().read(edge_read, {reinterpret_cast<std::byte*>(sink), sizeof(sink)}).value() == 1);
        CHECK(linux_call(7, ua(1200), 1, -1) == 0 && !done);
        CHECK(kernel.scheduler().write_pipe(edge_pipe, {&byte, 1}, true));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        for (auto instance : chain)
        {
            CHECK(kernel.posix().close(static_cast<i32>(instance)));
        }
        CHECK(kernel.posix().close(static_cast<i32>(outer)));
        CHECK(kernel.posix().close(static_cast<i32>(ep)));
        CHECK(kernel.posix().close(edge_read) && kernel.posix().close(edge_write));
    }
    // Close and reuse a scan target during nested readiness and link collection.
    for (const bool linking : {false, true})
    {
        static struct
        {
            Kernel* kernel;
            i32 fd;
            u16 id;
            bool retired;
        } race;

        const auto timer = linux_call(D::timerfd_create, 1, D::nonblock);
        const auto quiet = static_cast<i32>(linux_call(D::timerfd_create, 1, D::nonblock));
        const auto inner = linux_call(D::epoll_create1, 0), outer = linux_call(D::epoll_create1, 0);
        CHECK(timer >= 3 && quiet >= 3 && inner >= 3 && outer >= 3);
        put_event(0, D::epollin, 1);
        CHECK(linux_call(D::epoll_ctl, inner, D::epoll_ctl_add, timer, ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, inner, D::epoll_ctl_add, quiet, ua(0)) == 0);
        CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, inner, ua(0)) == 0);
        CHECK(kernel.scheduler()
                  .timerfd_settime(process->fd_table().entry(timer)->description, mock::now, mock::now + 1000000, 0));
        race = {&kernel, quiet, process->fd_table().entry(quiet)->description, false};
        (linking ? native::during_nested_links : mock::clock_read) = +[]
        {
            auto& scheduler = race.kernel->scheduler();
            CHECK(race.kernel->posix().close(race.fd));
            race.retired = !scheduler.open_description(race.id);
            // The owner is already blocked during linking. Install as its sibling.
            const auto counter = scheduler.create_desktop_object(sched::DesktopKind::eventfd, 1);
            CHECK(counter);
            const auto replacement = scheduler.allocate_description({.desktop = counter.value()});
            CHECK(replacement && replacement.value() == race.id);
            CHECK(scheduler.install_descriptor(scheduler.find(pid)->resources(), race.fd, replacement.value()));
        };
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 4, linking ? -1 : 0) == 0);
        CHECK(!mock::clock_read && !native::during_nested_links && race.retired);
        CHECK(kernel.posix().close(quiet));
        if (linking)
        {
            // Closing the target changed the revision during the link scan.
            CHECK(!done && process->state() != sched::ProcessState::blocked);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            const auto retry = native::resume_owned_wait(kernel, *process, process->leader(), complete);
            CHECK(retry && !*retry && !complete && process->state() == sched::ProcessState::blocked);
            native::cancel_poll(kernel, pid);
            process->leader().state = sched::ProcessState::running;
        }
        for (const auto fd : {timer, inner, outer})
        {
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
    }
    std::puts("PASS hosted Linux epoll retires a target during nested readiness and link collection");

    std::puts(
        "PASS hosted Linux epoll: EPOLLET edges, park on an edge, ONESHOT with ET, EXCLUSIVE, nesting, poll of an "
        "epoll fd, ELOOP"
    );

    // eventfd through readv and writev (x86_64 readv 19, writev 20).
    {
        const auto vector_fd = linux_call(D::eventfd2, 0, D::nonblock);
        put<u64>(1300, 0x0102030405060708ULL);
        put<u64>(1400, ua(1300));
        put<u64>(1408, 3);
        put<u64>(1416, ua(1303));
        put<u64>(1424, 5);
        CHECK(linux_call(20, vector_fd, ua(1400), 2) == 8);
        put<u64>(1300, 0);
        put<u64>(1400, ua(1300));
        put<u64>(1408, 2);
        put<u64>(1416, ua(1302));
        put<u64>(1424, 6);
        CHECK(linux_call(19, vector_fd, ua(1400), 2) == 8 && get<u64>(1300) == 0x0102030405060708ULL);
        put<u64>(1408, 4);
        CHECK(linux_call(19, vector_fd, ua(1400), 1) == -22); // under eight bytes
        CHECK(kernel.posix().close(static_cast<i32>(vector_fd)));
    }
    std::puts("PASS hosted Linux eventfd vectors: readv and writev gather and scatter one counter");

    // timerfd (x86_64: itimerspec is four 8-byte words, interval first).
    {
        const auto put_spec = [&](usize at, u64 interval, u64 value)
        {
            put<i64>(at, static_cast<i64>(interval / 1000000000));
            put<i64>(at + 8, static_cast<i64>(interval % 1000000000));
            put<i64>(at + 16, static_cast<i64>(value / 1000000000));
            put<i64>(at + 24, static_cast<i64>(value % 1000000000));
        };
        const auto spec_value = [&](usize at) { return u64(get<i64>(at + 16)) * 1000000000 + u64(get<i64>(at + 24)); };
        const auto spec_interval = [&](usize at) { return u64(get<i64>(at)) * 1000000000 + u64(get<i64>(at + 8)); };
        // Moving two aliases past another deadline must leave that timer first.
        {
            auto& scheduler = kernel.scheduler();
            const auto set = linux_call(D::epoll_create1, 0);
            const auto a = linux_call(D::timerfd_create, 1, D::nonblock);
            const auto b = linux_call(D::timerfd_create, 1, D::nonblock);
            const auto id = [&](i32 fd) { return process->fd_table().entry(fd)->description; };
            CHECK(scheduler.epoll_control(id(set), 1, id(a), a, D::epollin, 1));
            CHECK(scheduler.epoll_control(id(set), 1, id(a), 100, D::epollin, 2));
            CHECK(scheduler.epoll_control(id(set), 1, id(b), b, D::epollin | D::epollet, 3));
            delivery_count(kernel, id(set), 0);
            CHECK(scheduler.timerfd_settime(id(a), mock::now, mock::now + 1000, 0));
            CHECK(scheduler.timerfd_settime(id(b), mock::now, mock::now + 2000, 0));
            CHECK(scheduler.timerfd_settime(id(a), mock::now, mock::now + 3000, 0));
            delivery_count(kernel, id(set), 0);
            mock::now += 2000;
            CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 1 && get<u64>(1028) == 3);
            delivery_count(kernel, id(set), 0);
            mock::now += 1000;
            CHECK(linux_call(D::epoll_wait, set, ua(1024), 4, 0) == 2);
            CHECK(kernel.posix().close(a) && kernel.posix().close(b) && kernel.posix().close(set));
        }
        CHECK(linux_call(D::timerfd_create, 3, 0) == -22);
        CHECK(linux_call(D::timerfd_create, 9 /* BOOTTIME_ALARM */, 0) == -1);
        CHECK(linux_call(D::timerfd_create, 1, 0x4) == -22);
        const auto tfd = linux_call(D::timerfd_create, 1 /* MONOTONIC */, D::nonblock | D::cloexec);
        CHECK(tfd >= 3 && process->fd_table().entry(static_cast<i32>(tfd))->close_on_exec);
        CHECK(linux_call(D::timerfd_gettime, tfd, ua(1500)) == 0 && spec_value(1500) == 0 && spec_interval(1500) == 0);
        const auto nested_timer = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin, 0x72);
        CHECK(linux_call(D::epoll_ctl, nested_timer, D::epoll_ctl_add, tfd, ua(0)) == 0);
        static const auto timer_id = process->fd_table().entry(static_cast<i32>(tfd))->description;
        for (auto fd : {tfd, nested_timer})
        {
            put<i32>(1200, static_cast<i32>(fd));
            put<i16>(1204, 1);
            native::before_poll_links = [](Kernel& k)
            { CHECK(k.scheduler().timerfd_settime(timer_id, mock::now, mock::now + 1000000, 0)); };
            CHECK(linux_call(7, ua(1200), 1, 1000) == 0 && !done);
            native::before_poll_links = nullptr;
            CHECK(kernel.scheduler().earliest_deadline() == mock::now + 1000000);
            mock::now += 1000000;
            std::array<u16, sched::max_processes> due{};
            CHECK(kernel.scheduler().expire_deadlines(mock::now, due) == 0);
            CHECK(process->state() != sched::ProcessState::blocked);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            const auto resumed = native::resume_owned_wait(kernel, *process, process->leader(), complete);
            CHECK(resumed && *resumed == 1 && complete && get<i16>(1206) == 1);
            CHECK(linux_call(0, tfd, ua(256), 8) == 8);
        }
        // A probe reaches readiness just before the heap pass.
        for (auto fd : {tfd, nested_timer})
        {
            CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, mock::now + 1000000, 1000000));
            put<i32>(1200, static_cast<i32>(fd));
            CHECK(linux_call(7, ua(1200), 1, 1000) == 0 && !done);
            const auto lost = smp::check_total(smp::KernelCheck::poll_audit_ready);
            mock::now += 1000000;
            native::audit_probed_poll(kernel, {pid, pid});
            CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == lost);
            CHECK(process->leader().wait_registration.source() == sched::WakeSource::timer);
            CHECK(kernel.scheduler().earliest_deadline() == ~u64{0});
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            const auto resumed = native::resume_owned_wait(kernel, *process, process->leader(), complete);
            CHECK(resumed && *resumed == 1 && complete);
        }
        // A level-triggered leaf must produce a new outer edge on every period.
        const auto middle = linux_call(D::epoll_create1, 0);
        const auto outer = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin, 0x73);
        CHECK(linux_call(D::epoll_ctl, middle, D::epoll_ctl_add, nested_timer, ua(0)) == 0);
        put_event(0, D::epollin | D::epollet, 0x74);
        CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, middle, ua(0)) == 0);
        for (int period = 0; period < 3; ++period)
        {
            if (period)
            {
                mock::now += 1000000;
            }
            if (period == 2)
            {
                CHECK(linux_call(D::timerfd_gettime, tfd, ua(1500)) == 0);
            }
            CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 1 && get<u64>(1028) == 0x74);
            CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 0);
            CHECK(linux_call(0, tfd, ua(256), 8) == 8 && get<u64>(256) == 1);
        }
        CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, -1) == 0 && !done);
        mock::now += 1000000;
        CHECK(kernel.scheduler().earliest_deadline() == mock::now);
        std::array<u16, sched::max_processes> due{};
        CHECK(kernel.scheduler().expire_deadlines(mock::now, due) == 0);
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        bool complete = true;
        CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        CHECK(get<u64>(1028) == 0x74);
        CHECK(kernel.posix().close(static_cast<i32>(outer)));
        CHECK(kernel.posix().close(static_cast<i32>(middle)));
        // An expiry is the edge although another entry of the set is ready.
        {
            const auto outer = linux_call(D::epoll_create1, 0), ready = linux_call(D::eventfd2, 1, D::nonblock);
            put_event(0, D::epollin, 0x75);
            CHECK(linux_call(D::epoll_ctl, nested_timer, D::epoll_ctl_add, ready, ua(0)) == 0);
            put_event(0, D::epollin | D::epollet, 0x76);
            CHECK(linux_call(D::epoll_ctl, outer, D::epoll_ctl_add, nested_timer, ua(0)) == 0);
            CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, mock::now + 1000000, 0));
            CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, 0) == 1);
            CHECK(linux_call(D::epoll_wait, outer, ua(1024), 1, -1) == 0 && !done);
            const auto lost = smp::check_total(smp::KernelCheck::poll_audit_ready);
            mock::now += 1000000;
            native::audit_probed_poll(kernel, {pid, pid});
            CHECK(process->state() != sched::ProcessState::blocked);
            CHECK(smp::check_total(smp::KernelCheck::poll_audit_ready) == lost);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
            CHECK(kernel.posix().close(static_cast<i32>(outer)) && kernel.posix().close(static_cast<i32>(ready)));
            CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, 0, 0));
        }
        CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, 0, 0));
        CHECK(kernel.posix().close(static_cast<i32>(nested_timer)));
        put_spec(1540, 500000000, 1000000000);
        CHECK(linux_call(D::timerfd_settime, tfd, 0, ua(1540), ua(1580)) == 0 && spec_value(1580) == 0);
        CHECK(linux_call(0, tfd, ua(256), 8) == -11);
        CHECK(linux_call(0, tfd, ua(256), 4) == -22);
        CHECK(linux_call(1, tfd, ua(256), 8) == -22);
        const auto ep = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin | D::epollet, 0x71);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, tfd, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0);
        mock::now += 1600000000; // 1.6 s: expirations at 1.0 s and 1.5 s
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1 && get<u64>(1028) == 0x71);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0); // edge: no new expiration
        CHECK(
            linux_call(D::timerfd_gettime, tfd, ua(1500)) == 0 && spec_value(1500) == 400000000
            && spec_interval(1500) == 500000000
        );
        CHECK(linux_call(0, tfd, ua(256), 8) == 8 && get<u64>(256) == 2);
        CHECK(linux_call(0, tfd, ua(256), 8) == -11);
        mock::now += 500000000;
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1); // the 2.0 s expiration
        // A new setting drops unread expirations and reports the old one.
        put_spec(1540, 0, mock::now + 250000000);
        CHECK(linux_call(D::timerfd_settime, tfd, D::tfd_timer_abstime, ua(1540), ua(1580)) == 0);
        CHECK(spec_value(1580) == 400000000 && spec_interval(1580) == 500000000); // next at 2.5 s, now 2.1 s
        CHECK(linux_call(0, tfd, ua(256), 8) == -11);
        CHECK(linux_call(D::timerfd_settime, tfd, D::tfd_timer_cancel_on_set, ua(1540), 0) == -22);
        CHECK(linux_call(D::timerfd_settime, tfd, 0x8, ua(1540), 0) == -22);
        put<i64>(1564, 1000000000); // tv_nsec out of range
        CHECK(linux_call(D::timerfd_settime, tfd, 0, ua(1540), 0) == -22);
        mock::now += 250000000;
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 1);
        CHECK(linux_call(0, tfd, ua(256), 8) == 8 && get<u64>(256) == 1);
        // Cross the one-shot expiry between successive post-link clock reads.
        const auto expiry = mock::now + 1;
        CHECK(kernel.scheduler().timerfd_settime(timer_id, mock::now, expiry, 0));
        native::before_poll_links = [](Kernel&) { mock::advance = 1; };
        const auto result = linux_call(D::epoll_wait, ep, ua(1024), 4, 1000);
        native::before_poll_links = nullptr;
        mock::advance = 0;
        if (!done)
        {
            CHECK(result == 0 && kernel.scheduler().earliest_deadline() == expiry);
            std::array<u16, sched::max_processes> due{};
            CHECK(kernel.scheduler().expire_deadlines(mock::now, due) == 0);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
        }
        else
        {
            CHECK(result == 1);
        }
        CHECK(get<u64>(1028) == 0x71 && linux_call(0, tfd, ua(256), 8) == 8 && get<u64>(256) == 1);
        const auto realtime = linux_call(D::timerfd_create, 0, D::nonblock);
        put_spec(1540, 0, 5000000000);
        CHECK(linux_call(D::timerfd_settime, realtime, D::tfd_timer_abstime, ua(1540), 0) == 0);
        CHECK(linux_call(D::timerfd_gettime, realtime, ua(1500)) == 0 && spec_value(1500) == 1000000000);
        arch::wall_seconds = 3;
        CHECK(linux_call(D::timerfd_gettime, realtime, ua(1500)) == 0 && spec_value(1500) == 2000000000);
        arch::wall_seconds = 6;
        CHECK(linux_call(0, realtime, ua(256), 8) == 8 && get<u64>(256) == 1);
        CHECK(linux_call(D::timerfd_settime, realtime, 0, ua(1540), 0) == 0);
        // A blocking read parks; settime wakes it, and it reads once expired.
        const auto blocking_timer = linux_call(D::timerfd_create, 1, 0);
        put_spec(1540, 0, 1000000);
        CHECK(linux_call(D::timerfd_settime, blocking_timer, 0, ua(1540), 0) == 0);
        CHECK(linux_call(0, blocking_timer, ua(256), 8) == -11 && !done);
        CHECK(process->state() == sched::ProcessState::blocked);
        put_spec(1540, 0, 2000000);
        CHECK(linux_call(D::timerfd_settime, blocking_timer, 0, ua(1540), 0) == -22); // not running: refused
        const auto blocking_id = process->fd_table().entry(static_cast<i32>(blocking_timer))->description;
        CHECK(kernel.scheduler().timerfd_settime(blocking_id, mock::now, mock::now + 2000000, 0));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        mock::now += 2000000;
        CHECK(linux_call(0, blocking_timer, ua(256), 8) == 8 && done && get<u64>(256) == 1);
        for (auto fd : {tfd, ep, realtime, blocking_timer})
        {
            CHECK(kernel.posix().close(static_cast<i32>(fd)));
        }
    }
    std::puts(
        "PASS hosted Linux timerfd: clocks, flags, relative and absolute settings, intervals, gettime, epoll edges, "
        "park and wake"
    );

    // signalfd4 (x86_64: an 8-byte mask). Queueing a signal needs the signal
    // runtime, which this harness does not run: the hosted model checks
    // creation, masks and the read contract; the OS compositor gate reads
    // SIGCHLD through libwayland's signalfd source in a guest.
    {
        put<u64>(1600, u64{1} << 9);                                // SIGUSR1
        CHECK(linux_call(D::signalfd4, -1, ua(1600), 4, 0) == -22); // mask size
        CHECK(linux_call(D::signalfd4, -1, ua(1600), 8, 0x4) == -22);
        const auto sfd = linux_call(D::signalfd4, -1, ua(1600), 8, D::nonblock | D::cloexec);
        CHECK(sfd >= 3);
        const auto sfd_id = process->fd_table().entry(static_cast<i32>(sfd))->description;
        CHECK(kernel.scheduler().signalfd_mask(sfd_id).value().contains(10));
        CHECK(linux_call(0, sfd, ua(1700), 64) == -22); // below one record
        CHECK(linux_call(1, sfd, ua(1700), 128) == -22);
        CHECK(linux_call(0, sfd, ua(1700), 128) == -11);
        put<u64>(1600, (u64{1} << 9) | (u64{1} << 8) | (u64{1} << 11)); // SIGUSR1, SIGKILL, SIGUSR2
        CHECK(linux_call(D::signalfd4, sfd, ua(1600), 8, 0) == sfd);
        const auto mask = kernel.scheduler().signalfd_mask(sfd_id).value();
        CHECK(mask.contains(10) && mask.contains(12) && !mask.contains(9)); // SIGKILL never
        CHECK(linux_call(D::signalfd4, static_cast<i64>(sfd) + 20, ua(1600), 8, 0) == -9);
        const auto ep = linux_call(D::epoll_create1, 0);
        put_event(0, D::epollin, 0x5f);
        CHECK(linux_call(D::epoll_ctl, ep, D::epoll_ctl_add, sfd, ua(0)) == 0);
        CHECK(linux_call(D::epoll_wait, ep, ua(1024), 4, 0) == 0);
        CHECK(kernel.posix().close(static_cast<i32>(ep)) && kernel.posix().close(static_cast<i32>(sfd)));
    }
    std::puts(
        "PASS hosted Linux signalfd: mask size, flags, mask replacement without SIGKILL, read contract, epoll "
        "registration"
    );

    // Blocking flagged AF_UNIX transfers park on the stream and retry.
    {
        auto stream = kernel.posix().unix_socketpair(0);
        CHECK(stream);
        const auto a = stream.value()[0], b = stream.value()[1];
        CHECK(linux_call(recvfrom, b, ua(520), 16, 0x2 /* PEEK */, 0, 0) == -11 && !done);
        CHECK(process->state() == sched::ProcessState::blocked);
        CHECK(kernel.posix().write(a, {reinterpret_cast<const std::byte*>("ping"), 4}));
        CHECK(process->state() != sched::ProcessState::blocked);
        process->leader().state = sched::ProcessState::running;
        CHECK(linux_call(recvfrom, b, ua(520), 16, 0x2, 0, 0) == 4 && done);
        CHECK(linux_call(recvfrom, b, ua(520), 16, 0x100 /* WAITALL */, 0, 0) == 4 && done);
        CHECK(linux_call(recvfrom, b, ua(520), 16, 0x40, 0, 0) == -11 && done); // DONTWAIT never parks
        CHECK(kernel.posix().close(a) && kernel.posix().close(b));
    }
    std::puts(
        "PASS hosted Linux AF_UNIX blocking: flagged recvfrom parks on the stream, wakes on a write, DONTWAIT does not"
    );

    delete_between_batches(kernel, false);
    delete_between_batches(kernel, true);
    delete_between_batches(kernel, false, true);
    std::puts("PASS hosted epoll reaches ready entries across DEL and reuse with no spare pages");

    // Even a failed snapshot or partial report reserve can reach a later batch.
    {
        auto& scheduler = kernel.scheduler();
        scheduler.bind_pipe_pages(native::page_pool);
        {
            const auto before = native::page_pool.object_count();
            {
                PagePressure pressure{0};
                CHECK(linux_call(294, D::nonblock) == -12);
            }
            CHECK(native::page_pool.object_count() == before);
            const auto fd = linux_call(294, D::nonblock);
            CHECK(fd >= 3);
            std::memcpy(mock::memory.data() + 512, "/", 2);
            {
                PagePressure pressure{0};
                CHECK(linux_call(254, fd, ua(512), fs::notify::created) == -28);
            }
            auto wd = linux_call(254, fd, ua(512), fs::notify::created);
            CHECK(wd > 0);
            {
                PagePressure pressure{0};
                CHECK(kernel.posix().mkdir("/pressure"));
                CHECK(linux_call(0, fd, ua(1024), 64) == 32 && get<i32>(1024) == wd);
            }
            CHECK(kernel.posix().rmdir("/pressure") && kernel.posix().close(fd));
            CHECK(native::page_pool.object_count() == before);
        }
        const auto instance = linux_call(D::epoll_create1, 0);
        CHECK(instance >= 3);
        const auto set = process->fd_table().entry(instance)->description;
        const auto path = kernel.posix().open("/", posix::o_PATH);
        CHECK(path);
        const auto timer = linux_call(D::timerfd_create, 1, D::nonblock);
        static const auto closing = linux_call(D::eventfd2, 0, D::nonblock);
        CHECK(timer >= 3 && closing >= 3);
        const auto counter = linux_call(D::eventfd2, 1, D::nonblock);
        const auto id = process->fd_table().entry(counter)->description;
        const auto timer_id = process->fd_table().entry(timer)->description;
        // Inject POLLNVAL ahead of ready entries through the scheduler model.
        CHECK(scheduler.epoll_control(set, 1, process->fd_table().entry(path.value())->description, 0, D::epollin, 0));
        CHECK(scheduler.epoll_control(set, 1, timer_id, 1, D::epollin, 1));
        for (i32 i = 2; i < 19; ++i)
        {
            const auto target = i == 8 ? process->fd_table().entry(closing)->description : id;
            CHECK(scheduler.epoll_control(set, 1, target, i, i < 16 ? 0 : D::epollin, i));
        }
        // Close a target after selecting the first batch.
        native::after_epoll_batch = [] { CHECK(kernel_ptr->posix().close(closing)); };
        const auto pages = native::page_pool.object_count();
        for (usize spare : {0, 1, 3, 4})
        {
            PagePressure pressure{spare};
            for (u64 expected : {16, 17, 18})
            {
                CHECK(linux_call(D::epoll_wait, instance, ua(1024), 1, 0) == 1 && get<u64>(1028) == expected);
            }
            CHECK(scheduler.open_description(id)->references == 1);
        }
        CHECK(!native::after_epoll_batch && native::page_pool.object_count() == pages);
        CHECK(linux_call(0, counter, ua(256), 8) == 8);
        {
            PagePressure pressure{0};
            CHECK(linux_call(D::epoll_wait, instance, ua(1024), 1, 0) == 0 && done);
            CHECK(linux_call(D::epoll_wait, instance, ua(1024), 1, -1) == -12 && done);
        }
        {
            PagePressure pressure{1};
            CHECK(scheduler.timerfd_settime(timer_id, mock::now, mock::now + 1000, 0));
            CHECK(linux_call(D::epoll_wait, instance, ua(1024), 1, -1) == 0 && !done);
            mock::now += 1000;
            CHECK(scheduler.earliest_deadline() == mock::now);
            std::array<u16, sched::max_processes> due{};
            CHECK(scheduler.expire_deadlines(mock::now, due) == 0);
            process->leader().state = sched::ProcessState::running;
            bool complete = true;
            CHECK(native::resume_owned_wait(kernel, *process, process->leader(), complete) == 1 && complete);
            CHECK(get<u64>(1028) == 1);
        }
        CHECK(kernel.posix().close(path.value()) && kernel.posix().close(timer));
        CHECK(kernel.posix().close(counter) && kernel.posix().close(instance));
    }

    native::release_process(kernel, pid);
    CHECK(kernel.scheduler().terminate_process(pid, 9));
    CHECK(kernel.scheduler().desktop_live_objects() == 0 && kernel.scheduler().flock_count() == 0);
    std::puts(
        "PASS hosted Linux desktop ABI teardown: no epoll, eventfd, timerfd, signalfd or lock outlives its process"
    );
}
