// Compares small answers about files with Linux's: names that cannot be made,
// removed or renamed (the root, "." and ".."), poll of files that never wait
// and statfs of filesystems without storage. Run it in a writable directory.
// Prints FILE_ANSWERS_PASS.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/un.h>
#include <unistd.h>

#include <stdio.h>
#include <string.h>

static int bad, count;

#define ANSWER(call, code)                                                                                             \
    do                                                                                                                 \
    {                                                                                                                  \
        errno = 0;                                                                                                     \
        const long result = (call);                                                                                    \
        ++count;                                                                                                       \
        if (result != -1 || errno != (code))                                                                           \
        {                                                                                                              \
            ++bad;                                                                                                     \
            printf("FILE_ANSWERS_FAIL %s = %ld errno %d, Linux %d\n", #call, result, errno, code);                     \
        }                                                                                                              \
    } while (0)

static int bound(const char* name)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    strncpy(address.sun_path, name, sizeof(address.sun_path) - 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    const int result = bind(fd, (struct sockaddr*)&address, sizeof(address));
    const int error = errno;
    close(fd);
    errno = error;
    return result;
}

static void never_waits(const char* name, int flags)
{
    const int fd = open(name, flags);
    struct pollfd entry = {.fd = fd, .events = POLLIN | POLLOUT | POLLPRI};
    const int ready = poll(&entry, 1, -1);
    ++count;
    if (ready != 1 || entry.revents != (POLLIN | POLLOUT))
    {
        ++bad;
        printf("FILE_ANSWERS_FAIL poll %s = %d revents %#x errno %d\n", name, ready, entry.revents, errno);
    }
    const int events = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN};
    ANSWER(epoll_ctl(events, EPOLL_CTL_ADD, fd, &event), EPERM);
    close(events);
    close(fd);
}

static void without_storage(const char* name, unsigned long type)
{
    struct statfs by_name, by_file;
    const int fd = open(name, O_RDONLY);
    errno = 0;
    const int first = statfs(name, &by_name), second = fstatfs(fd, &by_file);
    ++count;
    if (first || second || (unsigned long)by_name.f_type != type || (unsigned long)by_file.f_type != type
        || by_name.f_bsize != 4096 || by_name.f_namelen != 255)
    {
        ++bad;
        printf(
            "FILE_ANSWERS_FAIL statfs %s = %d %d type %#lx errno %d\n",
            name,
            first,
            second,
            first ? 0 : (unsigned long)by_name.f_type,
            errno
        );
    }
    close(fd);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("names", 0755);
    close(open("names/file", O_CREAT | O_WRONLY, 0644));

    ANSWER(mkdir("/", 0755), EEXIST);
    ANSWER(mkdir("//", 0755), EEXIST);
    ANSWER(mkdir(".", 0755), EEXIST);
    ANSWER(mkdir("..", 0755), EEXIST);
    ANSWER(mkdir("names/", 0755), EEXIST);
    ANSWER(mkdir("names/.", 0755), EEXIST);
    ANSWER(mkdir("names/..", 0755), EEXIST);
    ANSWER(mkdir("names/none/.", 0755), ENOENT);
    ANSWER(mkdir("", 0755), ENOENT);
    ANSWER(mkfifo("/", 0644), EEXIST);
    ANSWER(mkfifo("names/.", 0644), EEXIST);
    ANSWER(symlink("x", "/"), EEXIST);
    ANSWER(symlink("x", "names/.."), EEXIST);
    ANSWER(link("names/file", "/"), EEXIST);
    ANSWER(link("names/file", "names/."), EEXIST);
    ANSWER(bound("/"), EADDRINUSE);
    ANSWER(bound("names/."), EADDRINUSE);

    ANSWER(rmdir("/"), EBUSY);
    ANSWER(rmdir("names/."), EINVAL);
    ANSWER(rmdir("names/.."), ENOTEMPTY);
    ANSWER(unlink("/"), EISDIR);
    ANSWER(unlink("names/."), EISDIR);
    ANSWER(unlink("names/.."), EISDIR);
    ANSWER(rename("/", "/none"), EBUSY);
    ANSWER(rename("names/.", "names/other"), EBUSY);
    ANSWER(rename("names/..", "names/other"), EBUSY);
    ANSWER(rename("/none", "/"), EBUSY);
    ANSWER(rename("names/file", "names/."), EBUSY);

    ANSWER(open("/", O_CREAT | O_RDWR, 0644), EISDIR);
    ANSWER(open("/", O_CREAT | O_EXCL | O_RDWR, 0644), EEXIST);
    ANSWER(open("names/.", O_CREAT | O_RDWR, 0644), EISDIR);
    ANSWER(open("names/", O_CREAT | O_WRONLY, 0644), EISDIR);
    ANSWER(open("names/new/", O_CREAT | O_WRONLY, 0644), EISDIR);

    never_waits("/dev/null", O_RDWR);
    never_waits("/dev/zero", O_RDWR);
    never_waits("/dev/full", O_RDWR);
    never_waits("/dev/urandom", O_RDONLY);
    never_waits("names", O_RDONLY);
    never_waits("names/file", O_RDWR);

    without_storage("/dev", 0x01021994);
    without_storage("/dev/null", 0x01021994);
    without_storage("/proc", 0x9fa0);
    without_storage("/proc/self/status", 0x9fa0);
    without_storage("/sys", 0x62656572);

    unlink("names/file");
    rmdir("names");
    if (!bad)
    {
        printf("FILE_ANSWERS_PASS answers=%d\n", count);
    }
    return bad != 0;
}
