// UDP sockets used as files: read, write, readv and writev on a connected
// pair over loopback, with the answers Linux gives. Prints UDP_FILES_PASS.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        errno = 0;                                                                                                     \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            printf("UDP_FILES_FAIL line %d: %s (errno %d)\n", __LINE__, #x, errno);                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)
#define REFUSED(call, code) CHECK((call) == -1 && errno == (code))

static volatile sig_atomic_t signals;

static void on_signal(int number)
{
    (void)number;
    ++signals;
}

static int bound(int family, struct sockaddr_storage* name, socklen_t* size)
{
    int fd = socket(family, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    memset(name, 0, sizeof(*name));
    if (family == AF_INET)
    {
        struct sockaddr_in* in = (struct sockaddr_in*)name;
        *in = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        *size = sizeof(*in);
    }
    else
    {
        struct sockaddr_in6* in = (struct sockaddr_in6*)name;
        *in = (struct sockaddr_in6){.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback};
        *size = sizeof(*in);
    }
    CHECK(bind(fd, (struct sockaddr*)name, *size) == 0);
    CHECK(getsockname(fd, (struct sockaddr*)name, size) == 0);
    return fd;
}

static void up(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq request = {.ifr_name = "lo"};
    if (fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &request) == 0 && !(request.ifr_flags & IFF_UP))
    {
        request.ifr_flags |= IFF_UP;
        ioctl(fd, SIOCSIFFLAGS, &request);
    }
    close(fd);
}

static int queued(int fd)
{
    struct pollfd entry = {.fd = fd, .events = POLLIN};
    CHECK(poll(&entry, 1, 0) >= 0);
    return entry.revents & POLLIN;
}

static void exchange(int family)
{
    struct sockaddr_storage names[2];
    socklen_t sizes[2];
    int a = bound(family, &names[0], &sizes[0]), b = bound(family, &names[1], &sizes[1]);
    char text[64], more[64];

    REFUSED(write(a, "x", 1), EDESTADDRREQ);
    CHECK(connect(a, (struct sockaddr*)&names[1], sizes[1]) == 0);
    CHECK(connect(b, (struct sockaddr*)&names[0], sizes[0]) == 0);

    // One write is one datagram; a short read drops the rest of it.
    CHECK(write(a, "hello", 5) == 5 && write(a, "world!", 6) == 6);
    CHECK(read(b, text, 3) == 3 && !memcmp(text, "hel", 3));
    CHECK(read(b, text, sizeof(text)) == 6 && !memcmp(text, "world!", 6));

    // Vectors gather into one datagram and scatter out of one.
    struct iovec out[3] = {{"ab", 2}, {NULL, 0}, {"cdefg", 5}};
    struct iovec in[2] = {{text, 3}, {more, sizeof(more)}};
    CHECK(writev(a, out, 3) == 7);
    CHECK(readv(b, in, 2) == 7 && !memcmp(text, "abc", 3) && !memcmp(more, "defg", 4));
    struct iovec many[1025];
    for (int i = 0; i < 1025; ++i)
    {
        many[i] = (struct iovec){"q", 1};
    }
    CHECK(writev(b, many, 300) == 300);
    char large[400];
    CHECK(read(a, large, sizeof(large)) == 300 && large[299] == 'q');

    // An empty write is an empty datagram; empty vectors and reads are nothing.
    CHECK(write(a, text, 0) == 0 && queued(b));
    CHECK(read(b, text, 0) == 0 && readv(b, in, 0) == 0 && queued(b));
    CHECK(read(b, text, sizeof(text)) == 0 && !queued(b));
    CHECK(writev(a, out, 0) == 0 && writev(a, &out[1], 1) == 0 && !queued(b));

    struct iovec negative = {text, (size_t)SSIZE_MAX + 1};
    REFUSED(writev(a, &negative, 1), EINVAL);
    REFUSED(readv(b, &negative, 1), EINVAL);
    REFUSED(writev(a, many, 1025), EINVAL);
    static char huge[70000];
    REFUSED(write(a, huge, sizeof(huge)), EMSGSIZE);
    REFUSED(write(a, (void*)8, 4), EFAULT);

    CHECK(fcntl(b, F_SETFL, O_NONBLOCK) == 0);
    REFUSED(read(b, text, sizeof(text)), EAGAIN);
    REFUSED(readv(b, in, 2), EAGAIN);
    CHECK(fcntl(b, F_SETFL, 0) == 0);
    struct timeval limit = {.tv_usec = 50000};
    CHECK(setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);
    REFUSED(read(b, text, sizeof(text)), EAGAIN);
    limit.tv_usec = 0;
    CHECK(setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) == 0);

    // A blocked read is woken by the datagram, and restarted after a signal.
    for (int vectored = 0; vectored < 2; ++vectored)
    {
        for (int restart = 0; restart < 2; ++restart)
        {
            struct sigaction action = {.sa_handler = on_signal, .sa_flags = restart ? SA_RESTART : 0};
            CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
            pid_t parent = getpid(), child = fork();
            CHECK(child >= 0);
            if (!child)
            {
                usleep(200000);
                kill(parent, SIGUSR1);
                usleep(200000);
                _exit(write(a, "late", 4) == 4 ? 0 : 1);
            }
            const int before = signals;
            errno = 0;
            ssize_t got = vectored ? readv(b, in, 2) : read(b, text, sizeof(text));
            if (!restart)
            {
                CHECK(got == -1);
                got = vectored ? readv(b, in, 2) : read(b, text, sizeof(text));
            }
            CHECK(got == 4 && !memcmp(text, "lat", 3) && signals == before + 1);
            int status = 0;
            CHECK(waitpid(child, &status, 0) == child && status == 0);
        }
    }

    // The refusal of a closed port arrives at the next call.
    CHECK(close(b) == 0);
    CHECK(write(a, "x", 1) == 1);
    usleep(100000);
    REFUSED(read(a, text, sizeof(text)), ECONNREFUSED);
    CHECK(shutdown(a, SHUT_WR) == 0);
    signal(SIGPIPE, SIG_DFL);
    REFUSED(write(a, "x", 1), EPIPE);
    CHECK(close(a) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(60);
    up();
    exchange(AF_INET);
    int six = socket(AF_INET6, SOCK_DGRAM, 0);
    if (six >= 0)
    {
        close(six);
        exchange(AF_INET6);
    }
    printf("UDP_FILES_PASS ipv6=%d\n", six >= 0);
    return 0;
}
