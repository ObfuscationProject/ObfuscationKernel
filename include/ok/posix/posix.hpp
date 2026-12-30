#pragma once

#include "ok/core/fixed.hpp"
#include "ok/driver/driver.hpp"
#include "ok/driver/entropy.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/gate.hpp"
#include "ok/user/user.hpp"

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace ok::posix
{

using Fd = i32;

inline constexpr usize max_open_files = sched::max_process_fds;
inline constexpr usize max_memory_mappings = 32;
inline constexpr u32 o_RDONLY = 0x0000;
inline constexpr u32 o_WRONLY = 0x0001;
inline constexpr u32 o_RDWR = 0x0002;
inline constexpr u32 o_APPEND = 0x0008;
inline constexpr u32 o_NONBLOCK = 0x0800;
inline constexpr u32 o_CREAT = 0x0040;
inline constexpr u32 o_EXCL = 0x0080;
inline constexpr u32 o_NOCTTY = 0x0100;
inline constexpr u32 o_NOFOLLOW = 0x020000;
inline constexpr u32 o_TRUNC = 0x0200;
inline constexpr u32 o_CLOEXEC = 0x080000;
inline constexpr u32 o_PATH = 0x400000;
inline constexpr u32 o_DIRECTORY = 0x0200000;
inline constexpr Fd at_FDCWD = -100;
inline constexpr u32 at_SYMLINK_NOFOLLOW = 0x0100;
inline constexpr u32 at_EACCESS = 0x0200;
inline constexpr u32 at_SYMLINK_FOLLOW = 0x0400;
inline constexpr u32 at_EMPTY_PATH = 0x1000;

inline constexpr u32 r_OK = 4;
inline constexpr u32 w_OK = 2;
inline constexpr u32 x_OK = 1;
inline constexpr u32 f_OK = 0;

inline constexpr u32 prot_NONE = 0x0;
inline constexpr u32 prot_READ = 0x1;
inline constexpr u32 prot_WRITE = 0x2;
inline constexpr u32 map_SHARED = 0x01;
inline constexpr u32 map_PRIVATE = 0x02;
inline constexpr u32 map_FIXED = 0x10;
inline constexpr u32 map_ANONYMOUS = 0x20;
inline constexpr u32 map_POPULATE = 0x8000;

inline constexpr u32 f_DUPFD = 0;
inline constexpr u32 f_GETFD = 1;
inline constexpr u32 f_SETFD = 2;
inline constexpr u32 f_GETFL = 3;
inline constexpr u32 f_SETFL = 4;
inline constexpr u32 f_ADD_SEALS = 1033;
inline constexpr u32 f_GET_SEALS = 1034;
inline constexpr u32 mfd_CLOEXEC = 1;
inline constexpr u32 mfd_ALLOW_SEALING = 2;
inline constexpr u32 fd_CLOEXEC = 1;

inline constexpr u32 arch_SET_GS = 0x1001;
inline constexpr u32 arch_SET_FS = 0x1002;
inline constexpr u32 arch_GET_FS = 0x1003;
inline constexpr u32 arch_GET_GS = 0x1004;

inline constexpr u32 futex_WAIT = 0;
inline constexpr u32 futex_WAKE = 1;

enum class SeekWhence : u8
{
    set,
    current,
    end,
};

// Provider provenance is internal metadata, separate from serialized Linux layouts.
// anonymous_inode: an anonymous module file (module-files.md), whose status
// has no file type bits, as Linux's anon_inode files; also epoll, eventfd,
// timerfd and signalfd. anonymous_socket: a socket of any family.
enum class FileStatusProvider : u8
{
    filesystem,
    volatile_shared_file,
    anonymous_inode,
    anonymous_pipe,
    anonymous_socket,
    mqueue
};

struct FileStatus
{
    fs::NodeType type{fs::NodeType::regular};
    usize size{0};
    u32 mode{fs::mode_for(fs::NodeType::regular, 0644u)};
    u32 uid{fs::default_uid};
    u32 gid{fs::default_gid};
    u32 link_count{1};
    u32 block_size{fs::metadata_block_size};
    u64 blocks{0};
    fs::FileAttributes attributes{};
    FileStatusProvider provider{FileStatusProvider::filesystem};
    usize mount_id{fs::VirtualFileSystem::automatic_mount_id};
};

struct ClockTime
{
    i64 seconds{0};
    i64 nanoseconds{0};
};

struct IoVector
{
    uptr base{0};
    usize length{0};
};

enum class ReadinessPolicy : u8
{
    native,
    linux
};
enum class PositionedWritePolicy : u8
{
    native,
    linux_append
};
enum class DirectoryPolicy : u8
{
    native,
    linux
};

enum class ReadyEvents : u16
{
    none = 0,
    readable = 0x01,
    writable = 0x04,
    error = 0x08,
    hangup = 0x10,
    invalid = 0x20,
    read_hangup = 0x2000,
};

[[nodiscard]] constexpr ReadyEvents operator|(ReadyEvents left, ReadyEvents right)
{
    return static_cast<ReadyEvents>(static_cast<u16>(left) | static_cast<u16>(right));
}

[[nodiscard]] constexpr ReadyEvents operator&(ReadyEvents left, ReadyEvents right)
{
    return static_cast<ReadyEvents>(static_cast<u16>(left) & static_cast<u16>(right));
}

constexpr ReadyEvents& operator|=(ReadyEvents& left, ReadyEvents right)
{
    return left = left | right;
}

struct DescriptorReadiness
{
    ReadyEvents events{ReadyEvents::none};
    // The native console input owner must merge its actual buffered state.
    bool console_input{false};
};

struct ResourceLimit
{
    u64 current{0};
    u64 maximum{0};
};

struct SystemInfo
{
    i64 uptime{0};
    u64 total_ram{0};
    u64 free_ram{0};
    u16 process_count{0};
};

struct UnameInfo
{
    FixedString<32> sysname{"ObfuscationKernel"};
    FixedString<32> nodename{"obfuscationos"};
    FixedString<32> release{"0.1.0"};
    FixedString<32> version{"debug"};
    FixedString<32> machine{"unknown"};
};

// A path walk's context whose start (a dirfd's or the cwd's directory) is
// retained for the walk (spec 3.7), so a sibling thread's close or chdir
// cannot release that node while the walk still uses it.
class HeldResolveContext final : public fs::ResolveContext
{
public:
    HeldResolveContext(fs::ResolveContext context, fs::Node* retained) noexcept
        : fs::ResolveContext(context)
        , retained_(retained)
    {
    }

    HeldResolveContext(HeldResolveContext&& other) noexcept
        : fs::ResolveContext(other)
        , retained_(std::exchange(other.retained_, nullptr))
    {
    }

    HeldResolveContext(const HeldResolveContext&) = delete;
    HeldResolveContext& operator=(const HeldResolveContext&) = delete;
    HeldResolveContext& operator=(HeldResolveContext&&) = delete;

    [[nodiscard]] fs::PathHandle take_start()
    {
        retained_ = nullptr;
        return std::exchange(start, {});
    }

    ~HeldResolveContext()
    {
        if (retained_)
        {
            static_cast<void>(retained_->release());
        }
    }

private:
    fs::Node* retained_{};
};

// Keep the request gate private to file I/O, between position and provider.
inline constexpr auto file_write_rank = smp::LockRank::file_write;
static_assert(smp::LockRank::ofd_position < file_write_rank && file_write_rank < smp::LockRank::fs_provider);

class FileWriteGuard final : private NonCopyable
{
public:
    explicit FileWriteGuard(const sched::OpenFileDescription* entry);
    ~FileWriteGuard();

    [[nodiscard]] Status status() const
    {
        return status_;
    }

private:
    smp::ServingGate<file_write_rank>* gate_{};
    Status status_{};
};

class PosixService final
{
public:
    Status initialize(fs::VirtualFileSystem& vfs, driver::ConsoleDriver& console, sched::Scheduler& scheduler);

    [[nodiscard]] bool initialized() const
    {
        return initialized_;
    }

    [[nodiscard]] sched::ProcessId getpid() const;
    [[nodiscard]] sched::ThreadId gettid() const;
    // Caller identity (spec 3.5): getpid, gettid, user_credentials,
    // resources() and thread_local_state() read this CPU's caller and never
    // search the scheduler. The caller is the explicit binding when one is
    // set (a kernel section binds its caller under the kernel lock before it
    // starts and unbinds it before it ends), else the thread the scheduler's
    // CPU slot names. Without either, the boot fallback applies.
    void bind_cpu_caller(smp::CpuId cpu, sched::ProcessControlBlock& process, sched::ThreadControlBlock& thread);
    void unbind_cpu_caller(smp::CpuId cpu);

    // A nested dispatcher borrows the caller's pin, even after close or dup2.
    class FileBinding final : private NonCopyable
    {
    public:
        FileBinding(PosixService& service, Fd fd, const sched::PinnedDescription* pin);
        ~FileBinding();

    private:
        friend class PosixService;
        PosixService& service_;
        Fd fd_;
        const sched::PinnedDescription* pin_;
        const FileBinding* previous_{};
    };

    [[nodiscard]] sched::ProcessId getppid() const;
    Result<sched::ProcessId> getpgid(i32 pid = 0) const;
    Result<sched::ProcessId> getsid(i32 pid = 0) const;
    Result<sched::ProcessId> setsid();
    Status setpgid(i32 pid, i32 group);

    [[nodiscard]] u32 uid() const
    {
        return user_credentials().uid;
    }

    [[nodiscard]] u32 euid() const
    {
        return user_credentials().euid;
    }

    [[nodiscard]] u32 gid() const
    {
        return user_credentials().gid;
    }

    [[nodiscard]] u32 egid() const
    {
        return user_credentials().egid;
    }

    [[nodiscard]] user::UserId getuid() const
    {
        return uid();
    }

    [[nodiscard]] user::UserId geteuid() const
    {
        return euid();
    }

    [[nodiscard]] user::GroupId getgid() const
    {
        return gid();
    }

    [[nodiscard]] user::GroupId getegid() const
    {
        return egid();
    }

    [[nodiscard]] fs::Credentials credentials() const
    {
        const auto ids = user_credentials();
        return {.uid = ids.euid, .gid = ids.egid, .groups = groups()};
    }

    // The caller's supplementary groups; null outside a process.
    [[nodiscard]] const user::GroupList* groups() const;

    [[nodiscard]] user::Credentials user_credentials() const;
    Status activate(sched::ProcessId pid);
    Result<sched::ProcessId> fork();
    Result<sched::ProcessId> fork(sched::ProcessId parent, bool publish = true);
    Status exec(sched::ProcessId pid, arch::CpuContext context, const sched::MemoryMap& memory);
    Status exit(sched::ProcessId pid, i32 code);
    Result<i32> wait(sched::ProcessId parent, sched::ProcessId child);
    Status set_identity(u32 uid, u32 gid);
    Status set_credentials(user::Credentials credentials);
    Result<Fd> open(std::string_view path, u32 flags, u32 mode = 0644);
    Result<Fd> openat(Fd dirfd, std::string_view path, u32 flags, u32 mode = 0644);

    // Admission policy is checked before truncation/publication. Native opens
    // have no extra size bound; a selected Linux ABI may impose MAX_NON_LFS.
    // An unpublished open keeps its slot and description. Path truncate
    // needs only a node reference, even at the descriptor limit.
    struct Truncation
    {
        sched::SchedulerState::DescriptorSlot slot{};
        u16 description{sched::invalid_description};
        fs::Node* node{};
        u32 flags{};
        u64 maximum{};
        // A missing target parks with the retained start until retry or cancellation.
        bool defer_create{};
        std::optional<fs::PathHandle> create_from{};
        fs::notify::PathAlias alias{};
    };

    Result<Fd> openat_limited(
        Fd dirfd,
        std::string_view path,
        u32 flags,
        u32 mode,
        u64 max_regular_size,
        Truncation* pending = nullptr
    );
    Result<usize> copy_to_stream(const sched::OpenFileDescription& target, std::span<const std::byte> data);
    Result<Fd> finish_truncate(Truncation& pending, usize size);
    Result<Fd> publish_truncate(Truncation& pending);
    Result<std::array<Fd, 2>> pipe(u32 flags = 0);
    Result<std::array<Fd, 2>> unix_socketpair(u32 flags = 0, bool datagram = false);
    Result<Fd> unix_socket(u32 flags = 0, bool datagram = false);
    // The syscall owner captures and retains this canonical description before
    // copying any pathname or output capacity from userspace.
    Status bind_unix_description(u16 description, std::string_view path);
    Status listen_unix_description(u16 description, usize backlog);
    // false reports a retained stale socket node, distinct from a missing pathname.
    Result<bool> connect_unix_description(u16 description, std::string_view path, u64* wait_key = nullptr);
    Result<sched::UnixAccept> prepare_unix_accept(u16 description, u32 flags = 0);
    Result<sched::UnixPeerCredentials> unix_peer_credentials(u16 description) const;
    Result<usize> send_unix_rights(
        Fd fd,
        std::span<const std::byte> payload,
        std::span<const Fd> descriptors,
        bool nonblocking = false,
        std::string_view destination = {},
        u64* wait_key = nullptr,
        const sched::OpenFileDescription* expected = nullptr
    );
    Result<sched::UnixReceive> prepare_unix_receive(
        Fd fd,
        std::span<std::byte> preview,
        usize descriptor_capacity,
        bool peek = false,
        bool close_on_exec = false,
        bool nonblocking = false,
        usize credential_capacity = ~usize{0},
        const sched::OpenFileDescription* expected = nullptr
    );
    Result<Fd> memfd_create(std::string_view name, u32 flags);
    // The caller owns the endpoint until this successfully publishes its OFD.
    Result<Fd> install_native_udp(u32 handle, bool close_on_exec = false, bool nonblocking = true);
    // A new descriptor for a desktop object (an epoll instance or eventfd
    // counter, sched/desktop_objects.hpp) the caller created; on failure the
    // object is discarded.
    Result<Fd> install_desktop(sched::DesktopHandle handle, bool close_on_exec, bool nonblocking);
    // A new descriptor for a module file (docs/modules/module-files.md) at the
    // lowest free slot; the caller has taken the reference the description
    // owns and drops it again on failure. `flags`: access mode, O_NONBLOCK.
    Result<Fd> install_module_file(sched::ModuleFileHandle handle, u32 flags, bool close_on_exec);
    // The module file a descriptor of the caller names (fget); bad_descriptor
    // for a closed descriptor or another kind.
    [[nodiscard]] Result<sched::ModuleFileHandle> module_file_of(Fd fd) const;
    // Snapshots and description pins require the serialized boot-CPU service
    // context. A retained ID remains stable until its matching release.
    [[nodiscard]] Result<DescriptorReadiness> ready_events(Fd fd, ReadyEvents requested) const;
    [[nodiscard]] Result<DescriptorReadiness> ready_description(u16 id, ReadyEvents requested) const;
    template <ReadinessPolicy Policy>
    [[nodiscard]] Result<DescriptorReadiness> poll_description(u16 id, ReadyEvents requested) const;
    [[nodiscard]] Result<DescriptorReadiness> epoll_readiness(
        u16 id,
        const sched::PollSource& source,
        ReadyEvents requested
    ) const;
    Status fallocate(Fd fd, u32 mode, i64 offset, i64 length);
    Status close(Fd fd);
    Status close_range(Fd first, Fd last);
    Result<Fd> duplicate(Fd fd, Fd minimum = 0, u32 flags = 0);
    Result<Fd> duplicate_to(Fd fd, Fd target, u32 flags = 0);
    Result<usize> read(Fd fd, std::span<std::byte> out);
    // The pin outlives all chunks and the locks taken for them.
    [[nodiscard]] sched::PinnedDescription pin(Fd fd) const;
    [[nodiscard]] sched::DescriptionPositionLock* file_position_lock(sched::OpenFileDescription* entry, bool writing);
    // The caller commits a read only after the copy to user memory succeeds.
    Result<usize> read_held(const sched::OpenFileDescription& entry, std::span<std::byte> out);
    Result<usize> write_held(sched::OpenFileDescription& entry, std::span<const std::byte> in);
    Result<usize> write_held(sched::OpenFileDescription& entry, std::span<const std::byte> in, bool append);
    Result<usize> pread(const sched::OpenFileDescription& entry, std::span<std::byte> out, usize offset);
    [[nodiscard]] bool positioned_append(const sched::OpenFileDescription& entry);
    template <PositionedWritePolicy Policy>
    Result<usize> pwrite_held(
        const sched::OpenFileDescription& entry,
        std::span<const std::byte> in,
        usize offset,
        u64 maximum_offset,
        bool append
    );
    Result<usize> write(Fd fd, std::span<const std::byte> in);
    Status fsync(Fd fd);
    Status sync_persistent(Fd fd);
    Status ftruncate(Fd fd, usize size);
    Status truncate(std::string_view path, usize size, Truncation* pending = nullptr);
    Result<usize> pread(Fd fd, std::span<std::byte> out, usize offset);
    Result<usize> pwrite(Fd fd, std::span<const std::byte> in, usize offset);
    template <PositionedWritePolicy Policy>
    Result<usize> pwrite_with_policy(
        Fd fd,
        std::span<const std::byte> in,
        usize offset,
        u64 maximum_offset = static_cast<u64>(__INTPTR_MAX__)
    );
    Result<usize> readv(Fd fd, std::span<const IoVector> vectors);
    Result<usize> writev(Fd fd, std::span<const IoVector> vectors);
    Result<usize> seek(Fd fd, i64 offset, SeekWhence whence);
    Status mkdir(std::string_view path, u32 mode = 0755);
    Status mknodat(Fd dirfd, std::string_view path, u32 mode);
    Status mkfifoat(Fd dirfd, std::string_view path, u32 mode);
    Status mkdirat(Fd dirfd, std::string_view path, u32 mode = 0755);
    Status symlinkat(std::string_view target, Fd dirfd, std::string_view path);
    Result<usize> readlinkat(Fd dirfd, std::string_view path, std::span<std::byte> out);
    Result<fs::PathReference> resolve_node(
        Fd dirfd,
        std::string_view path,
        fs::FinalComponent policy = fs::FinalComponent::follow,
        fs::notify::PathAlias* alias = nullptr
    );
    Status link(std::string_view oldpath, std::string_view newpath);
    Status linkat(Fd olddirfd, std::string_view oldpath, Fd newdirfd, std::string_view newpath, u32 flags = 0);
    Status rename(std::string_view oldpath, std::string_view newpath);
    // With rename_NOREPLACE an existing newpath is EEXIST, decided together
    // with the rename itself.
    Status renameat(Fd olddirfd, std::string_view oldpath, Fd newdirfd, std::string_view newpath, u32 flags = 0);
    Status unlink(std::string_view path);
    Status unlinkat(Fd dirfd, std::string_view path, u32 flags = 0);
    Status rmdir(std::string_view path);
    Status chdir(std::string_view path);
    Status fchdir(Fd fd);
    Status access(std::string_view path, u32 mode);
    Status faccessat(Fd dirfd, std::string_view path, u32 mode, u32 flags = 0);
    Status chmod(std::string_view path, u32 mode);
    fs::ModeChangeResult change_mode_at(Fd dirfd, std::string_view path, u32 mode, u32 flags = 0);
    fs::ModeChangeResult change_mode_fd(Fd fd, u32 mode);
    fs::ModeChangeResult change_owner_at(Fd dirfd, std::string_view path, u32 uid, u32 gid, u32 flags = 0);
    fs::ModeChangeResult change_owner_fd(Fd fd, u32 uid, u32 gid);
    Status chown(std::string_view path, u32 uid, u32 gid);
    // statfs of the filesystem holding path; an empty path names the descriptor.
    Result<fs::FilesystemStatistics> statfs(Fd dirfd, std::string_view path);
    // Linux utimensat: an empty path names the descriptor itself. Explicit
    // times need the owner or root; "now" also accepts write access.
    Status utimensat(
        Fd dirfd,
        std::string_view path,
        fs::TimestampChange access,
        fs::TimestampChange modification,
        u32 flags = 0
    );
    Result<i64> fcntl(Fd fd, u32 command, u64 argument);
    Result<i64> ioctl(Fd fd, u64 request, u64 argument);
    // Terminal ioctl subjects are keyed by the open file description.
    [[nodiscard]] Result<sched::TerminalSubject> terminal_descriptor(Fd fd) const;
    Status terminal_check(const sched::TerminalSubject& subject, sched::ConsoleControlOperation operation);
    Result<sched::TerminalReply> terminal_control(
        const sched::TerminalSubject& subject,
        const sched::TerminalRequest& request
    );
    [[nodiscard]] Result<PathString> current_directory();

    [[nodiscard]] PathString getcwd()
    {
        auto path = current_directory();
        return path ? std::move(path.value()) : PathString{};
    }

    Result<FileStatus> stat(std::string_view path);
    Result<FileStatus> statat(Fd dirfd, std::string_view path, u32 flags = 0);
    Result<FileStatus> fstat(Fd fd) const;
    Result<FileStatus> fstat(const sched::PinnedDescription& pinned) const;
    [[nodiscard]] FileStatus terminal_file_status(const sched::TerminalStatus& terminal) const;
    Result<usize> getdents64(Fd fd, std::span<std::byte> out);
    // The serialized consumer copies one complete record; it cannot yield or
    // reenter descriptor operations. Cursor commit follows successful copying.
    template <DirectoryPolicy Policy, typename Consumer>
    requires requires(Consumer consumer, const fs::DirectoryEntry& entry, u64 cookie) {
        { consumer(entry, cookie) } -> std::same_as<Result<usize>>;
    }
    Result<usize> enumerate_directory(Fd fd, Consumer&& consumer, bool dirents = false);
    [[nodiscard]] ClockTime clock_gettime() const;
    [[nodiscard]] ClockTime clock_getres() const;
    Status nanosleep(ClockTime requested, ClockTime* remaining = nullptr);
    [[nodiscard]] UnameInfo uname() const;

    [[nodiscard]] std::string_view hostname() const
    {
        return hostname_.view();
    }

    Status sethostname(std::string_view name)
    {
        if (euid() != 0)
        {
            return Status::permission("hostname requires root");
        }
        return hostname_.assign(name);
    }

    [[nodiscard]] ResourceLimit resource_limit(u32 resource) const;
    [[nodiscard]] SystemInfo system_info() const;
    Result<uptr> brk(uptr address);
    Result<uptr> mmap(uptr address, usize length, u32 protection, u32 flags, Fd fd, usize offset);
    Status mprotect(uptr address, usize length, u32 protection);
    Status munmap(uptr address, usize length);
    Result<i64> arch_prctl(u32 code, uptr address);
    Result<i64> futex(uptr user_address, u32 operation, u32 value);

    // Source ownership remains with the boot distribution. A null source
    // removes access; an absent source fails closed with would_block.
    [[nodiscard]] driver::EntropySource* entropy_source() const
    {
        return entropy_source_;
    }

    void set_entropy_source(driver::EntropySource* source)
    {
        entropy_source_ = source;
        if (scheduler_)
        {
            scheduler_->terminal_namespace().entropy = source;
        }
    }

    Result<usize> getrandom(std::span<std::byte> out, u32 flags = 0);
    Status set_tid_address(uptr address);
    Status set_robust_list(uptr head, usize length);
    Status rseq(uptr control_block, u32 length, i32 flags, u32 signature);
    Status signal_noop();
    Status sched_yield();
    Status exit(i32 code);

    void advance_clock(u64 milliseconds)
    {
        if (milliseconds <= (~u64{0} - monotonic_ticks_) / 1000000)
        {
            monotonic_ticks_ += milliseconds * 1000000;
        }
    }

    void set_monotonic_time(u64 nanoseconds, u64 resolution)
    {
        // Steps on different CPUs publish here; an older reading never
        // moves the clock back.
        if (nanoseconds > monotonic_ticks_)
        {
            monotonic_ticks_ = nanoseconds;
        }
        clock_resolution_ = resolution;
    }

    [[nodiscard]] u32 umask(u32 mask);
    [[nodiscard]] usize open_file_count() const;

private:
    using FileDescriptor = sched::OpenFileDescription;
    static void directory_access(const FileDescriptor& entry);
    using MemoryMapping = sched::MemoryMapping;
    [[nodiscard]] sched::ProcessResources& resources();
    [[nodiscard]] const sched::ProcessResources& resources() const;
    [[nodiscard]] sched::ThreadLocalState& thread_local_state();
    [[nodiscard]] FileDescriptor* descriptor(Fd fd);
    [[nodiscard]] const FileDescriptor* descriptor(Fd fd) const;
    [[nodiscard]] Result<Fd> allocate_fd(Fd minimum = 0);
    // A cwd read whose retain a concurrent chdir overtook is repeated this often.
    static constexpr usize cwd_retain_attempts = 8;
    [[nodiscard]] Result<HeldResolveContext> path_context(Fd dirfd, std::string_view path);
    // The cwd as a retained start (none for a process without one).
    [[nodiscard]] Result<HeldResolveContext> cwd_context(fs::ResolveContext context = {});
    [[nodiscard]] bool working_path(fs::PathHandle start, PathString& output);
    [[nodiscard]] Status copy_descriptor(Fd source, Fd target, u32 flags);
    [[nodiscard]] static bool file_backed(const FileDescriptor& entry, bool writing);
    // Reads preview the current offset. Writes also commit the new offset.
    Result<usize> read_node(const FileDescriptor& entry, std::span<std::byte> out);
    Result<usize> write_node(FileDescriptor& entry, std::span<const std::byte> in, bool append);
    Result<usize> write_shared(FileDescriptor& entry, std::span<const std::byte> in, bool append);

    struct CpuCaller
    {
        sched::ProcessControlBlock* process{};
        sched::ThreadControlBlock* thread{};
    };

    // This CPU's caller (binding, else CPU slot); null process without one.
    [[nodiscard]] CpuCaller caller() const;
    // The boot resources stand in for a missing caller (A10 checks why).
    void boot_fallback(const char* site) const;

    fs::VirtualFileSystem* vfs_{nullptr};
    driver::ConsoleDriver* console_{nullptr};
    sched::Scheduler* scheduler_{nullptr};
    sched::ProcessResources unbound_resources_{};
    sched::ThreadLocalState boot_tls_{};
    FixedString<65> hostname_{"obfuscationos"};
    user::Credentials boot_credentials_{user::kernel_credentials()};
    bool initialized_{false};
    u64 monotonic_ticks_{0};
    u64 clock_resolution_{1000000};
    driver::EntropySource* entropy_source_{nullptr};
    // Each entry is written and read only by its own CPU.
    std::array<CpuCaller, smp::max_cpus> cpu_callers_{};

    // Only the calling CPU installs and removes its binding.
    std::array<const FileBinding*, smp::max_cpus> file_bindings_{};
    [[nodiscard]] const FileBinding* file_binding(Fd fd) const;
};

template <DirectoryPolicy Policy, typename Consumer>
requires requires(Consumer consumer, const fs::DirectoryEntry& entry, u64 cookie) {
    { consumer(entry, cookie) } -> std::same_as<Result<usize>>;
}
Result<usize> PosixService::enumerate_directory(Fd fd, Consumer&& consumer, bool dirents)
{
    auto pinned = pin(fd);
    auto* description = pinned.get();
    if (!description || !description->used)
    {
        return Status::bad_descriptor("bad directory descriptor");
    }
    if (!description->node)
    {
        if constexpr (Policy == DirectoryPolicy::linux)
        {
            return Status::not_directory("descriptor has no directory provider");
        }
        return Status::bad_descriptor("bad directory file descriptor");
    }
    auto metadata = description->node->query_metadata();
    if (!metadata)
    {
        return metadata.status();
    }
    if (metadata.value().type != fs::NodeType::directory)
    {
        return Status::not_directory("descriptor is not a directory");
    }
    // Open-time read authority survives later inode permission changes.
    if (!description->readable)
    {
        return Status::bad_descriptor("directory descriptor is not readable");
    }
    constexpr usize dots = Policy == DirectoryPolicy::linux ? 2 : 0;
    // Entries arrive one listing (page) at a time from the stream position.
    const auto page_at = [&](usize start) -> Result<fs::DirectoryListing>
    {
        auto page = description->node->list_from(
            start,
            dirents && description->node->ram_node() ? fs::DirectoryReadIntent::dirents
                                                     : fs::DirectoryReadIntent::access
        );
        if (page && page.value().count > page.value().entries.size())
        {
            return Status::io_error("directory provider exceeded listing capacity");
        }
        return page;
    };
    // The stream position is read and committed under the position lock.
    const sched::DescriptionPositionGuard position(scheduler_->position_lock(description));
    auto listing = page_at(description->offset > dots ? description->offset - dots : 0);
    if (!listing)
    {
        return listing.status();
    }
    std::array<fs::DirectoryEntry, dots> dot_entries{};
    if constexpr (Policy == DirectoryPolicy::linux)
    {
        dot_entries[0].metadata = metadata.value();
        static_cast<void>(dot_entries[0].name.assign("."));
        auto parent = description->node->lookup_child_retained("..");
        if (!parent)
        {
            return parent.status();
        }
        if (!parent.value())
        {
            return Status::io_error("directory parent is null");
        }
        auto parent_metadata = parent.value()->query_metadata();
        const auto released_parent = parent.value()->release();
        if (!released_parent)
        {
            return released_parent;
        }
        if (!parent_metadata)
        {
            return parent_metadata.status();
        }
        if (parent_metadata.value().type != fs::NodeType::directory)
        {
            return Status::io_error("directory parent is not a directory");
        }
        dot_entries[1].metadata = parent_metadata.value();
        static_cast<void>(dot_entries[1].name.assign(".."));
        for (const auto& dot : dot_entries)
        {
            if (!dot.metadata.attributes.has(fs::Attribute::inode) || !dot.metadata.attributes.inode)
            {
                return Status::unsupported("directory provider has no qualified inode identity");
            }
        }
    }
    usize written = 0, index = 0;
    for (;;)
    {
        const auto position = description->offset;
        if (position >= dots && index == listing.value().count)
        {
            // A short page ends the directory; a full one may be followed by more.
            if (listing.value().count < listing.value().entries.size())
            {
                break;
            }
            listing = page_at(position - dots);
            index = 0;
            if (!listing)
            {
                return written ? Result<usize>{written} : Result<usize>{listing.status()};
            }
            if (!listing.value().count)
            {
                break;
            }
        }
        const auto& source = position < dots ? dot_entries[position] : listing.value().entries[index];
        const auto name = source.name.view();
        if constexpr (Policy == DirectoryPolicy::linux)
        {
            if (name.empty() || name.find('/') != std::string_view::npos || name.find('\0') != std::string_view::npos
                || (position >= dots && (name == "." || name == "..")))
            {
                return written ? Result<usize>{written}
                               : Result<usize>{Status::io_error("invalid directory entry name")};
            }
            if (!source.metadata.attributes.has(fs::Attribute::inode) || !source.metadata.attributes.inode)
            {
                return written ? Result<usize>{written}
                               : Result<usize>{Status::unsupported("entry has no qualified inode identity")};
            }
        }
        const usize next =
            position < dots ? position + 1 : dots + description->node->next_directory_cookie(position - dots, source);
        if (next <= position)
        {
            return written ? Result<usize>{written}
                           : Result<usize>{Status::overflow("directory cookie did not advance")};
        }
        auto emitted = consumer(source, static_cast<u64>(next));
        if (!emitted)
        {
            return written ? Result<usize>{written} : Result<usize>{emitted.status()};
        }
        if (!emitted.value())
        {
            return written;
        }
        if (!written)
        {
            directory_access(*description);
        }
        written += emitted.value();
        description->set_position(next);
        if (position >= dots)
        {
            ++index;
        }
    }
    return written;
}

} // namespace ok::posix
