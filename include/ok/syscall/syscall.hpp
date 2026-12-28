#pragma once

#include "ok/core/fixed.hpp"
#include "ok/core/types.hpp"
#include "ok/sched/scheduler.hpp"

#include <array>
#include <concepts>
#include <optional>
#include <string_view>

namespace ok::syscall
{

enum class Number : u64
{
    read = 0,
    write = 1,
    open = 2,
    close = 3,
    stat = 4,
    fstat = 5,
    lstat = 6,
    poll = 7,
    lseek = 8,
    mmap = 9,
    mprotect = 10,
    munmap = 11,
    brk = 12,
    rt_sigaction = 13,
    rt_sigprocmask = 14,
    ioctl = 16,
    pread64 = 17,
    pwrite64 = 18,
    readv = 19,
    writev = 20,
    access = 21,
    pipe = 22,
    select = 23,
    sched_yield = 24,
    dup = 32,
    dup2 = 33,
    nanosleep = 35,
    getpid = 39,
    socket = 41,
    connect = 42,
    accept = 43,
    sendto = 44,
    recvfrom = 45,
    sendmsg = 46,
    recvmsg = 47,
    shutdown = 48,
    bind = 49,
    listen = 50,
    getsockname = 51,
    getpeername = 52,
    socketpair = 53,
    getsockopt = 55,
    clone = 56,
    fork = 57,
    execve = 59,
    exit = 60,
    wait4 = 61,
    kill = 62,
    uname = 63,
    fcntl = 72,
    fsync = 74,
    fdatasync = 75,
    truncate = 76,
    ftruncate = 77,
    getdents = 78,
    getcwd = 79,
    chdir = 80,
    fchdir = 81,
    rename = 82,
    mkdir = 83,
    rmdir = 84,
    creat = 85,
    link = 86,
    unlink = 87,
    symlink = 88,
    readlink = 89,
    chmod = 90,
    fchmod = 91,
    chown = 92,
    fchown = 93,
    umask = 95,
    gettimeofday = 96,
    getrlimit = 97,
    sysinfo = 99,
    getuid = 102,
    getgid = 104,
    setuid = 105,
    setgid = 106,
    geteuid = 107,
    getegid = 108,
    setpgid = 109,
    getppid = 110,
    getpgrp = 111,
    setsid = 112,
    setreuid = 113,
    setregid = 114,
    setresuid = 117,
    getresuid = 118,
    setresgid = 119,
    getresgid = 120,
    getpgid = 121,
    getsid = 124,
    arch_prctl = 158,
    gettid = 186,
    time = 201,
    futex = 202,
    sched_setaffinity = 203,
    sched_getaffinity = 204,
    getdents64 = 217,
    set_tid_address = 218,
    clock_settime = 227,
    clock_gettime = 228,
    clock_getres = 229,
    clock_nanosleep = 230,
    exit_group = 231,
    openat = 257,
    mkdirat = 258,
    fchownat = 260,
    newfstatat = 262,
    unlinkat = 263,
    renameat = 264,
    linkat = 265,
    symlinkat = 266,
    readlinkat = 267,
    fchmodat = 268,
    faccessat = 269,
    set_robust_list = 273,
    accept4 = 288,
    dup3 = 292,
    pipe2 = 293,
    prlimit64 = 302,
    renameat2 = 316,
    getrandom = 318,
    memfd_create = 319,
    getcpu = 309,
    rseq = 334,
    close_range = 436,
    faccessat2 = 439,
    ok_debug = 1024,
    load_module = 1025,
    fstat_v2 = 1026,
    newfstatat_v2 = 1027,
    console_claim = 1028,
    console_revoke = 1029,
    console_flush = 1030,
    sync_persistent = 1031,
    power_prepare = 1032,
    power_commit = 1033,
    mount_info = 1034,
    pty_pair = 1035,
    child_events = 1036,
    job_create = 1037,
    job_fork = 1038,
    job_signal = 1039,
    job_query = 1040,
};

enum class DispatchMode : u8
{
    trap,
    fast_path,
    vdso_assisted,
};

struct Request
{
    Number number{Number::ok_debug};
    sched::ProcessId caller{0};
    std::array<u64, 6> args{};
};

struct Response
{
    i64 value{0};
    Status status{Status::success()};
};

using Callback = Response (*)(void* context, const Request& request);

inline constexpr usize direct_syscall_limit = 512;

// The caller of the Table::dispatch in progress on each CPU, 0 outside one;
// each entry is written by its own CPU. A user caller must never be served
// from the boot resources (PosixService, A10).
inline constinit std::array<sched::ProcessId, smp::max_cpus> dispatch_callers{};

[[nodiscard]] inline sched::ProcessId dispatch_caller() noexcept
{
    const auto cpu = smp::current_cpu();
    return cpu < dispatch_callers.size() ? dispatch_callers[cpu] : 0;
}

class Handler
{
public:
    virtual ~Handler() = default;
    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual Response invoke(const Request& request) = 0;
};

template <typename F>
concept SyscallCallable = requires(F function, const Request& request) {
    { function(request) } -> std::same_as<Response>;
};

class Table final
{
public:
    void set_mode(DispatchMode mode)
    {
        mode_ = mode;
    }

    [[nodiscard]] DispatchMode mode() const
    {
        return mode_;
    }

    Status register_handler(Number number, Handler& handler);
    Status register_callback(Number number, std::string_view name, void* context, Callback callback);
    Response dispatch(const Request& request);
    // A free syscall's dispatch (WP7a): the direct handlers only, which never
    // change once registered (registration publishes an entry with release
    // order and nothing unregisters). A number without one is nullopt: the
    // caller retries under the kernel lock.
    [[nodiscard]] std::optional<Response> dispatch_free(const Request& request);
    [[nodiscard]] bool has_handler(Number number) const;

    [[nodiscard]] usize handler_count() const
    {
        return handlers_.size();
    }

private:
    struct Entry
    {
        u64 number{0};
        std::string_view name{};
        Handler* handler{nullptr};
        void* context{nullptr};
        Callback callback{nullptr};
    };

    DispatchMode mode_{DispatchMode::trap};
    StaticVector<Entry, 128> handlers_;
    std::array<Entry*, direct_syscall_limit> direct_handlers_{};
};

} // namespace ok::syscall
