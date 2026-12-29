/* Linux ABI guest. Run in a writable RAM or ext4 directory. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(test))                                                                                                   \
        {                                                                                                              \
            fprintf(stderr, "FAIL inotify line %d (%s), errno %d\n", __LINE__, #test, errno);                          \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static _Alignas(struct inotify_event) unsigned char buffer[32768];
static size_t used, cursor;
static volatile sig_atomic_t interrupted;

static void receive(int fd)
{
    int count = 0;
    CHECK(ioctl(fd, FIONREAD, &count) == 0 && count > 0 && (size_t)count <= sizeof buffer);
    CHECK(read(fd, buffer, sizeof buffer) == count);
    used = count;
    cursor = 0;
}

static const struct inotify_event* next(void)
{
    CHECK(used - cursor >= sizeof(struct inotify_event));
    const struct inotify_event* e = (const struct inotify_event*)(buffer + cursor);
    cursor += sizeof *e;
    CHECK(e->len <= used - cursor && !(e->len % 16));
    if (e->len)
    {
        CHECK(memchr(e->name, 0, e->len));
    }
    cursor += e->len;
    return e;
}

static uint32_t expect(int wd, uint32_t mask, const char* name)
{
    const struct inotify_event* e = next();
    CHECK(e->wd == wd && e->mask == mask);
    CHECK(name ? e->len && !strcmp(e->name, name) : !e->len);
    return e->cookie;
}

static void save(const char* path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, "text", 4) == 4 && fsync(fd) == 0 && close(fd) == 0);
}

static void editor(int fd, int dir)
{
    int old = inotify_add_watch(fd, "doc", IN_DELETE_SELF);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 123};
    CHECK(ep >= 0 && old >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) == 0);
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    save("work");
    CHECK(rename("work", "doc") == 0);
    struct pollfd p = {.fd = fd, .events = POLLIN};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(fd, &ready);
    struct timeval zero = {0};
    CHECK(select(fd + 1, &ready, NULL, NULL, &zero) == 1 && FD_ISSET(fd, &ready));
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.data.u64 == 123);
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    CHECK(read(fd, buffer, 16) == -1 && errno == EINVAL);
    receive(fd);
    expect(dir, IN_CREATE, "work");
    expect(dir, IN_CLOSE_WRITE, "work");
    uint32_t cookie = expect(dir, IN_MOVED_FROM, "work");
    CHECK(cookie && expect(dir, IN_MOVED_TO, "doc") == cookie);
    expect(old, IN_DELETE_SELF, NULL);
    expect(old, IN_IGNORED, NULL);
    CHECK(cursor == used && read(fd, buffer, sizeof buffer) == -1 && errno == EAGAIN);
    CHECK(unlink("doc") == 0 && epoll_wait(ep, &event, 1, 1000) == 1);
    receive(fd);
    expect(dir, IN_DELETE, "doc");
    CHECK(cursor == used && close(ep) == 0);
}

static void rescan(int fd, int dir)
{
    for (int i = 0; i < 96; ++i)
    {
        CHECK(mkdir("transient", 0700) == 0 && rmdir("transient") == 0);
    }
    save("survivor");
    receive(fd);
    unsigned lost = 0;
    while (cursor < used)
    {
        const struct inotify_event* e = next();
        if (e->mask & IN_Q_OVERFLOW)
        {
            CHECK(e->wd == -1 && !e->len && !e->cookie);
            ++lost;
        }
    }
    CHECK(lost == 1);
    DIR* listing = opendir(".");
    CHECK(listing);
    int found = 0;
    struct dirent* entry;
    while ((entry = readdir(listing)))
    {
        found += !strcmp(entry->d_name, "survivor");
        CHECK(strcmp(entry->d_name, "transient"));
    }
    CHECK(found == 1 && closedir(listing) == 0);
    CHECK(unlink("survivor") == 0);
    receive(fd);
    expect(dir, IN_DELETE, "survivor");
    CHECK(cursor == used);
}

static void on_alarm(int signal_number)
{
    interrupted = signal_number;
}

static void blocking(void)
{
#ifdef SYS_inotify_init
    int fd = (int)syscall(SYS_inotify_init);
#else
    int fd = inotify_init1(0);
#endif
    CHECK(fd >= 0);
    int dir = inotify_add_watch(fd, ".", IN_CREATE | IN_ONESHOT);
    CHECK(dir >= 0);
    struct sigaction action = {.sa_handler = on_alarm};
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGALRM, &action, NULL) == 0);
    alarm(1);
    CHECK(read(fd, buffer, sizeof buffer) == -1 && errno == EINTR && interrupted == SIGALRM);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        _exit(close(fd) || mkdir("child", 0700));
    }
    alarm(5);
    ssize_t size = read(fd, buffer, sizeof buffer);
    alarm(0);
    CHECK(size > 0);
    used = size;
    cursor = 0;
    expect(dir, IN_CREATE | IN_ISDIR, "child");
    expect(dir, IN_IGNORED, NULL);
    int status;
    CHECK(cursor == used && waitpid(child, &status, 0) == child && status == 0);
    CHECK(close(fd) == 0 && rmdir("child") == 0);
}

int main(int argc, char** argv)
{
    char scratch[48];
    CHECK(argc == 1 || (argc == 2 && chdir(argv[1]) == 0));
    snprintf(scratch, sizeof scratch, "inotify-%ld", (long)getpid());
    CHECK(mkdir(scratch, 0700) == 0 && chdir(scratch) == 0);
    save("doc");
    int original = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    CHECK(original >= 0 && (fcntl(original, F_GETFD) & FD_CLOEXEC));
    int fd = dup(original);
    CHECK(fd >= 0 && close(original) == 0);
    int dir = inotify_add_watch(fd, ".", IN_CREATE | IN_DELETE | IN_MOVE | IN_CLOSE_WRITE | IN_ONLYDIR);
    CHECK(dir >= 0);
    editor(fd, dir);
    rescan(fd, dir);
    CHECK(inotify_rm_watch(fd, dir) == 0);
    receive(fd);
    expect(dir, IN_IGNORED, NULL);
    CHECK(cursor == used && close(fd) == 0);
    blocking();
    CHECK(chdir("..") == 0 && rmdir(scratch) == 0);
    puts("PASS Linux inotify atomic save, readiness, overflow rescan, signals and fork");
    return 0;
}
