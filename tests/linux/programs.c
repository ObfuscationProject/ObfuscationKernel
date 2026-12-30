/* Build with -pthread. The worker makes no system calls while waiting for SIGURG. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define CHECK(test)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(test))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "FAIL programs line %d (%s), errno %d\n", __LINE__, #test, errno);                         \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static unsigned char stacks[2][65536];
static volatile sig_atomic_t delivered;
static atomic_int ready;

static void urgent(int signal)
{
    char local;
    const uintptr_t offset = (uintptr_t)&local - (uintptr_t)stacks[1];
    delivered = signal == SIGURG && offset < sizeof(stacks[1]) ? 1 : -1;
}

static void* worker(void* unused)
{
    stack_t old, alternate = {.ss_sp = stacks[1], .ss_size = sizeof(stacks[1])};
    CHECK(!sigaltstack(&alternate, &old) && (old.ss_flags & SS_DISABLE));
    atomic_store(&ready, (int)syscall(SYS_gettid));
    while (!delivered)
    {
    }
    CHECK(delivered == 1 && !sigaltstack(&old, NULL));
    atomic_store(&ready, -1);
    return unused;
}

static void threads(void)
{
    stack_t actual, main_stack = {.ss_sp = stacks[0], .ss_size = sizeof(stacks[0])};
    struct sigaction action = {.sa_handler = urgent, .sa_flags = SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGURG, &action, NULL) && !sigaltstack(&main_stack, NULL));
    sigaddset(&action.sa_mask, SIGURG);
    CHECK(!pthread_sigmask(SIG_UNBLOCK, &action.sa_mask, NULL));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, worker, NULL));
    struct timespec begin, now;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &begin));
    int sent = 0;
    for (;;)
    {
        int tid = atomic_load(&ready);
        if (tid < 0)
        {
            break;
        }
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec - begin.tv_sec < 10);
        if (tid && !sent)
        {
            char path[80];
            snprintf(path, sizeof(path), "/proc/self/task/%d/status", tid);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            char status[128];
            CHECK(fd >= 0 && read(fd, status, sizeof(status)) > 0 && !close(fd));
            CHECK(!syscall(SYS_tgkill, getpid(), tid, SIGURG));
            sent = 1;
        }
        sched_yield();
    }
    CHECK(sent && !pthread_join(thread, NULL));
    CHECK(!sigaltstack(NULL, &actual) && actual.ss_sp == main_stack.ss_sp);
}

static void arena(void)
{
    const size_t page = sysconf(_SC_PAGESIZE), length = 64u << 20;
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    unsigned char* base = mmap(NULL, length, PROT_NONE, flags | MAP_NORESERVE | MAP_STACK, -1, 0);
    CHECK(base != MAP_FAILED);
    unsigned char* p = base + length / 2;
    CHECK(mmap(p, page, PROT_NONE, flags | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED && errno == EEXIST);
    CHECK(!mprotect(p, page, PROT_READ | PROT_WRITE));
    *p = 1;
    CHECK(!madvise(p, page, MADV_DONTDUMP));
    CHECK(!madvise(p, page, MADV_NOHUGEPAGE) || errno == EINVAL);
    CHECK(!madvise(p, page, MADV_DONTNEED) && !*p);
    *p = 2;
    CHECK(!madvise(p, page, MADV_FREE));
    CHECK(mmap(base, page, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) == base);
    CHECK(!*base && !munmap(base, length));
}

static sigjmp_buf escape;
static volatile sig_atomic_t caught, reason;
static volatile uintptr_t fault_address;

static void fault(int signal, siginfo_t* info, void* context)
{
    (void)context;
    caught = signal;
    reason = info->si_code;
    fault_address = (uintptr_t)info->si_addr;
    siglongjmp(escape, 1);
}

static void faults(void)
{
    const int signals[] = {SIGBUS, SIGSEGV, SIGILL, SIGTRAP, SIGFPE};
    struct sigaction old[5], action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < 5; i++)
    {
        CHECK(!sigaction(signals[i], &action, &old[i]));
    }

#if defined(__x86_64__) || defined(__i386__)
    if (!sigsetjmp(escape, 1))
    {
        __asm__ volatile("ud2");
    }
    CHECK(caught == SIGILL && reason == ILL_ILLOPN && fault_address);
    if (!sigsetjmp(escape, 1))
    {
        __asm__ volatile("int3");
    }
    CHECK(caught == SIGTRAP && reason == SI_KERNEL && !fault_address);
    if (!sigsetjmp(escape, 1))
    {
        __asm__ volatile("divl %%ecx" ::"c"(0) : "eax", "edx", "cc");
    }
    CHECK(caught == SIGFPE && reason == FPE_INTDIV && fault_address);
#else
    if (!sigsetjmp(escape, 1))
    {
#if defined(__aarch64__)
        __asm__ volatile("brk #0");
#elif defined(__arm__)
        __asm__ volatile("udf #0");
#elif defined(__riscv)
        __asm__ volatile("ebreak");
#elif defined(__mips__)
        __asm__ volatile("break 0");
#elif defined(__powerpc__)
        __asm__ volatile("trap");
#elif defined(__loongarch__)
        __asm__ volatile("break 0");
#else
        __builtin_trap();
#endif
    }
    CHECK((caught == SIGILL || caught == SIGTRAP) && reason > 0 && fault_address);
#if defined(__arm__) || defined(__aarch64__) || defined(__riscv) || defined(__mips__) || defined(__powerpc__)
    static _Alignas(8) unsigned char data[8];
    volatile uintptr_t unaligned = (uintptr_t)(data + 1);
    if (!sigsetjmp(escape, 1))
    {
        // Linux may fix up the access on a machine that supports it.
        CHECK(__atomic_fetch_add((unsigned*)unaligned, 1, __ATOMIC_SEQ_CST) == 0);
    }
    else
    {
        CHECK(caught == SIGBUS && reason == BUS_ADRALN && fault_address == unaligned);
    }
#endif
#endif
    for (int i = 0; i < 5; i++)
    {
        CHECK(!sigaction(signals[i], &old[i], NULL));
    }
}

static void process_files(void)
{
    const char* paths[] = {
        "meminfo",
        "stat",
        "loadavg",
        "uptime",
        "cpuinfo",
        "self/status",
        "self/maps",
        "self/limits",
        "self/statm",
        "self/cmdline",
        "self/mountinfo",
        "self/auxv",
        "self/comm",
        "sys/kernel/random/boot_id",
        "sys/kernel/random/uuid",
        "sys/vm/overcommit_memory",
        "self/environ"
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
    {
        char path[80], data[128];
        snprintf(path, sizeof(path), "/proc/%s", paths[i]);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        CHECK(fd >= 0);
        ssize_t n = read(fd, data, sizeof(data));
        CHECK(n > 0 || (!n && !strcmp(paths[i], "self/environ")));
        if (strstr(paths[i], "random/"))
        {
            CHECK(n == 37 && data[8] == '-' && data[36] == '\n');
        }
        CHECK(!close(fd));
    }
    int fd = open("/proc/self/fd", O_PATH | O_DIRECTORY);
    CHECK(fd >= 0 && !close(fd));
}

static void process_calls(void)
{
    int saved, signal;
    char name[16], check[16];
    CHECK(!prctl(PR_GET_NAME, name) && !prctl(PR_SET_NAME, "programs-check"));
    CHECK(!prctl(PR_GET_NAME, check) && !strcmp(check, "programs-check") && !prctl(PR_SET_NAME, name));
    CHECK(!prctl(PR_GET_PDEATHSIG, &saved) && !prctl(PR_SET_PDEATHSIG, SIGUSR1));
    CHECK(!prctl(PR_GET_PDEATHSIG, &signal) && signal == SIGUSR1);
    struct rlimit lim;
    CHECK(!getrlimit(RLIMIT_NOFILE, &lim) && !setrlimit(RLIMIT_NOFILE, &lim));
    CHECK(getgroups(0, NULL) >= 0);
#ifdef SYS_clone3
    uint64_t args[11] = {0};
    args[4] = SIGCHLD;
    pid_t pid = syscall(SYS_clone3, args, sizeof(args));
    if (pid < 0)
    {
        CHECK(errno == ENOSYS);
        pid = fork();
    }
#else
    pid_t pid = fork();
#endif
    CHECK(pid >= 0);
    if (!pid)
    {
        CHECK(!prctl(PR_GET_PDEATHSIG, &signal) && !signal);
#if defined(SYS_set_robust_list) && defined(SYS_get_robust_list)
        // Libc can install fresh addresses in the new image before main.
        uintptr_t list[3] = {(uintptr_t)list, 0, 0};
        char old[32];
        snprintf(old, sizeof(old), "%llx", (unsigned long long)(uintptr_t)list);
        CHECK(!syscall(SYS_set_robust_list, list, sizeof(list)));
        CHECK(syscall(SYS_set_tid_address, list + 1) == getpid());
        execl("/proc/self/exe", "programs", "--after-exec", old, (char*)NULL);
        _exit(2);
#else
        _exit(23);
#endif
    }
    CHECK(!prctl(PR_SET_PDEATHSIG, saved));
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    int fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd >= 0)
    {
        siginfo_t info;
        CHECK(!syscall(SYS_pidfd_send_signal, fd, 0, NULL, 0));
        CHECK(!syscall(SYS_waitid, 3, fd, &info, WEXITED | WNOWAIT, NULL));
        CHECK(info.si_pid == pid && info.si_code == CLD_EXITED && info.si_status == 23);
        CHECK(!close(fd));
    }
    else
    {
        CHECK(errno == ENOSYS);
    }
#endif
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 23);
}

static void file_calls(void)
{
#ifdef SYS_memfd_create
    int file = syscall(SYS_memfd_create, "programs", 2), pipes[2];
    CHECK(file >= 0 && !pipe(pipes));
    CHECK(write(file, "test", 4) == 4);
    off_t at = 0;
    CHECK(splice(file, &at, pipes[1], NULL, 4, SPLICE_F_MORE) == 4 && at == 4);
    CHECK(splice(pipes[0], NULL, file, &at, 4, SPLICE_F_NONBLOCK) == 4 && at == 8);
    at = 4;
    CHECK(sendfile(pipes[1], file, &at, 4) == 4 && at == 8);
    char data[4];
    CHECK(read(pipes[0], data, 4) == 4 && !memcmp(data, "test", 4));
    CHECK(!close(pipes[0]) && !close(pipes[1]));
#ifdef SYS_copy_file_range
    int64_t from = 0, to = 8;
    CHECK(syscall(SYS_copy_file_range, file, &from, file, &to, 4, 0) == 4 && from == 4 && to == 12);
#endif
    CHECK(!fallocate(file, 3, 1, 2) && pread(file, data, 4, 0) == 4 && !memcmp(data, "t\0\0t", 4));
#ifdef F_OFD_SETLK
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(!fcntl(file, F_OFD_SETLK, &lock));
    lock.l_type = F_UNLCK;
    CHECK(!fcntl(file, F_OFD_SETLKW, &lock));
#endif
#ifdef F_ADD_SEALS
    CHECK(!fcntl(file, F_ADD_SEALS, F_SEAL_GROW) && (fcntl(file, F_GET_SEALS) & F_SEAL_GROW));
    CHECK(ftruncate(file, 64) == -1 && errno == EPERM);
#ifdef F_SEAL_FUTURE_WRITE
    CHECK(!fcntl(file, F_ADD_SEALS, F_SEAL_FUTURE_WRITE));
    CHECK(pwrite(file, "x", 1, 0) == -1 && errno == EPERM);
#endif
#endif
#ifdef SYS_close_range
    CHECK(!syscall(SYS_close_range, file, file, 4) && fcntl(file, F_GETFD) == FD_CLOEXEC);
#endif
    CHECK(!close(file));
#endif
}

static void tcp_options(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    const int options[] = {TCP_CORK, TCP_QUICKACK, TCP_USER_TIMEOUT, TCP_KEEPIDLE, TCP_KEEPINTVL, TCP_KEEPCNT};
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++)
    {
        int value = i == 2 ? 700 : 1, seen = 0;
        socklen_t length = sizeof(seen);
        CHECK(!setsockopt(fd, IPPROTO_TCP, options[i], &value, sizeof(value)));
        CHECK(!getsockopt(fd, IPPROTO_TCP, options[i], &seen, &length) && length == sizeof(seen) && seen == value);
    }
    unsigned char info[104];
    socklen_t length = sizeof(info);
    CHECK(!getsockopt(fd, IPPROTO_TCP, TCP_INFO, info, &length) && length == sizeof(info) && info[0] == 7);
    CHECK(!close(fd));
}

int main(int argc, char** argv)
{
#if defined(SYS_set_robust_list) && defined(SYS_get_robust_list)
    if (argc == 3 && !strcmp(argv[1], "--after-exec"))
    {
        uintptr_t old = (uintptr_t)strtoull(argv[2], NULL, 16);
        void* head = NULL;
        size_t length = 0;
        CHECK(
            !syscall(SYS_get_robust_list, 0, &head, &length) && (uintptr_t)head != old
            && length == 3 * sizeof(uintptr_t)
        );
#ifdef PR_GET_TID_ADDRESS
        int result = prctl(PR_GET_TID_ADDRESS, &head);
        CHECK(result < 0 ? errno == EINVAL : (uintptr_t)head != old + sizeof(uintptr_t));
#endif
        return 23;
    }
#endif
    faults();
    process_files();
    process_calls();
    file_calls();
    if (argc == 2 && !strcmp(argv[1], "--no-inet"))
    {
        puts("SKIP TCP options (--no-inet)");
    }
    else
    {
        tcp_options();
    }
    char data[256];
    CHECK(readlink("/proc/self/exe", data, sizeof(data)) > 0 && data[0] == '/');
    cpu_set_t cpus;
    CHECK(!sched_getaffinity(0, sizeof(cpus), &cpus) && CPU_COUNT(&cpus) > 0);
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_BOOTTIME, &ts) && !clock_gettime(CLOCK_MONOTONIC_RAW, &ts));
    CHECK(syscall(SYS_getrandom, data, 16, 2) == 16 && syscall(SYS_getrandom, data, 16, 4) == 16);
    CHECK(syscall(SYS_getrandom, data, 0, 6) == -1 && errno == EINVAL);
    int fd = eventfd(0, EFD_NONBLOCK), ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(fd >= 0 && ep >= 0);
    CHECK(!ioctl(fd, FIOCLEX, 0) && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(!ioctl(fd, FIONCLEX, 0) && !fcntl(fd, F_GETFD));
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = UINT64_C(0xabcd123456789012)}, out;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event));
    uint64_t one = 1;
    CHECK(write(fd, &one, sizeof(one)) == sizeof(one));
    CHECK(epoll_pwait(ep, &out, 1, 0, NULL) == 1 && out.data.u64 == event.data.u64);
    CHECK(!epoll_pwait(ep, &out, 1, 0, NULL));
#ifdef SYS_epoll_pwait2
    int64_t timeout[2] = {0};
    CHECK(!syscall(SYS_epoll_pwait2, ep, &out, 1, timeout, NULL, 0) || errno == ENOSYS);
#endif
    int pair[2], bytes;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(write(pair[0], "abc", 3) == 3 && !ioctl(pair[1], FIONREAD, &bytes) && bytes == 3);
    CHECK(!close(pair[0]) && !close(pair[1]));
    CHECK(!close(ep) && !close(fd));
    arena();
    threads();
    puts("PASS linux programs");
    return 0;
}
