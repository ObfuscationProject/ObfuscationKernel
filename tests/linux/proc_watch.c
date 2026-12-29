/* Linux ABI guest. Run with procfs mounted and an executable on disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            fprintf(stderr, "FAIL proc_watch line %d (%s), errno %d\n", __LINE__, #condition, errno);                  \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

typedef unsigned long long number;
static char a[8192], b[8192], c[8192], executable[4096];

static void load(const char* path, char* output)
{
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    size_t used = 0;
    while (used < sizeof a - 1)
    {
        ssize_t n = read(fd, output + used, sizeof a - 1 - used);
        CHECK(n >= 0);
        if (!n)
        {
            break;
        }
        used += (size_t)n;
    }
    CHECK(close(fd) == 0);
    output[used] = 0;
}

static void target(const char* path, char* output)
{
    ssize_t size = readlink(path, output, 4095);
    CHECK(size > 0 && size < 4095);
    output[size] = 0;
}

static number field(const char* data, const char* name, int base)
{
    const char* line = data;
    while (line && *line)
    {
        if (!strncmp(line, name, strlen(name)))
        {
            const char* start = line + strlen(name);
            char* end;
            number value = strtoull(start, &end, base);
            CHECK(end > start);
            return value;
        }
        line = strchr(line, '\n');
        if (line)
        {
            ++line;
        }
    }
    fprintf(stderr, "missing %s\n", name);
    exit(1);
}

static number stat_field(const char* line, int index)
{
    const char* p = strrchr(line, ')');
    CHECK(p && p[1] == ' ' && p[3] == ' ');
    p += 4;
    for (int i = 4; i < index; ++i)
    {
        p = strchr(p, ' ');
        CHECK(p);
        ++p;
    }
    char* end;
    number value = strtoull(p, &end, 10);
    CHECK(end > p && (*end == ' ' || *end == '\n'));
    return value;
}

static void process_files(void)
{
    const int pid = getpid();
    char path[128];
    snprintf(path, sizeof path, "/proc/self/task/%d", pid);
    DIR* task = opendir(path);
    CHECK(task);
    int files = 0;
    for (struct dirent* e; (e = readdir(task));)
    {
        files += !strcmp(e->d_name, "comm") || !strcmp(e->d_name, "status") || !strcmp(e->d_name, "stat");
    }
    CHECK(files == 3 && !closedir(task));
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", pid);
    load(path, a);
    load("/proc/self/comm", b);
    CHECK(!strcmp(a, b));
    snprintf(path, sizeof path, "/proc/self/task/%d/status", pid);
    load(path, a);
    CHECK(field(a, "Pid:", 10) == (number)pid && field(a, "Tgid:", 10) == (number)pid);
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", pid);
    load(path, a);
    CHECK(atoi(a) == pid && stat_field(a, 4) == (number)getppid());
    load("/proc/self/stat", b);
    CHECK(atoi(b) == pid && stat_field(b, 22) == stat_field(a, 22));
    CHECK(stat_field(b, 35) == 0 && stat_field(b, 52) == 0);
    load("/proc/self/status", a);
    CHECK(field(a, "Threads:", 10) == stat_field(b, 20));
    CHECK(field(a, "PPid:", 10) == stat_field(b, 4) && field(a, "Uid:", 10) == getuid());
    load("/proc/self/statm", c);
    number size, rss, shared, text, lib, data, dirty;
    CHECK(sscanf(c, "%llu %llu %llu %llu %llu %llu %llu", &size, &rss, &shared, &text, &lib, &data, &dirty) == 7);
    const number page = sysconf(_SC_PAGESIZE);
    CHECK(size * page == stat_field(b, 23) && size * page == 1024 * field(a, "VmSize:", 10));
    CHECK(shared <= rss && rss <= size && text <= size && data <= size && !lib && !dirty);
    CHECK(stat_field(b, 24) <= rss && field(a, "VmRSS:", 10) * 1024 <= rss * page);
    load("/proc/self/smaps_rollup", a);
    CHECK(strstr(a, "[rollup]") && field(a, "Rss:", 10) * 1024 >= rss * page);
    load("/proc/self/wchan", a);
    CHECK(!strcmp(a, "0"));
    target("/proc/self/root", a);
    CHECK(!strcmp(a, "/"));
    target("/proc/self/cwd", a);
    CHECK(getcwd(b, sizeof b) && !strcmp(a, b));
    target("/proc/self/exe", executable);
    CHECK(executable[0] == '/');
    if (access("/proc/self/limits", F_OK) == 0)
    {
        struct rlimit limit;
        CHECK(!getrlimit(RLIMIT_NOFILE, &limit));
        load("/proc/self/limits", a);
        const char* line = strstr(a, "Max open files");
        number soft, hard;
        CHECK(line && sscanf(line, "Max open files %llu %llu", &soft, &hard) == 2);
        CHECK(soft == limit.rlim_cur && hard == limit.rlim_max);
    }
    else
    {
        puts("SKIP limits (requires kgaps3)");
    }
}

static void descriptors(void)
{
    int fds[2];
    CHECK(!pipe2(fds, O_CLOEXEC));
    struct stat st;
    CHECK(!fstat(fds[0], &st));
    char path[96];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fds[1]);
    target(path, a);
    snprintf(b, sizeof b, "pipe:[%llu]", (number)st.st_ino);
    CHECK(!strcmp(a, b));
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fds[1]);
    load(path, a);
    CHECK(field(a, "ino:", 10) == st.st_ino && field(a, "pos:", 10) == 0);
    CHECK((field(a, "flags:", 8) & (O_CLOEXEC | O_ACCMODE)) == (O_CLOEXEC | O_WRONLY));
    load("/proc/self/io", a);
    CHECK(write(fds[1], "watch", 5) == 5 && read(fds[0], c, 5) == 5);
    load("/proc/self/io", b);
    CHECK(field(b, "wchar:", 10) == field(a, "wchar:", 10) + 5);
    CHECK(field(b, "rchar:", 10) >= field(a, "rchar:", 10) + 5);
    CHECK(field(b, "syscw:", 10) == field(a, "syscw:", 10) + 1);
    CHECK(field(b, "syscr:", 10) >= field(a, "syscr:", 10) + 2);
    CHECK(field(b, "write_bytes:", 10) == field(a, "write_bytes:", 10));
    CHECK(field(b, "read_bytes:", 10) >= field(a, "read_bytes:", 10));
    CHECK(field(b, "cancelled_write_bytes:", 10) == field(a, "cancelled_write_bytes:", 10));
    int held = open(path, O_RDONLY);
    CHECK(held >= 0 && !close(fds[1]) && dup2(fds[0], fds[1]) == fds[1]);
    CHECK(read(held, a, sizeof a) < 0 && !close(held));
    CHECK(!close(fds[1]) && !close(fds[0]));
    int event = eventfd(17, EFD_CLOEXEC);
    CHECK(event >= 0);
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", event);
    load(path, a);
    CHECK(field(a, "eventfd-count:", 16) == 17 && !close(event));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds) && !fstat(fds[0], &st));
    load("/proc/net/unix", a);
    snprintf(b, sizeof b, " %llu\n", (number)st.st_ino);
    CHECK(strstr(a, b) && !close(fds[0]) && !close(fds[1]));
}

static void system_files(void)
{
    struct utsname uts;
    CHECK(!uname(&uts));
    load("/proc/sys/kernel/hostname", a);
    CHECK(!strncmp(a, uts.nodename, strlen(uts.nodename)) && a[strlen(uts.nodename)] == '\n');
    load("/proc/sys/kernel/osrelease", a);
    CHECK(!strncmp(a, uts.release, strlen(uts.release)));
    load("/proc/mounts", a);
    load("/proc/filesystems", b);
    CHECK(strstr(a, " /proc proc ") && strstr(b, "\tproc\n"));
    load("/proc/meminfo", a);
    load("/proc/vmstat", b);
    number total = field(a, "MemTotal:", 10);
    CHECK(total && total >= field(a, "MemFree:", 10));
    CHECK(total >= field(b, "nr_free_pages ", 10) * sysconf(_SC_PAGESIZE) / 1024);
    CHECK(field(b, "nr_file_pages ", 10) >= field(b, "nr_dirty ", 10));
    load("/proc/stat", a);
    number user, nice, system, idle, seconds, fraction, idle_seconds, idle_fraction;
    CHECK(sscanf(a, "cpu %llu %llu %llu %llu", &user, &nice, &system, &idle) == 4);
    load("/proc/uptime", b);
    CHECK(sscanf(b, "%llu.%llu %llu.%llu", &seconds, &fraction, &idle_seconds, &idle_fraction) == 4);
    CHECK(100 * idle_seconds + idle_fraction >= idle);
    load("/proc/self/stat", c);
    CHECK(100 * seconds + fraction >= stat_field(c, 22));
    load("/proc/loadavg", b);
    unsigned running, threads;
    CHECK(sscanf(b, "%*s %*s %*s %u/%u", &running, &threads) == 2 && threads && running <= threads);
    load("/proc/interrupts", b);
    CHECK(strstr(b, "CPU0") && strstr(a, "\nintr "));
    load("/proc/net/dev", b);
    CHECK(strstr(b, "Receive") && strstr(b, "Transmit"));
    const char* sockets[] = {"/proc/net/tcp", "/proc/net/tcp6", "/proc/net/udp"};
    for (unsigned i = 0; i < 3; ++i)
    {
        load(sockets[i], b);
        CHECK(strstr(b, "local_address") && strstr(b, "inode"));
    }
}

static void permissions(void)
{
    if (geteuid() != 0)
    {
        puts("SKIP cross-UID checks (run as root)");
        return;
    }
    const int parent = getpid();
    int inherited = open("/proc/self/io", O_RDONLY);
    CHECK(inherited >= 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        char path[128];
        CHECK(setgid(12345) == 0 && setuid(12345) == 0);
        snprintf(path, sizeof path, "/proc/%d/status", parent);
        load(path, a);
        CHECK(field(a, "Pid:", 10) == (number)parent);
        CHECK(read(inherited, a, sizeof a) < 0);
        const char* details[] = {"io", "smaps_rollup", "fd", "fdinfo"};
        for (unsigned i = 0; i < 4; ++i)
        {
            snprintf(path, sizeof path, "/proc/%d/%s", parent, details[i]);
            CHECK(open(path, O_RDONLY) < 0);
        }
        const char* links[] = {"cwd", "exe", "root"};
        for (unsigned i = 0; i < 3; ++i)
        {
            snprintf(path, sizeof path, "/proc/%d/%s", parent, links[i]);
            CHECK(readlink(path, a, sizeof a) < 0);
        }
        load("/proc/self/io", a);
        _exit(0);
    }
    int status;
    CHECK(!close(inherited) && waitpid(child, &status, 0) == child && status == 0);
}

static void replacement(void)
{
    int wake[2], ready[2], status;
    CHECK(!pipe(wake) && !pipe(ready));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
    {
        char in[32], out[32];
        snprintf(in, sizeof in, "%d", wake[0]);
        snprintf(out, sizeof out, "%d", ready[1]);
        CHECK(!close(wake[1]) && !close(ready[0]));
        CHECK(read(wake[0], a, 1) == 1);
        execl(executable, "new-image", in, out, (char*)NULL);
        _exit(127);
    }
    CHECK(!close(wake[0]) && !close(ready[1]));
    char path[96];
    snprintf(path, sizeof path, "/proc/%d/cmdline", child);
    int old = open(path, O_RDONLY);
    CHECK(old >= 0 && read(old, a, 1) == 1);
    CHECK(write(wake[1], "x", 1) == 1 && read(ready[0], a, 1) == 1);
    CHECK(read(old, b, sizeof b) < 0 && !close(old));
    load(path, c);
    CHECK(!strcmp(c, "new-image"));
    int current = open(path, O_RDONLY);
    CHECK(current >= 0 && !close(wake[1]) && !close(ready[0]));
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(read(current, b, sizeof b) < 0 && !close(current));
}

int main(int argc, char** argv)
{
    if (argc == 3 && !strcmp(argv[0], "new-image"))
    {
        return write(atoi(argv[2]), "y", 1) != 1 || read(atoi(argv[1]), a, 1) != 0;
    }
    memset(a, 1, sizeof a);
    memset(b, 1, sizeof b);
    memset(c, 1, sizeof c);
    process_files();
    descriptors();
    system_files();
    permissions();
    replacement();
    puts("PROC_WATCH_PASS");
    return 0;
}
