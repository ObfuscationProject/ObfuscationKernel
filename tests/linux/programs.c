/* Build with -pthread. The worker makes no system calls while waiting for SIGURG. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

int main(void)
{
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
