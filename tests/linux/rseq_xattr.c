/* Static musl build instructions are in docs/qualification/LINUX_ABI_2.md. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(test))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "line %d failed %s errno=%d\n", __LINE__, #test, errno);                                   \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
#define FAIL(call, code) CHECK((call) == -1 && errno == (code))

struct area
{
    uint32_t start, cpu;
    uint64_t cs;
    uint32_t flags, node, cid, reserved;
} __attribute__((aligned(32)));

static long registration(struct area* area, unsigned flags)
{
    return syscall(SYS_rseq, area, sizeof(*area), flags, 0x53053053);
}

static void* worker(void* arg)
{
    struct area area = {.cpu = UINT32_MAX};
    CHECK(registration(&area, 0) == 0);
    CHECK(area.start == area.cpu && area.cpu == (unsigned)sched_getcpu());
    CHECK(registration(&area, 1) == 0);
    CHECK(!area.start && area.cpu == UINT32_MAX);
    return arg;
}

#ifdef __x86_64__
static void tick(int signal)
{
    (void)signal;
}

static void preempt(struct area* area)
{
    /* Publish the descriptor and spin until a timer interrupts this thread. */
    CHECK(signal(SIGALRM, tick) != SIG_ERR);
    struct itimerval timer = {{0, 10000}, {0, 10000}};
    CHECK(!setitimer(ITIMER_REAL, &timer, NULL));
    unsigned aborted;
    __asm__ volatile(".pushsection .rodata\n"
                     ".balign 32\n"
                     "1: .long 0,0\n"
                     ".quad 2f, 3f-2f, 4f\n"
                     ".popsection\n"
                     "lea 1b(%%rip), %%rax\n"
                     "mov $200000000, %%ecx\n"
                     "mov %%rax, %1\n"
                     "2: dec %%ecx\n"
                     "jnz 2b\n"
                     "3: xor %0, %0\n"
                     "jmp 5f\n"
                     ".long 0x53053053\n"
                     "4: mov $1, %0\n"
                     "5:\n"
                     : "=r"(aborted), "=m"(area->cs)
                     :
                     : "rax", "rcx", "memory", "cc");
    timer = (struct itimerval){0};
    CHECK(!setitimer(ITIMER_REAL, &timer, NULL));
    CHECK(aborted && !area->cs);
}
#endif

int main(int argc, char** argv)
{
    struct area area = {.cpu = UINT32_MAX};
    if (argc == 2 && !strcmp(argv[1], "--after-exec"))
    {
        CHECK(!registration(&area, 0));
        CHECK(!registration(&area, 1));
        return 0;
    }
    FAIL(registration(&area, 1), EINVAL);
    FAIL(registration(&area, 2), EINVAL);
    FAIL(syscall(SYS_rseq, &area, 31, 0, 0), EINVAL);
    FAIL(syscall(SYS_rseq, (char*)&area + 1, 32, 0, 0), EINVAL);
    CHECK(!registration(&area, 0));
    CHECK(area.start == area.cpu && area.cpu == (unsigned)sched_getcpu());
    FAIL(registration(&area, 0), EBUSY);
    FAIL(syscall(SYS_rseq, &area, 32, 1, 0), EPERM);
#ifdef __x86_64__
    preempt(&area);
#endif
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, worker, NULL));
    CHECK(!pthread_join(thread, NULL));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        CHECK(!registration(&area, 1));
        CHECK(!registration(&area, 0));
        execl(argv[0], argv[0], "--after-exec", (char*)NULL);
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!registration(&area, 1) && area.cpu == UINT32_MAX);
    puts("rseq ok");
    if (argc == 2 && !strcmp(argv[1], "--rseq-only"))
    {
        return 0;
    }

#ifdef SYS_time
    long seconds;
    long sampled = syscall(SYS_time, &seconds);
    CHECK(sampled > 0 && seconds == sampled);
    CHECK(syscall(SYS_time, NULL) >= sampled);
    FAIL(syscall(SYS_time, (void*)1), EFAULT);
    puts("time ok");
#endif

    char path[] = "/tmp/attr-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    const char* name = "user.probe";
    FAIL(getxattr(path, name, NULL, 0), ENOTSUP);
    FAIL(lgetxattr(path, name, NULL, 0), ENOTSUP);
    FAIL(fgetxattr(fd, name, NULL, 0), ENOTSUP);
    FAIL(setxattr(path, name, "x", 1, 0), ENOTSUP);
    FAIL(lsetxattr(path, name, "x", 1, 0), ENOTSUP);
    FAIL(fsetxattr(fd, name, "x", 1, 0), ENOTSUP);
    FAIL(listxattr(path, NULL, 0), ENOTSUP);
    FAIL(llistxattr(path, NULL, 0), ENOTSUP);
    FAIL(flistxattr(fd, NULL, 0), ENOTSUP);
    FAIL(removexattr(path, name), ENOTSUP);
    FAIL(lremovexattr(path, name), ENOTSUP);
    FAIL(fremovexattr(fd, name), ENOTSUP);
    FAIL(setxattr(path, name, NULL, 0, 4), EINVAL);
    FAIL(setxattr(path, name, NULL, 65537, 0), E2BIG);
    FAIL(fgetxattr(fd, "", NULL, 0), ERANGE);
    int pathfd = open(path, O_PATH);
    CHECK(pathfd >= 0);
    FAIL(flistxattr(pathfd, NULL, 0), EBADF);
    CHECK(!close(pathfd));
    CHECK(!unlink(path));
    FAIL(getxattr(path, name, NULL, 0), ENOENT);
    CHECK(!symlink("missing-target", path));
    FAIL(getxattr(path, name, NULL, 0), ENOENT);
    FAIL(lgetxattr(path, name, NULL, 0), ENOTSUP);
    CHECK(!unlink(path));
    CHECK(!close(fd));
    FAIL(flistxattr(fd, NULL, 0), EBADF);
    puts("xattr ok");
    return 0;
}
