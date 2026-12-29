/* Linux ABI guest. Run in a writable RAM or ext4 directory. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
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

static void pause_ms(long ms)
{
    const struct timespec delay = {.tv_nsec = ms * 1000000};
    nanosleep(&delay, NULL);
}

/* An opener that waits for its peer reports the name the file has by then. */
static void parked(void)
{
    CHECK(mkfifo("pipe", 0600) == 0);
    int fd = inotify_init1(IN_NONBLOCK);
    int dir = inotify_add_watch(fd, ".", IN_OPEN | IN_CLOSE_WRITE | IN_MOVE);
    CHECK(fd >= 0 && dir >= 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        int end = open("pipe", O_WRONLY);
        _exit(end < 0 || close(end));
    }
    pause_ms(300);
    CHECK(read(fd, buffer, sizeof buffer) == -1 && errno == EAGAIN);
    CHECK(rename("pipe", "tube") == 0);
    int reader = open("tube", O_RDONLY);
    int status;
    CHECK(reader >= 0 && waitpid(child, &status, 0) == child && status == 0);
    receive(fd);
    expect(dir, IN_MOVED_FROM, "pipe");
    expect(dir, IN_MOVED_TO, "tube");
    unsigned opens = 0, closes = 0;
    while (cursor < used)
    {
        const struct inotify_event* e = next();
        CHECK(e->wd == dir && !strcmp(e->name, "tube") && (e->mask == IN_OPEN || e->mask == IN_CLOSE_WRITE));
        opens += e->mask == IN_OPEN;
        closes += e->mask == IN_CLOSE_WRITE;
    }
    /* Equal records that nobody has read yet become one. */
    CHECK(opens && opens <= 2 && closes == 1);
    CHECK(close(reader) == 0 && close(fd) == 0 && unlink("tube") == 0);
}

/* The parent hears about a directory however the path names it. */
static void dots(void)
{
    CHECK(mkdir("sub", 0700) == 0 && mkdir("sub/inner", 0700) == 0);
    if (chmod("sub", 0700) && errno == EOPNOTSUPP)
    {
        puts("SKIP dots: this file system keeps no modes");
        CHECK(rmdir("sub/inner") == 0 && rmdir("sub") == 0);
        return;
    }
    int fd = inotify_init1(IN_NONBLOCK);
    int dir = inotify_add_watch(fd, ".", IN_ATTRIB);
    CHECK(fd >= 0 && dir >= 0);
    static const char* const paths[] = {"sub/.", "sub/inner/..", "sub"};
    for (size_t i = 0; i < sizeof paths / sizeof *paths; ++i)
    {
        CHECK(chmod(paths[i], i % 2 ? 0700 : 0750) == 0);
        receive(fd);
        expect(dir, IN_ATTRIB | IN_ISDIR, "sub");
        CHECK(cursor == used);
    }
    CHECK(chdir("sub") == 0 && chmod(".", 0700) == 0);
    receive(fd);
    expect(dir, IN_ATTRIB | IN_ISDIR, "sub");
    CHECK(cursor == used && chdir("inner") == 0 && chmod("..", 0750) == 0);
    receive(fd);
    expect(dir, IN_ATTRIB | IN_ISDIR, "sub");
    CHECK(cursor == used && chdir("../..") == 0);
    CHECK(rmdir("sub/inner") == 0 && rmdir("sub") == 0 && close(fd) == 0);
}

/* A watched directory gives way to another, which is removed while open. */
static void directories(void)
{
    CHECK(mkdir("old", 0700) == 0 && mkdir("new", 0700) == 0);
    int fd = inotify_init1(IN_NONBLOCK);
    const uint32_t mask = IN_ATTRIB | IN_MOVE_SELF | IN_DELETE_SELF | IN_CLOSE;
    int victim = inotify_add_watch(fd, "old", mask), moved = inotify_add_watch(fd, "new", mask);
    CHECK(fd >= 0 && victim >= 0 && moved >= 0 && rename("new", "old") == 0);
    receive(fd);
    expect(victim, IN_ATTRIB | IN_ISDIR, NULL);
    expect(moved, IN_MOVE_SELF, NULL);
    expect(victim, IN_DELETE_SELF, NULL);
    expect(victim, IN_IGNORED, NULL);
    int held = open("old", O_RDONLY | O_DIRECTORY);
    CHECK(cursor == used && held >= 0 && rmdir("old") == 0);
    CHECK(read(fd, buffer, sizeof buffer) == -1 && errno == EAGAIN && close(held) == 0);
    receive(fd);
    expect(moved, IN_CLOSE_NOWRITE | IN_ISDIR, NULL);
    expect(moved, IN_DELETE_SELF, NULL);
    expect(moved, IN_IGNORED, NULL);
    CHECK(cursor == used && close(fd) == 0);
}

/* One file, a new name each time: no report may carry a name from before the
 * last move the queue announced. Meant for more than one CPU. Linux copies
 * the name before it queues the report and can fail this now and then. */
static void racing(void)
{
    enum
    {
        moves = 400
    };

    _Atomic int* current = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(current != MAP_FAILED);
    save("n0");
    int fd = inotify_init1(IN_NONBLOCK);
    int dir = inotify_add_watch(fd, ".", IN_OPEN | IN_MODIFY | IN_CLOSE | IN_MOVED_TO);
    CHECK(fd >= 0 && dir >= 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        for (int at; (at = *current) < moves;)
        {
            char name[16];
            snprintf(name, sizeof name, "n%d", at);
            int file = open(name, O_WRONLY | O_TRUNC);
            if (file >= 0 ? write(file, "x", 1) != 1 || close(file) : errno != ENOENT)
            {
                _exit(1);
            }
        }
        _exit(0);
    }
    int seen = 0, status = -1;
    for (int at = 1; status == -1; ++at)
    {
        if (at <= moves)
        {
            char from[16], to[16];
            snprintf(from, sizeof from, "n%d", at - 1);
            snprintf(to, sizeof to, "n%d", at);
            CHECK(rename(from, to) == 0);
            *current = at;
        }
        else
        {
            CHECK(waitpid(child, &status, 0) == child && status == 0);
        }
        ssize_t size = read(fd, buffer, sizeof buffer);
        CHECK(size > 0 || (size == -1 && errno == EAGAIN));
        used = size > 0 ? size : 0;
        for (cursor = 0; cursor < used;)
        {
            const struct inotify_event* e = next();
            if (e->mask & IN_Q_OVERFLOW)
            {
                continue;
            }
            const int name = atoi(e->name + 1);
            /* A close leaves the name before it queues its event, so a move can
             * overtake it, as on Linux. Nothing else may use an old name. */
            CHECK(e->wd == dir && name <= moves && (name >= seen || (e->mask & IN_CLOSE)));
            if (e->mask & IN_MOVED_TO)
            {
                seen = name;
            }
        }
    }
    char last[16];
    snprintf(last, sizeof last, "n%d", moves);
    CHECK(close(fd) == 0 && unlink(last) == 0 && munmap((void*)current, 4096) == 0);
}

/* A user with every instance allowed leaves the kernel its memory, and each
 * queue tells all or says that it lost something. */
static void crowd(void)
{
    static int queues[1024];
    size_t count = 0;
    for (; count < sizeof queues / sizeof *queues; ++count)
    {
        queues[count] = inotify_init1(IN_NONBLOCK);
        if (queues[count] < 0)
        {
            CHECK(errno == EMFILE || errno == ENFILE);
            break;
        }
        CHECK(inotify_add_watch(queues[count], ".", IN_CREATE | IN_DELETE) >= 0 || errno == ENOSPC);
    }
    CHECK(count >= 8);

    enum
    {
        rounds = 40
    };

    for (int i = 0; i < rounds; ++i)
    {
        CHECK(mkdir("crowded", 0700) == 0 && rmdir("crowded") == 0);
    }
    size_t heard = 0;
    for (size_t i = 0; i < count; ++i)
    {
        ssize_t size = read(queues[i], buffer, sizeof buffer);
        if (size > 0)
        {
            unsigned events = 0, lost = 0;
            used = size;
            for (cursor = 0; cursor < used; ++events)
            {
                lost += !!(next()->mask & IN_Q_OVERFLOW);
            }
            CHECK(lost ? lost == 1 : events == 2 * rounds);
            ++heard;
        }
        CHECK(close(queues[i]) == 0);
    }
    CHECK(heard);
    printf("inotify: %zu instances, %zu with a watch\n", count, heard);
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
    parked();
    dots();
    directories();
    racing();
    crowd();
    CHECK(chdir("..") == 0 && rmdir(scratch) == 0);
    puts(
        "PASS Linux inotify atomic save, readiness, overflow rescan, signals, fork, parked opens, dot paths, races and "
        "quotas"
    );
    return 0;
}
