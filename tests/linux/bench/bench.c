// One static Linux-personality ELF serves as PID 1 in both guests.
#define _GNU_SOURCE
#include "../../../include/ok/uapi/event_queue.h"

#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum
{
    runs = 5,
    page = 4096,
    region = 16 * page,
    watch_count = 16
};

enum operation
{
    pid,
    pid_pair,
    tid,
    mono,
    mono_trap,
    yield_cpu,
    delay,
    futex_miss,
    futex_wake,
    handoff,
    thread,
    fork_wait,
    fork_dirty,
    exec_wait,
    deliver,
    mask,
    map_one,
    map_many,
    touch,
    protect,
    heap,
    copy,
    open_file,
    attributes,
    negative,
    create,
    read_file,
    write_file,
    sync_file,
    shared_map,
    pipe_byte,
    pipe_page,
    unix_byte,
    unix_page,
    poll_one,
    poll_many,
    epoll_one,
    epoll_many,
    udp,
    tcp,
    exec_static,
    exec_dynamic,
    fault_anon,
    fault_file,
    fault_cow,
    stat_deep,
    epoll_cycle,
    queue_cycle
};

struct test
{
    const char* name;
    enum operation op;
    unsigned count;
};

static const struct test tests[] = {
    {"getpid", pid, 128},
    {"getpid_pair", pid_pair, 128},
    {"gettid", tid, 128},
    {"clock", mono, 128},
    {"clock_sys", mono_trap, 128},
    {"yield", yield_cpu, 32},
    {"sleep_100us", delay, 4},
    {"futex_mismatch", futex_miss, 64},
    {"futex_wake_empty", futex_wake, 64},
    {"futex_roundtrip", handoff, 8},
    {"thread_join", thread, 2},
    {"fork_wait", fork_wait, 1},
    {"fork_dirty16", fork_dirty, 1},
    {"fork_exec_wait", exec_wait, 1},
    {"signal_self", deliver, 8},
    {"sigmask", mask, 16},
    {"map_unmap1", map_one, 8},
    {"map_unmap16", map_many, 4},
    {"map_touch16", touch, 4},
    {"protect16", protect, 4},
    {"malloc64", heap, 256},
    {"copy64k", copy, 16},
    {"open_close", open_file, 16},
    {"stat", attributes, 24},
    {"stat_missing", negative, 24},
    {"create_unlink", create, 8},
    {"pread4k", read_file, 16},
    {"pwrite4k", write_file, 16},
    {"pwrite_fsync", sync_file, 4},
    {"file_map_touch", shared_map, 4},
    {"pipe1", pipe_byte, 32},
    {"pipe4k", pipe_page, 8},
    {"unix1", unix_byte, 32},
    {"unix4k", unix_page, 8},
    {"poll1", poll_one, 32},
    {"poll16", poll_many, 16},
    {"epoll1", epoll_one, 32},
    {"epoll16", epoll_many, 16},
    {"udp64", udp, 8},
    {"tcp64", tcp, 8}
};

// Kept separate so the default suite still works with a static-only sysroot.
static const struct test common[] = {
    {"getpid", pid, 128},
    {"fork_wait", fork_wait, 1},
    {"exec_static", exec_static, 1},
    {"exec_dynamic", exec_dynamic, 1},
    {"fault_anon", fault_anon, 1},
    {"fault_file", fault_file, 1},
    {"fault_cow", fault_cow, 1},
    {"pread4k", read_file, 16},
    {"open_close", open_file, 16},
    {"stat_deep", stat_deep, 24},
    {"pipe1", pipe_byte, 32},
    {"pipe4k", pipe_page, 8},
    {"unix1", unix_byte, 32},
    {"unix4k", unix_page, 8},
    {"epoll16", epoll_many, 16},
    {"epoll_cycle", epoll_cycle, 16},
    {"queue_cycle", queue_cycle, 16},
    {"futex_wake_empty", futex_wake, 64},
    {"thread_join", thread, 2},
    {"signal_self", deliver, 8},
    {"tcp64", tcp, 8}
};

static uint64_t watch_id;
static unsigned char source[region], target[region];
static volatile unsigned char* pages;
static volatile sig_atomic_t signals;
static const char* executable;
static char path[1024];
static int file, pair[2], listener, epfd, watchers, worker_started;
static struct pollfd watched[watch_count];
static struct sockaddr_in address;
static struct sigaction previous;
static int installed;
static sigset_t blocked, old_mask;
static pthread_t worker;
static _Atomic int turn;
static unsigned calls_per_thread;
static pid_t self;

// musl does not ship the Linux kernel header set.
enum
{
    wait_private = 128,
    wake_private = 129
};

static int futex(int op, int value)
{
    struct timespec timeout = {1, 0};
    return syscall(SYS_futex, &turn, op, value, &timeout, NULL, 0);
}

static int pid_burst(void)
{
    for (unsigned i = 0; i < calls_per_thread; ++i)
    {
        if (syscall(SYS_getpid) < 0)
        {
            return errno;
        }
    }
    return 0;
}

// Negative turns preserve a peer failure across wake races.
static int exchange_turn(void)
{
    int state = 0;
    if (!atomic_compare_exchange_strong(&turn, &state, 1))
    {
        return state < 0 ? -state : EIO;
    }
    if (futex(wake_private, 1) < 0)
    {
        return errno;
    }
    int error = pid_burst();
    while ((state = atomic_load(&turn)) == 1)
    {
        if (futex(wait_private, 1) < 0 && errno != EAGAIN && errno != EINTR)
        {
            return errno;
        }
    }
    return state < 0 ? -state : error;
}

static void* peer(void* unused)
{
    (void)unused;
    for (;;)
    {
        while (atomic_load(&turn) == 0)
        {
            if (futex(wait_private, 0) < 0 && errno != EINTR && errno != EAGAIN)
            {
                atomic_store(&turn, -errno);
                futex(wake_private, 1);
                return NULL;
            }
        }
        if (atomic_load(&turn) < 0)
        {
            return NULL;
        }
        int error = pid_burst();
        int state = 1;
        if (!atomic_compare_exchange_strong(&turn, &state, -error))
        {
            return NULL;
        }
        if (futex(wake_private, 1) < 0)
        {
            atomic_store(&turn, -errno);
            return NULL;
        }
    }
}

static void* empty(void* arg)
{
    return arg;
}

static void catch_signal(int sig)
{
    signals += sig == SIGUSR1;
}

static int check_count(ssize_t result, size_t expected)
{
    return result < 0 ? errno : (size_t)result == expected ? 0 : EIO;
}

static int child(enum operation op)
{
    pid_t id = fork();
    if (id < 0)
    {
        return errno;
    }
    if (!id)
    {
        if (op == exec_wait || op == exec_static || op == exec_dynamic)
        {
            const char* program = op == exec_wait ? executable : op == exec_static ? "/static" : "/dynamic";
            execl(program, program, "--child", (char*)NULL);
            _exit(errno > 0 && errno < 126 ? errno : 126);
        }
        if (op == fork_dirty)
        {
            for (size_t i = 0; i < region; i += page)
            {
                pages[i]++;
            }
        }
        _exit(0);
    }
    int status;
    if (waitpid(id, &status, 0) != id)
    {
        return errno;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : ECHILD;
}

static int setup_inet(int stream)
{
    // Linux starts with lo down in a module-free initramfs.
    int server = socket(AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (server < 0)
    {
        return errno;
    }
    listener = server;
    if (self == 1)
    {
        struct ifreq req = {.ifr_name = "lo"};
        if (ioctl(server, SIOCGIFFLAGS, &req) == 0 && !(req.ifr_flags & IFF_UP))
        {
            req.ifr_flags |= IFF_UP;
            if (ioctl(server, SIOCSIFFLAGS, &req) < 0)
            {
                return errno;
            }
        }
    }
    address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    if (bind(server, (struct sockaddr*)&address, size) < 0
        || getsockname(server, (struct sockaddr*)&address, &size) < 0)
    {
        return errno;
    }
    pair[1] = socket(AF_INET, stream ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (pair[1] < 0)
    {
        return errno;
    }
    if (stream)
    {
        if (listen(server, 1) < 0 || connect(pair[1], (struct sockaddr*)&address, size) < 0)
        {
            return errno;
        }
        pair[0] = accept(server, NULL, NULL);
        if (pair[0] < 0)
        {
            return errno;
        }
    }
    else
    {
        pair[0] = server;
        listener = -1;
    }
    return 0;
}

static int setup(const struct test* test)
{
    enum operation op = test->op;
    file = pair[0] = pair[1] = listener = epfd = -1;
    pages = MAP_FAILED;
    installed = watchers = worker_started = 0;
    atomic_store(&turn, 0);
    if (op == handoff || op == pid_pair)
    {
        calls_per_thread = op == pid_pair ? test->count / 2 : 0;
        if (futex(wake_private, 1) < 0)
        {
            return errno;
        }
        int error = pthread_create(&worker, NULL, peer, NULL);
        worker_started = !error;
        return error;
    }
    if (op == deliver)
    {
        struct sigaction action = {.sa_handler = catch_signal};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, &previous) < 0)
        {
            return errno;
        }
        installed = 1;
    }
    if (op == mask)
    {
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGUSR1);
    }
    if (op == protect || op == fork_dirty)
    {
        pages = mmap(NULL, region, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        if (pages == MAP_FAILED)
        {
            return errno;
        }
        memset((void*)pages, 1, region);
    }
    if (op >= open_file && op <= shared_map && op != create && op != negative)
    {
        file = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (file < 0)
        {
            return errno;
        }
        return check_count(write(file, source, page), page);
    }
    if (op == pipe_byte || op == pipe_page)
    {
        return pipe(pair) < 0 ? errno : 0;
    }
    if (op == unix_byte || op == unix_page)
    {
        return socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0 ? errno : 0;
    }
    if (op == fault_file)
    {
        pair[0] = open("/init", O_RDONLY);
        return pair[0] < 0 ? errno : 0;
    }
    if (op == fault_cow)
    {
        return pipe(pair) < 0 ? errno : 0;
    }
    if (op == queue_cycle)
    {
        epfd = open("/dev/events", O_RDWR);
        if (epfd < 0)
        {
            return errno == ENOENT ? EOPNOTSUPP : errno;
        }
        struct eq_setup config = {{sizeof(config), EQ_VERSION, 0}, 1, 0};
        if (ioctl(epfd, EQ_COMMAND + EQ_SETUP, &config) < 0)
        {
            return errno;
        }
        pair[0] = eventfd(0, EFD_NONBLOCK);
        return pair[0] < 0 ? errno : 0;
    }
    if ((op >= poll_one && op <= epoll_many) || op == epoll_cycle)
    {
        int count = op == poll_one || op == epoll_one || op == epoll_cycle ? 1 : watch_count;
        if (op >= epoll_one && (epfd = epoll_create1(0)) < 0)
        {
            return errno;
        }
        while (watchers < count)
        {
            int fd = eventfd(op != epoll_cycle && watchers == count - 1, EFD_NONBLOCK);
            if (fd < 0)
            {
                return errno;
            }
            watched[watchers++] = (struct pollfd){.fd = fd, .events = POLLIN};
            struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
            if (epfd >= 0 && epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event) < 0)
            {
                return errno;
            }
        }
    }
    if (op == udp || op == tcp)
    {
        return setup_inet(op == tcp);
    }
    return 0;
}

static void cleanup(void)
{
    if (worker_started)
    {
        atomic_store(&turn, -1);
        futex(wake_private, 1);
        pthread_join(worker, NULL);
    }
    if (installed)
    {
        sigaction(SIGUSR1, &previous, NULL);
    }
    if (pages != MAP_FAILED)
    {
        munmap((void*)pages, region);
    }
    if (file >= 0)
    {
        unlink(path);
    }
    int fds[] = {file, pair[0], pair[1], listener, epfd};
    for (unsigned i = 0; i < sizeof(fds) / sizeof(*fds); i++)
    {
        if (fds[i] >= 0)
        {
            close(fds[i]);
        }
    }
    while (watchers)
    {
        close(watched[--watchers].fd);
    }
}

static int perform(enum operation op)
{
    struct timespec ts = {0, 100000};
    struct stat info;
    int fd, result;
    switch (op)
    {
        case pid:
            return syscall(SYS_getpid) < 0 ? errno : 0;
        case tid:
            return syscall(SYS_gettid) < 0 ? errno : 0;
        case mono:
            return clock_gettime(CLOCK_MONOTONIC, &ts) < 0 ? errno : 0;
        case mono_trap:
            return syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) < 0 ? errno : 0;
        case yield_cpu:
            return sched_yield() < 0 ? errno : 0;
        case delay:
            return nanosleep(&ts, NULL) < 0 ? errno : 0;
        case futex_miss:
            return futex(wait_private, 1) == -1 ? (errno == EAGAIN ? 0 : errno) : EIO;
        case futex_wake:
            return check_count(futex(wake_private, 1), 0);
        case handoff:
        case pid_pair:
            return exchange_turn();
        case thread:
        {
            pthread_t t;
            result = pthread_create(&t, NULL, empty, NULL);
            return result ? result : pthread_join(t, NULL);
        }
        case fork_wait:
        case fork_dirty:
        case exec_static:
        case exec_dynamic:
        case exec_wait:
            return child(op);
        case deliver:
        {
            sig_atomic_t before = signals;
            if (kill(self, SIGUSR1) < 0)
            {
                return errno;
            }
            return signals == before + 1 ? 0 : EIO;
        }
        case mask:
            return sigprocmask(SIG_BLOCK, &blocked, &old_mask) < 0 || sigprocmask(SIG_SETMASK, &old_mask, NULL) < 0
                       ? errno
                       : 0;
        case map_one:
        case map_many:
        case touch:
        case shared_map:
        {
            size_t size = op == map_one || op == shared_map ? page : region;
            volatile unsigned char* p = mmap(
                NULL,
                size,
                PROT_READ | PROT_WRITE,
                op == shared_map ? MAP_SHARED : MAP_ANONYMOUS | MAP_PRIVATE,
                file,
                0
            );
            if (p == MAP_FAILED)
            {
                return errno;
            }
            if (op == touch || op == shared_map)
            {
                for (size_t i = 0; i < size; i += page)
                {
                    p[i]++;
                }
            }
            return munmap((void*)p, size) < 0 ? errno : 0;
        }
        case protect:
            return mprotect((void*)pages, region, PROT_READ) < 0
                           || mprotect((void*)pages, region, PROT_READ | PROT_WRITE) < 0
                       ? errno
                       : 0;
        case heap:
        {
            volatile char* p = malloc(64);
            if (!p)
            {
                return ENOMEM;
            }
            *p = 1;
            free((void*)p);
            return 0;
        }
        case copy:
            memcpy(target, source, region);
            __asm__ volatile("" ::: "memory");
            return 0;
        case open_file:
        case create:
            fd = open(path, op == create ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0600);
            if (fd < 0 || close(fd) < 0 || (op == create && unlink(path) < 0))
            {
                return errno;
            }
            return 0;
        case stat_deep:
            return stat("/work/src/include/project/header", &info) < 0 ? errno : info.st_size == 1 ? 0 : EIO;
        case attributes:
            return stat(path, &info) < 0 ? errno : 0;
        case negative:
            return stat(path, &info) < 0 ? (errno == ENOENT ? 0 : errno) : EIO;
        case read_file:
            return check_count(pread(file, target, page, 0), page);
        case write_file:
        case sync_file:
            result = check_count(pwrite(file, source, page, 0), page);
            return !result && op == sync_file && fsync(file) < 0 ? errno : result;
        case pipe_byte:
        case pipe_page:
        case unix_byte:
        case unix_page:
        case udp:
        case tcp:
        {
            size_t size = op == pipe_byte || op == unix_byte ? 1 : (op == tcp || op == udp ? 64 : page);
            ssize_t sent = op == udp ? sendto(pair[1], source, size, 0, (struct sockaddr*)&address, sizeof(address))
                                     : write(pair[1], source, size);
            result = check_count(sent, size);
            if (result)
            {
                return result;
            }
            if (op == udp || op == tcp)
            {
                struct pollfd input = {.fd = pair[0], .events = POLLIN};
                if ((result = poll(&input, 1, 1000)) <= 0)
                {
                    return result < 0 ? errno : ETIMEDOUT;
                }
                return check_count(recv(pair[0], target, size, 0), size);
            }
            return check_count(read(pair[0], target, size), size);
        }
        case fault_anon:
        case fault_cow:
            pages[0] = 2;
            return pages[0] == 2 ? 0 : EIO;
        case fault_file:
            return pages[0] == 0x7f ? 0 : EIO;
        case epoll_cycle:
        case queue_cycle:
        {
            int counter = op == queue_cycle ? pair[0] : watched[0].fd;
            uint64_t value = 1;
            if ((result = check_count(write(counter, &value, sizeof(value)), sizeof(value))))
            {
                return result;
            }
            if (op == queue_cycle)
            {
                struct eq_op watch = {.id = ++watch_id, .aux = EQ_IN, .fd = counter, .op = EQ_WATCH};
                struct eq_result answer;
                struct eq_batch batch = {sizeof(batch), EQ_VERSION, 0, 1, 1, (uintptr_t)&watch, (uintptr_t)&answer, 0};
                result = check_count(ioctl(epfd, EQ_COMMAND + EQ_ENTER, &batch), 1);
                if (!result && (answer.id != watch.id || answer.result != EQ_IN))
                {
                    return EIO;
                }
            }
            else
            {
                result = perform(epoll_one);
            }
            if (!result)
            {
                result = check_count(read(counter, &value, sizeof(value)), sizeof(value));
            }
            return !result && value != 1 ? EIO : result;
        }
        case poll_one:
        case poll_many:
            result = check_count(poll(watched, watchers, 0), 1);
            return !result && !(watched[watchers - 1].revents & POLLIN) ? EIO : result;
        case epoll_one:
        case epoll_many:
        {
            struct epoll_event event;
            result = check_count(epoll_wait(epfd, &event, 1, 0), 1);
            return !result && (event.data.fd != watched[watchers - 1].fd || !(event.events & EPOLLIN)) ? EIO : result;
        }
    }
    return ENOSYS;
}

static int stamp(uint64_t* value)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0)
    {
        return errno;
    }
    *value = (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
    return 0;
}

static void emit(const char* line)
{
    size_t remaining = strlen(line);
    while (remaining)
    {
        ssize_t n = write(STDOUT_FILENO, line, remaining);
        if (n <= 0)
        {
            return;
        }
        line += n;
        remaining -= n;
    }
}

static int measure(const struct test* test, uint64_t* elapsed)
{
    uint64_t start = 0, end = 0;
    int error = stamp(&start);
    if (error)
    {
        return error;
    }
    // A paired batch counts both threads' calls.
    const unsigned iterations = test->op == pid_pair ? 1 : test->count;
#ifdef OK_BENCH_TRACE
    __asm__ volatile(".byte 0x0f,0x1f,0x84,0,0x4f,0x4b,0x42,1" ::: "memory");
#endif
    for (unsigned i = 0; !error && i < iterations; i++)
    {
        error = perform(test->op);
    }
#ifdef OK_BENCH_TRACE
    __asm__ volatile(".byte 0x0f,0x1f,0x84,0,0x4f,0x4b,0x42,2" ::: "memory");
#endif
    if (!error)
    {
        error = stamp(&end);
    }
    if (!error)
    {
        *elapsed = end - start;
        return end > start ? 0 : ERANGE;
    }
    return error;
}

// Give every sample a new translation. The COW child reports its own interval
// while the waiting parent keeps the other reference alive.
static int first_touch(const struct test* test, uint64_t* elapsed)
{
    const int image = test->op == fault_file;
    pages = mmap(
        NULL,
        page,
        image ? PROT_READ : PROT_READ | PROT_WRITE,
        image ? MAP_PRIVATE : MAP_PRIVATE | MAP_ANONYMOUS,
        image ? pair[0] : -1,
        0
    );
    if (pages == MAP_FAILED)
    {
        return errno;
    }
    int error;
    if (test->op == fault_cow)
    {
        pages[0] = 1;
        pid_t id = fork();
        if (!id)
        {
            error = measure(test, elapsed);
            if (!error)
            {
                error = check_count(write(pair[1], elapsed, sizeof(*elapsed)), sizeof(*elapsed));
            }
            _exit(error);
        }
        int status;
        error = id < 0 || waitpid(id, &status, 0) != id ? errno
                : !WIFEXITED(status) || pages[0] != 1   ? ECHILD
                                                        : WEXITSTATUS(status);
        if (!error)
        {
            error = check_count(read(pair[0], elapsed, sizeof(*elapsed)), sizeof(*elapsed));
        }
    }
    else
    {
        error = measure(test, elapsed);
    }
    if (munmap((void*)pages, page) < 0 && !error)
    {
        error = errno;
    }
    pages = MAP_FAILED;
    return error;
}

static void benchmark(const struct test* test)
{
#ifdef OK_BENCH_TRACE
    __asm__ volatile(".byte 0x0f,0x1f,0x84,0,0x4f,0x4b,0x42,3" ::: "memory");
#endif
    uint64_t samples[runs] = {0};
    int error = setup(test);
    for (unsigned r = 0; !error && r <= runs; r++)
    {
        uint64_t elapsed = 0;
        error = test->op >= fault_anon && test->op <= fault_cow ? first_touch(test, &elapsed) : measure(test, &elapsed);
        if (r && !error)
        {
            unsigned j = r - 1;
            while (j && samples[j - 1] > elapsed)
            {
                samples[j] = samples[j - 1];
                --j;
            }
            samples[j] = elapsed;
        }
    }
    cleanup();
    const char* status =
        !error ? "ok"
        : error == ENOSYS || error == EOPNOTSUPP || error == EAFNOSUPPORT || error == EPROTONOSUPPORT || error == ENOTTY
            ? "unsupported"
            : "error";
    char line[240];
    snprintf(
        line,
        sizeof(line),
        "OKBENCH name=%s status=%s ops=%u runs=%u median_ns=%llu min_ns=%llu max_ns=%llu errno=%d\n",
        test->name,
        status,
        test->count,
        runs,
        (unsigned long long)(error ? 0 : samples[runs / 2]),
        (unsigned long long)(error ? 0 : samples[0]),
        (unsigned long long)(error ? 0 : samples[runs - 1]),
        error
    );
    emit(line);
}

int main(int argc, char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "--child"))
    {
        return 0;
    }
    self = getpid();
    executable = argv[0];
    char selection[80] = {0};
    if (self == 1)
    {
        executable = "/init";
        int config = open("/selection", O_RDONLY);
        if (config < 0 || read(config, selection, sizeof(selection) - 1) <= 0)
        {
            emit("OKBENCH_CONFIG_FAILED\n");
            return 2;
        }
        close(config);
        strcpy(path, "/work/file");
    }
    else
    {
        const char* tmp = getenv("TMPDIR");
        if (!tmp || tmp[0] != '/' || snprintf(path, sizeof(path), "%s/bench-%ld", tmp, (long)self) >= (int)sizeof(path))
        {
            emit("Set TMPDIR to an absolute scratch directory\n");
            return 2;
        }
        if (argc > 2 || (argc == 2 && strlen(argv[1]) >= sizeof(selection)))
        {
            return 2;
        }
        strcpy(selection, argc == 2 ? argv[1] : "all");
    }
    signal(SIGPIPE, SIG_IGN);
    memset(source, 0x5a, sizeof(source));
    unsigned found = 0;
    if (self == 1 && !strcmp(selection, "common"))
    {
        // Let deferred boot work drain before tracing child creation.
        sleep(2);
        for (size_t i = 0; i < sizeof(common) / sizeof(*common); i++)
        {
            benchmark(&common[i]);
            ++found;
        }
    }
    for (size_t i = 0; i < sizeof(tests) / sizeof(*tests); i++)
    {
        if (!strcmp(selection, "all") || !strcmp(selection, tests[i].name))
        {
            benchmark(&tests[i]);
            ++found;
        }
    }
    if (!found)
    {
        emit("Unknown benchmark\n");
        return 2;
    }
    if (self == 1)
    {
        emit("OKBENCH_DONE\n");
        for (;;)
        {
            sleep(60);
        }
    }
    return 0;
}
